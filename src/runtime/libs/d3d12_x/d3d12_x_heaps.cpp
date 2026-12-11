#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
std::mutex scratch_mutex;
std::map<ID3D12Resource *, Scratch> scratch_maps;
void forget_placed_texture(void *resource);
void forget_scratch(void *resource) {
    forget_placed_texture(resource);
    const std::lock_guard lock(scratch_mutex);
    if (const auto found = scratch_maps.find(static_cast<ID3D12Resource *>(resource));
        found != scratch_maps.end()) {
        if (found->second.upload)
            found->second.upload->Release();
        scratch_maps.erase(found);
    }
}
std::uint64_t copyable_bytes(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc) {
    const UINT count =
        std::max<UINT>(desc.MipLevels, 1) * (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                 ? 1
                                                 : std::max<UINT>(desc.DepthOrArraySize, 1));
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, count, 0, nullptr, nullptr, nullptr, &total);
    return total;
}
void *scratch_memory(ID3D12Resource *self) {
    ID3D12Device *device = nullptr;
    if (FAILED(self->GetDevice(IID_PPV_ARGS(&device))))
        return nullptr;
    const auto desc = self->GetDesc();
    auto size = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && size != ~0ull)
        size = std::max(size, copyable_bytes(device, desc));
    device->Release();
    if (size == ~0ull)
        return nullptr;
    const std::lock_guard lock(scratch_mutex);
    const bool known = scratch_maps.contains(self);
    auto &scratch = scratch_maps[self];
    if (scratch.size < size) {
        const auto alloc_size = size + std::max<std::uint64_t>(size * 2, 65536ull);
        scratch = {VirtualAlloc(nullptr, static_cast<SIZE_T>(alloc_size),
                                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE),
                   size};
        if (!known)
            if (ID3DDestructionNotifier *notifier = nullptr;
                SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&notifier))) && notifier) {
                UINT id = 0;
                notifier->RegisterDestructionCallback([](void *gone) { forget_scratch(gone); },
                                                      self, &id);
                notifier->Release();
            }
        if (static std::atomic<int> shown{0}; shown++ < 4) {
            std::fprintf(stderr,
                         "[Runtime] the title writes a %llux%u texture's memory: what it writes "
                         "there goes to the texture before the next lists a direct queue runs\n",
                         desc.Width, desc.Height);
            std::fflush(stderr);
        }
    }
    return scratch.memory;
}
} // namespace impl

using namespace impl;
std::vector<ID3D12Resource *> written_textures() {
    const std::lock_guard lock(scratch_mutex);
    std::vector<ID3D12Resource *> textures;
    for (const auto &[texture, scratch] : scratch_maps)
        if (scratch.memory && texture->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            texture->AddRef();
            textures.push_back(texture);
        }
    return textures;
}
namespace impl {
void upload_scratch(ID3D12CommandQueue *queue) {
    if (!is_direct_queue(queue))
        return;
    struct Written {
        ID3D12Resource *texture, *upload;
        std::uint64_t size;
    };
    std::vector<Written> written;
    ID3D12Device *device = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
        return;
    {
        const std::lock_guard lock(scratch_mutex);
        for (auto &[texture, scratch] : scratch_maps) {
            if (!scratch.memory || texture->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                continue;
            void *pages[1];
            ULONG_PTR count = 1;
            ULONG granularity = 0;
            if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, scratch.memory,
                              static_cast<SIZE_T>(scratch.size), pages, &count, &granularity) ||
                !count)
                continue;
            ResetWriteWatch(scratch.memory, static_cast<SIZE_T>(scratch.size));
            if (!scratch.upload) {
                const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
                const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                               0,
                                               scratch.size,
                                               1,
                                               1,
                                               1,
                                               DXGI_FORMAT_UNKNOWN,
                                               {1, 0},
                                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                               D3D12_RESOURCE_FLAG_NONE};
                if (FAILED(device->CreateCommittedResource(
                        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                        nullptr, IID_PPV_ARGS(&scratch.upload))) ||
                    FAILED(scratch.upload->Map(0, nullptr, &scratch.staged))) {
                    if (scratch.upload)
                        scratch.upload->Release();
                    scratch.upload = nullptr;
                    continue;
                }
            }
            // what the title has now, which the copy reads when the queue gets to it
            std::memcpy(scratch.staged, scratch.memory, static_cast<std::size_t>(scratch.size));
            texture->AddRef();
            written.push_back({texture, scratch.upload, scratch.size});
        }
    }
    if (written.empty()) {
        device->Release();
        return;
    }
    // one list a time, made again once the queue is done with the one before
    static std::mutex list_mutex;
    static ID3D12CommandAllocator *allocator = nullptr;
    static ID3D12GraphicsCommandList *list = nullptr;
    static ID3D12Fence *fence = nullptr;
    static UINT64 value = 0;
    const std::lock_guard lock(list_mutex);
    if (!list && (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        IID_PPV_ARGS(&allocator))) ||
                  FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
                                                   nullptr, IID_PPV_ARGS(&list))) ||
                  FAILED(list->Close()) ||
                  FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))) {
        list = nullptr;
        device->Release();
        return;
    }
    if (fence->GetCompletedValue() < value) {
        const auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 2000);
        CloseHandle(event);
    }
    allocator->Reset();
    list->Reset(allocator, nullptr);
    for (const auto &one : written) {
        const auto desc = one.texture->GetDesc();
        const UINT count = std::max<UINT>(desc.MipLevels, 1) *
                           (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                ? 1
                                : std::max<UINT>(desc.DepthOrArraySize, 1));
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
        UINT64 total = 0;
        device->GetCopyableFootprints(&desc, 0, count, 0, footprints.data(), nullptr, nullptr,
                                      &total);
        if (total > one.size)
            continue;
        const auto state = tracked_state(one.texture, D3D12_RESOURCE_STATE_COMMON);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {one.texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state,
                              D3D12_RESOURCE_STATE_COPY_DEST};
        if (state != D3D12_RESOURCE_STATE_COPY_DEST)
            list->ResourceBarrier(1, &barrier);
        for (UINT n = 0; n < count; ++n) {
            const D3D12_TEXTURE_COPY_LOCATION to{
                one.texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = n}};
            const D3D12_TEXTURE_COPY_LOCATION from{one.upload,
                                                   D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                                   {.PlacedFootprint = footprints[n]}};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        if (state != D3D12_RESOURCE_STATE_COPY_DEST)
            list->ResourceBarrier(1, &barrier);
    }
    if (SUCCEEDED(list->Close())) {
        ID3D12CommandList *const lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++value);
    }
    for (const auto &one : written)
        one.texture->Release();
    if (static std::atomic<int> shown{0}; shown++ < 4) {
        std::fprintf(stderr,
                     "[Runtime] %zu textures the title wrote through its memory copied in\n",
                     written.size());
        std::fflush(stderr);
    }
    device->Release();
}
HRESULT STDMETHODCALLTYPE map_resource(ID3D12Resource *self, UINT subresource,
                                       const D3D12_RANGE *range, void **data) {
    if (data && self->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        *data = scratch_memory(self);
        return *data ? S_OK : E_OUTOFMEMORY;
    }
    using Map = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, const D3D12_RANGE *, void **);
    const auto result = original<Map>(self, 8)(self, subresource, range, data);
    if (SUCCEEDED(result) || !data)
        return result;
    *data = scratch_memory(self);
    if (!*data) {
        const auto desc = self->GetDesc();
        std::fprintf(stderr,
                     "[Runtime] Map of subresource %u of a resource of dimension %d %llux%u "
                     "format %d flags 0x%x: 0x%08lx\n",
                     subresource, desc.Dimension, desc.Width, desc.Height, desc.Format, desc.Flags,
                     static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    return *data ? S_OK : result;
}
void STDMETHODCALLTYPE unmap_resource(ID3D12Resource *self, UINT subresource,
                                      const D3D12_RANGE *range) {
    {
        const std::lock_guard lock(scratch_mutex);
        if (scratch_maps.contains(self))
            return;
    }
    using Unmap = void(STDMETHODCALLTYPE *)(void *, UINT, const D3D12_RANGE *);
    original<Unmap>(self, 9)(self, subresource, range);
}
std::mutex placed_texture_mutex;
std::map<const void *, PlacedTexture> placed_textures;
std::multimap<std::uint64_t, const void *> placed_textures_by_va;
void forget_placed_texture(void *resource) {
    {
        const std::lock_guard lock(placed_texture_mutex);
        if (const auto it = placed_textures.find(resource); it != placed_textures.end()) {
            const auto va = it->second.address;
            for (auto [at, stop] = placed_textures_by_va.equal_range(va); at != stop; ++at) {
                if (at->second == resource) {
                    placed_textures_by_va.erase(at);
                    break;
                }
            }
            placed_textures.erase(it);
        }
    }
    forget_aliased_involving(resource);
}
void note_placed_texture(ID3D12Resource *resource, std::uint64_t address,
                         const D3D12_RESOURCE_DESC &desc) {
    ID3DDestructionNotifier *notifier = nullptr;
    // without a way to tell when it goes, it is not followed: its pointer may be another's later
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&notifier))) || !notifier)
        return;
    UINT id = 0;
    const auto registered = notifier->RegisterDestructionCallback(
        [](void *gone) { forget_placed_texture(gone); }, resource, &id);
    notifier->Release();
    if (FAILED(registered))
        return;
    const std::lock_guard lock(placed_texture_mutex);
    if (const auto prev = placed_textures.find(resource); prev != placed_textures.end()) {
        for (auto [at, stop] = placed_textures_by_va.equal_range(prev->second.address); at != stop;
             ++at) {
            if (at->second == resource) {
                placed_textures_by_va.erase(at);
                break;
            }
        }
    }
    placed_textures[resource] = {address, desc};
    placed_textures_by_va.emplace(address, resource);
}
bool placed_texture_address(const void *resource, std::uint64_t &address) {
    const std::lock_guard lock(placed_texture_mutex);
    const auto found = placed_textures.find(resource);
    if (found == placed_textures.end())
        return false;
    address = found->second.address;
    return true;
}
ID3D12Resource *texture_placed_at(std::uint64_t address, const D3D12_RESOURCE_DESC &of) {
    const std::lock_guard lock(placed_texture_mutex);
    for (auto [at, stop] = placed_textures_by_va.equal_range(address); at != stop; ++at) {
        const auto pt = placed_textures.find(at->second);
        if (pt == placed_textures.end())
            continue;
        const auto &d = pt->second.desc;
        if (d.Dimension == of.Dimension && d.Width == of.Width && d.Height == of.Height &&
            d.DepthOrArraySize == of.DepthOrArraySize && d.MipLevels == of.MipLevels &&
            d.Format == of.Format)
            return static_cast<ID3D12Resource *>(const_cast<void *>(at->second));
    }
    return nullptr;
}
ID3D12Resource *texture_alias_at(std::uint64_t address, const D3D12_RESOURCE_DESC &of) {
    const auto elem = element_bytes(of.Format);
    if (!elem || of.SampleDesc.Count > 1)
        return nullptr;
    const std::lock_guard lock(placed_texture_mutex);
    for (auto [at, stop] = placed_textures_by_va.equal_range(address); at != stop; ++at) {
        const auto pt = placed_textures.find(at->second);
        if (pt == placed_textures.end())
            continue;
        const auto &d = pt->second.desc;
        if (d.Dimension == of.Dimension && d.Width == of.Width && d.Height == of.Height &&
            d.DepthOrArraySize == of.DepthOrArraySize && d.MipLevels == of.MipLevels &&
            d.SampleDesc.Count <= 1 && d.Format != of.Format &&
            !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
            (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
            element_bytes(d.Format) == elem)
            return static_cast<ID3D12Resource *>(const_cast<void *>(at->second));
    }
    return nullptr;
}
std::uint64_t synthetic_texture_address(ID3D12Resource *self, const D3D12_RESOURCE_DESC &desc) {
    static std::mutex syn_mutex;
    static std::uintptr_t syn_base = 0, syn_end = 0, syn_next = 0;
    ID3D12Device *device = nullptr;
    UINT64 raw_bytes = 65536;
    if (SUCCEEDED(self->GetDevice(IID_PPV_ARGS(&device))) && device) {
        raw_bytes = std::max<UINT64>(copyable_bytes(device, desc), 65536);
        device->Release();
    }
    // as much as the texture takes in the console's tiling, which pads past the linear size
    raw_bytes = std::max<UINT64>(raw_bytes, modules::d3d12_placement_bytes(desc));
    const auto span = (raw_bytes + 65535ull) & ~65535ull;
    const std::lock_guard lock(syn_mutex);
    if (!syn_base || syn_next + span > syn_end) {
        constexpr SIZE_T chunk = 4ull << 30;
        MEM_ADDRESS_REQUIREMENTS req{};
        req.Alignment = 65536;
        req.HighestEndingAddress = reinterpret_cast<void *>((1ull << 40) - 1);
        MEM_EXTENDED_PARAMETER param{};
        param.Type = MemExtendedParameterAddressRequirements;
        param.Pointer = &req;
        void *mem = VirtualAlloc2(GetCurrentProcess(), nullptr, chunk, MEM_RESERVE, PAGE_NOACCESS,
                                  &param, 1);
        if (!mem)
            mem = VirtualAlloc(nullptr, chunk, MEM_RESERVE, PAGE_NOACCESS);
        if (!mem)
            return 0;
        syn_base = syn_next = reinterpret_cast<std::uintptr_t>(mem);
        syn_end = syn_base + chunk;
    }
    const auto out = syn_next;
    syn_next += span;
    // On the console this address is the texture's memory, and a title may fill the texture by
    // writing there (Unity reads the texture's file straight into it). Memory that is only
    // reserved faults on that write, so it is there to be written; resource_address has what
    // lands in it followed into the host's texture.
    if (!VirtualAlloc(reinterpret_cast<void *>(out), span, MEM_COMMIT, PAGE_READWRITE))
        std::fprintf(stderr, "[Runtime] no memory behind a texture's address %llx (%llu bytes)\n",
                     static_cast<unsigned long long>(out), static_cast<unsigned long long>(span));
    return out;
}
std::uint64_t STDMETHODCALLTYPE resource_address(ID3D12Resource *self) {
    if (std::uint64_t address = 0; mapped_address(self, address))
        return address;
    if (std::uint64_t address = 0; placed_texture_address(self, address))
        return address;
    auto address = original<std::uint64_t(STDMETHODCALLTYPE *)(void *)>(self, 11)(self);
    // the host has no address for a texture; the console's is its memory
    if (!address) {
        const auto desc = self->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            address = synthetic_texture_address(self, desc);
            if (address)
                note_placed_texture(self, address, desc);
            // what the title writes there is the texture's contents, as with one it placed
            // in its own memory; nothing is uploaded before it writes
            if (address && !(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
                modules::track_placement(self, reinterpret_cast<const void *>(address),
                                         console == Target::scarlett ? &desc : nullptr, desc.Format,
                                         false);
        } else {
            address = reinterpret_cast<std::uint64_t>(scratch_memory(self));
        }
    }
    return address;
}
void mappable_resource(void *resource) {
    console_vtable<Family::resource>(resource, 15, 17,
                                     {{8, reinterpret_cast<Slot>(&map_resource)},
                                      {9, reinterpret_cast<Slot>(&unmap_resource)},
                                      {11, reinterpret_cast<Slot>(&resource_address)}});
}
HRESULT STDMETHODCALLTYPE device_query(ID3D12Device *self, REFIID iid, void **object) {
    if (object && is_any<IDXGIObject, IDXGIDevice, IDXGIDevice1, IDXGIDevice2>(iid)) {
        *object = static_cast<IDXGIDevice1 *>(
            Microsoft::WRL::Make<D3D12DxgiDevice>(self->GetAdapterLuid()).Detach());
        return S_OK;
    }
    // ID3D12Device8 had another interface ID in the kits than the one the desktop shipped with
    static constexpr GUID kit_device8{
        0x728f1fa2, 0xea11, 0x4a9f, {0x9b, 0x52, 0x9b, 0x42, 0xa4, 0x84, 0xd5, 0xc9}};
    const auto query = original<HRESULT(STDMETHODCALLTYPE *)(void *, REFIID, void **)>(self, 0);
    const GUID &mapped = iid == kit_device8 ? __uuidof(ID3D12Device8) : host_d3d12_iid(iid);
    const auto result = query(self, mapped, object);
    // ID3D12Device9 to 11 of the later kits, where the host has no such device: the same
    // object, whose methods past ID3D12Device8's say which they are when called
    static constexpr GUID later_devices[]{
        {0x4c80e962, 0xf032, 0x4f60, {0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c}},
        {0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}},
        {0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}}};
    if (result != E_NOINTERFACE || !object ||
        std::none_of(std::begin(later_devices), std::end(later_devices),
                     [&](const GUID &later) { return iid == later; }))
        return result;
    return query(self, __uuidof(ID3D12Device8), object);
}
HRESULT STDMETHODCALLTYPE check_feature_support(ID3D12Device *self, D3D12_FEATURE feature,
                                                void *data, UINT size) {
    using Check = HRESULT(STDMETHODCALLTYPE *)(void *, D3D12_FEATURE, void *, UINT);
    const auto check = original<Check>(self, 13);
    // What a format of the console's own can do is what its stand-in on the host can (see
    // host_format): the structures that name one begin with it
    if ((feature == D3D12_FEATURE_FORMAT_SUPPORT || feature == D3D12_FEATURE_FORMAT_INFO ||
         feature == D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS) &&
        data && size >= sizeof(DXGI_FORMAT)) {
        DXGI_FORMAT format;
        std::memcpy(&format, data, sizeof format);
        const auto host =
            host_format(self, format,
                        format == XBOX_DXGI_FORMAT_D16_UNORM_S8_UINT ? FormatUse::depth_view
                                                                     : FormatUse::shader_view);
        if (host != format) {
            std::memcpy(data, &host, sizeof host);
            const auto result = check(self, feature, data, size);
            std::memcpy(data, &format, sizeof format);
            return result;
        }
    }
    auto result = check(self, feature, data, size);
    if (result != E_INVALIDARG || !data)
        return result;
    std::vector<std::uint8_t> input(static_cast<std::uint8_t *>(data),
                                    static_cast<std::uint8_t *>(data) + size);
    for (UINT smaller = size - 4; smaller >= 4 && smaller + 32 >= size; smaller -= 4) {
        std::memcpy(data, input.data(), size);
        if (SUCCEEDED(result = check(self, feature, data, smaller))) {
            std::memset(static_cast<std::uint8_t *>(data) + smaller, 0, size - smaller);
            break;
        }
    }
    return result;
}
UINT console_stride(D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? 32
           : type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV       ? 112
           : type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV       ? 128
                                                          : 16;
}
UINT STDMETHODCALLTYPE descriptor_increment(ID3D12Device *, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return console_stride(type);
}
std::mutex shadow_mutex;
std::map<std::uintptr_t, ShadowHeap> shadow_heaps; // by base
std::map<void *, std::uintptr_t> shadow_of;        // heap -> base
void *low_memory(std::size_t bytes) {
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.HighestEndingAddress = reinterpret_cast<void *>(0xffff'ffffull);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return VirtualAlloc2(nullptr, nullptr, (bytes + 0xffff) & ~std::size_t{0xffff},
                         MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE, &parameter, 1);
}
const ShadowHeap *shadow_heap(std::uintptr_t address) {
    auto found = shadow_heaps.upper_bound(address);
    if (found == shadow_heaps.begin())
        return nullptr;
    --found;
    return address < found->second.end ? &found->second : nullptr;
}
D3D12_CPU_DESCRIPTOR_HANDLE host_slot(const ShadowHeap &heap, std::uintptr_t at) {
    const auto index = std::min<std::uintptr_t>(
        (at - heap.base) / heap.stride, (heap.twin ? heap.twin->count : heap.host_count) - 1);
    return {heap.host.ptr + index * heap.host_stride};
}
D3D12_CPU_DESCRIPTOR_HANDLE host_handle(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const std::lock_guard lock(shadow_mutex);
    if (const auto *heap = shadow_heap(handle.ptr))
        return host_slot(*heap, handle.ptr);
    return handle;
}
std::mutex memory_view_mutex;
std::map<std::uint64_t, MemoryView> memory_views;
std::map<std::uint64_t, BufferView> buffer_views; // under memory_view_mutex
std::map<std::uint64_t, UavBufferView> uav_views; // under memory_view_mutex
std::atomic<bool> console_heap_shaders_active{false};
std::map<std::uint64_t, std::string> lost_views; // under memory_view_mutex
void wrote(const ShadowHeap &heap, std::uintptr_t at, std::size_t slots) {
    if (heap.twin)
        heap.twin->wrote((at - heap.base) / heap.stride, slots);
}
void wrote(D3D12_CPU_DESCRIPTOR_HANDLE handle, std::size_t slots) {
    const std::lock_guard lock(shadow_mutex);
    if (const auto *heap = shadow_heap(handle.ptr))
        wrote(*heap, handle.ptr, slots);
}
void wrote_slot(std::uint64_t slot) {
    const std::lock_guard lock(shadow_mutex);
    for (const auto &[base, heap] : shadow_heaps)
        if (auto *const twin = heap.twin.get();
            twin && slot >= twin->start.ptr &&
            slot < twin->start.ptr + std::uint64_t{twin->count} * twin->step) {
            twin->wrote((slot - twin->start.ptr) / twin->step);
            return;
        }
}
void copy_twins() {
    std::vector<std::shared_ptr<Twin>> twins;
    {
        const std::lock_guard lock(shadow_mutex);
        for (const auto &[base, heap] : shadow_heaps)
            if (heap.twin && heap.twin->any.exchange(false, std::memory_order_acq_rel))
                twins.push_back(heap.twin);
    }
    using Copy = void(STDMETHODCALLTYPE *)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                           D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
    for (const auto &twin : twins) {
        const auto copy = original<Copy>(twin->device, 24);
        for (std::size_t group = 0; group < (std::size_t{twin->count} + 4095) / 4096; ++group) {
            auto marked = twin->words[group].exchange(0, std::memory_order_acq_rel);
            while (marked) {
                const auto word = group * 64 + static_cast<unsigned>(std::countr_zero(marked));
                marked &= marked - 1;
                auto bits = twin->written[word].exchange(0, std::memory_order_acq_rel);
                while (bits) {
                    const auto first = static_cast<unsigned>(std::countr_zero(bits));
                    const auto run = static_cast<unsigned>(std::countr_one(bits >> first));
                    const auto index = word * 64 + first;
                    // past `limit` the slots go to the ring as lists read them
                    if (index < twin->limit)
                        copy(twin->device,
                             static_cast<UINT>(std::min<std::size_t>(run, twin->limit - index)),
                             {twin->visible.ptr + index * twin->step},
                             {twin->start.ptr + index * twin->step}, twin->type);
                    bits = run + first >= 64 ? 0 : bits & ~(((1ull << run) - 1) << first);
                }
            }
        }
    }
}
bool safe_shadow_read(std::uintptr_t src, void *dst, std::size_t bytes) {
    XV_TRY {
        std::memcpy(dst, reinterpret_cast<const void *>(src), bytes);
        return true;
    }
    XV_EXCEPT(GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                               : EXCEPTION_CONTINUE_SEARCH) {
        std::memset(dst, 0, bytes);
        return false;
    }
}
bool safe_shadow_write(std::uintptr_t dst, const void *src, std::size_t bytes) {
    XV_TRY {
        std::memcpy(reinterpret_cast<void *>(dst), src, bytes);
        return true;
    }
    XV_EXCEPT(GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                               : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
void set_mark(const ShadowHeap &heap, std::uintptr_t at) {
    at = heap.base + (at - heap.base) / heap.stride * heap.stride;
    const std::uint64_t words[2]{host_mark, host_slot(heap, at).ptr};
    if (safe_shadow_write(at, words, sizeof words))
        wrote(heap, at);
}
void mark_host(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    std::uint64_t slot = 0;
    {
        const std::lock_guard lock(shadow_mutex);
        if (const auto *heap = shadow_heap(handle.ptr)) {
            set_mark(*heap, handle.ptr);
            slot = host_slot(*heap, handle.ptr).ptr;
        }
    }
    const std::lock_guard lock(memory_view_mutex);
    memory_views.erase(slot);
    buffer_views.erase(slot);
}
void keep_memory_view(const MemoryView &view) {
    const auto slot = host_handle(view.handle).ptr;
    const std::lock_guard lock(memory_view_mutex);
    if (memory_views.size() > 200'000)
        memory_views.clear();
    memory_views[slot] = view;
}
bool live_slot(D3D12_DESCRIPTOR_HEAP_TYPE type, std::uint64_t handle) {
    const std::lock_guard lock(shadow_mutex);
    for (const auto &[base, heap] : shadow_heaps) {
        const auto size = (heap.end - heap.base) / heap.stride * heap.host_stride;
        if (heap.type == type && handle >= heap.host.ptr && handle - heap.host.ptr < size)
            return (handle - heap.host.ptr) % heap.host_stride == 0;
    }
    return false;
}
void resolve(const ShadowHeap &heap, std::uintptr_t at) {
    at = heap.base + (at - heap.base) / heap.stride * heap.stride;
    std::uint64_t words[2];
    if (!safe_shadow_read(at, words, sizeof words))
        return;
    const auto own = host_slot(heap, at);
    if (words[0] != host_mark || words[1] == own.ptr || words[1] == 0)
        return;
    // the slot it names may have gone with its heap, or the title may be writing here now
    if (!live_slot(heap.type, words[1]))
        return;
    using Copy = void(STDMETHODCALLTYPE *)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                           D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
    original<Copy>(heap.device, 24)(heap.device, 1, own, D3D12_CPU_DESCRIPTOR_HANDLE{words[1]},
                                    heap.type);
    set_mark(heap, at);
    // what is known of the descriptor goes with it
    const std::lock_guard lock(memory_view_mutex);
    if (const auto found = memory_views.find(words[1]); found != memory_views.end()) {
        auto view = found->second;
        view.handle.ptr = at;
        memory_views[own.ptr] = view;
    } else {
        memory_views.erase(own.ptr);
    }
    if (const auto found = lost_views.find(words[1]); found != lost_views.end())
        lost_views[own.ptr] = found->second;
    if (const auto found = buffer_views.find(words[1]); found != buffer_views.end())
        buffer_views[own.ptr] = found->second;
    else
        buffer_views.erase(own.ptr);
    if (const auto found = uav_views.find(words[1]); found != uav_views.end())
        uav_views[own.ptr] = found->second;
    else
        uav_views.erase(own.ptr);
}
D3D12_CPU_DESCRIPTOR_HANDLE host_view(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    ShadowHeap heap;
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *found = shadow_heap(handle.ptr);
        if (!found)
            return handle;
        heap = *found;
    }
    resolve(heap, handle.ptr);
    return host_slot(heap, handle.ptr);
}
bool null_buffer(const std::uint32_t *words) { return words[2] == 1 && words[3] == 0x0002403c; }
// Whether the host can view constants where the title put them. The desktop's Direct3D 12
// wants them at multiples of 256 bytes; the console takes any 16, and an Xbox One title packs
// a draw's buffers one right after another (Unity: 0x..00, 0x..b0, 0x..220). Those addresses
// are the host's own (see gpu_address), so they are passed on as they are: vkd3d-proton takes
// any (Vulkan asks for 16 at most), and a view of nothing, the alternative, draws nothing.
bool constants_placeable(std::uint64_t location) {
    return location && (console == Target::durango ? !(location & 15) : !(location & 255));
}
// The bytes of a constant buffer descriptor: an Xbox One title's counts 16-byte rows in the
// third word (the field read as a stride elsewhere holds 15 there)
std::uint64_t constants_bytes(const std::uint32_t *words, std::uint64_t by_stride) {
    return console == Target::durango ? std::uint64_t{words[2]} * 16 : by_stride;
}
void decode_written_in(const ShadowHeap &found, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const auto *const heap = found.base ? &found : nullptr;
    if (!heap || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        return;
    std::uint32_t words[8]{};
    const std::size_t copy_len =
        std::min<std::size_t>(sizeof words, heap->end > handle.ptr ? heap->end - handle.ptr : 16);
    if (!safe_shadow_read(handle.ptr, words, copy_len))
        return;
    std::uint64_t first;
    std::memcpy(&first, words, sizeof first);
    if (first == host_mark)
        resolve(*heap, handle.ptr);
    if (first == host_mark || (first == 0 && words[2] == 0 && words[3] == 0) ||
        null_buffer(words) || is_unmarked(handle.ptr, words))
        return;
    // what kinds of descriptors titles write, by the type in the last dword (buffers 0, images
    // 8 and up), once each
    if (static std::atomic<std::uint32_t> seen{0}; std::getenv("XV_D3D_TRACE")) {
        const std::uint32_t bit = 1u << (words[3] >> 28);
        if (!(seen.fetch_or(bit) & bit))
            std::fprintf(stderr, "[Runtime] descriptor written by the title: %08x %08x %08x %08x\n",
                         words[0], words[1], words[2], words[3]);
    }
    const unsigned top_nibble = words[3] >> 28;
    if (top_nibble == 5u || top_nibble >= 8u) {
        decode_as(*heap, handle.ptr, D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
        return;
    }
    const std::uint64_t address = descriptor_address(first);
    const std::uint32_t stride = (words[1] >> 16) & 0x3fff;
    const std::uint64_t size = std::uint64_t{words[2]} * (stride ? stride : 1);
    D3D12_CONSTANT_BUFFER_VIEW_DESC view{
        gpu_address(address), static_cast<UINT>(std::min<std::uint64_t>(
                                  (constants_bytes(words, size) + 255) & ~255ull, 65536))};
    if (console == Target::scarlett && (view.BufferLocation & 255) && view.SizeInBytes) {
        if (const auto avail =
                readable_bytes(reinterpret_cast<const void *>(address), view.SizeInBytes))
            if (const auto copy = ring_copy(reinterpret_cast<const void *>(address), avail))
                view.BufferLocation = copy;
    }
    // memory the host's GPU cannot see: a view of nothing
    if (!constants_placeable(view.BufferLocation))
        view = {};
    using Create = void(STDMETHODCALLTYPE *)(void *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
    original<Create>(heap->device, 17)(heap->device, &view, host_handle(handle));
    wrote(*heap, handle.ptr);
}
const AllocationHooks *allocation_hooks(const void *caller) {
    static const AllocationHooks *const hooks = [caller]() -> const AllocationHooks * {
        const auto *const base =
            static_cast<const std::uint8_t *>(detail::title_image_base(caller));
        if (!base)
            return nullptr;
        const auto *const dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        const auto *const nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        const auto &directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!directory.VirtualAddress || !directory.Size)
            return nullptr;
        const auto *const exports =
            reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + directory.VirtualAddress);
        const auto *const names = reinterpret_cast<const DWORD *>(base + exports->AddressOfNames);
        const auto *const ordinals =
            reinterpret_cast<const WORD *>(base + exports->AddressOfNameOrdinals);
        const auto *const functions =
            reinterpret_cast<const DWORD *>(base + exports->AddressOfFunctions);
        for (DWORD i = 0; i < exports->NumberOfNames; ++i)
            if (!std::strcmp(reinterpret_cast<const char *>(base + names[i]),
                             "__XMemAllocationHooks__"))
                return reinterpret_cast<const AllocationHooks *>(base + functions[ordinals[i]]);
        return nullptr;
    }();
    return hooks && hooks->allocate && hooks->free ? hooks : nullptr;
}
void *title_heap_memory(const void *caller, std::size_t bytes) {
    const auto *const hooks = allocation_hooks(caller);
    if (!hooks)
        return nullptr;
    auto *const memory = hooks->allocate(bytes, descriptor_heap_object);
    MEMORY_BASIC_INFORMATION info{};
    if (std::getenv("XV_D3D_TRACE")) {
        VirtualQuery(memory, &info, sizeof info);
        std::fprintf(
            stderr,
            "[Runtime] descriptor heap of %zu bytes: the title gives %p (type 0x%lx state 0x%lx)%c",
            bytes, memory, info.Type, info.State, 10);
        std::fflush(stderr);
    }
    if (memory && VirtualQuery(memory, &info, sizeof info) && info.Type == MEM_MAPPED &&
        info.State == MEM_COMMIT)
        return memory;
    if (memory)
        hooks->free(memory, descriptor_heap_object);
    return nullptr;
}
void register_shadow(ID3D12Device *device, void *heap, const D3D12_DESCRIPTOR_HEAP_DESC &desc,
                     D3D12_CPU_DESCRIPTOR_HANDLE host, std::uint64_t gpu, void *title_memory,
                     UINT host_count) {
    const UINT stride = console_stride(desc.Type);
    auto *const memory =
        title_memory ? title_memory : low_memory(std::size_t{desc.NumDescriptors} * stride);
    if (!memory) {
        std::fprintf(stderr, "[Runtime] no memory below 4 GiB for a descriptor heap\n");
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    const bool visible = (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    const UINT host_stride = device->GetDescriptorHandleIncrementSize(desc.Type);
    // the twin of a heap shaders see; without one the host's descriptors are made in it
    std::shared_ptr<Twin> twin;
    if (visible) {
        const auto host_visible = host;
        D3D12_DESCRIPTOR_HEAP_DESC twin_desc = desc;
        twin_desc.Flags &= ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        void *made = nullptr;
        using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *,
                                                    REFIID, void **);
        if (SUCCEEDED(original<Create>(device, 14)(device, &twin_desc,
                                                   __uuidof(ID3D12DescriptorHeap), &made)) &&
            made) {
            twin = std::make_shared<Twin>(device, static_cast<ID3D12DescriptorHeap *>(made),
                                          host_visible, desc.Type, twin_desc.NumDescriptors,
                                          host_stride);
            host = twin->start;
            // an eighth of the host's heap, 128 Ki slots at most, for the ring: a title that
            // goes round all of its heap in turn uses a few tables of the far part a frame.
            // Keep the very last visible slot as a permanent null descriptor for clamped indices.
            if (host_count < desc.NumDescriptors && host_count > 1) {
                const UINT reserved = std::min(host_count / 8, 131072u);
                twin->ring_count = reserved > 1 ? reserved - 1 : 0;
                twin->limit = twin->ring_first = host_count - 1 - twin->ring_count;
            }
            const UINT visible_count = std::min(host_count, desc.NumDescriptors);
            if (visible_count > 0 && (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                                      desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
                if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
                    null_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    null_srv.Texture2D.MipLevels = 1;
                    original<void(STDMETHODCALLTYPE *)(void *, void *, const void *,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 18)(
                        device, nullptr, &null_srv, twin->start);
                } else {
                    D3D12_SAMPLER_DESC def{};
                    def.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                    def.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    def.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    def.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    def.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                    def.MaxLOD = 3.402823466e+38f;
                    original<void(STDMETHODCALLTYPE *)(void *, const void *,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 22)(
                        device, &def, twin->start);
                }
                using Copy = void(STDMETHODCALLTYPE *)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                       D3D12_CPU_DESCRIPTOR_HANDLE,
                                                       D3D12_DESCRIPTOR_HEAP_TYPE);
                const auto copy = original<Copy>(device, 24);
                for (UINT filled = 1; filled < visible_count; filled *= 2)
                    copy(device, std::min(filled, visible_count - filled),
                         {twin->start.ptr + std::uint64_t{filled} * host_stride}, twin->start,
                         desc.Type);
                copy(device, visible_count, host_visible, twin->start, desc.Type);
            }
        }
    }
    const std::lock_guard lock(shadow_mutex);
    shadow_heaps[base] = {base,
                          base + std::size_t{desc.NumDescriptors} * stride,
                          host,
                          stride,
                          desc.Type,
                          device,
                          visible,
                          gpu,
                          host_stride,
                          heap,
                          title_memory != nullptr,
                          host_count,
                          std::move(twin)};
    shadow_of[heap] = base;
}
void decode_written_heaps() {
    static std::mutex decode_heaps_mutex;
    const std::lock_guard decode_lock(decode_heaps_mutex);
    std::vector<ShadowHeap> heaps;
    {
        const std::lock_guard lock(shadow_mutex);
        for (const auto &[base, heap] : shadow_heaps)
            if (heap.shader_visible && heap.type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                heaps.push_back(heap);
    }
    std::vector<void *> pages(4096);
    for (const auto &heap : heaps) {
        ULONG_PTR count = pages.size();
        ULONG size = 0;
        const auto bytes = ((heap.end - heap.base) + 0xffff) & ~std::uintptr_t{0xffff};
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void *>(heap.base), bytes,
                          pages.data(), &count, &size) != 0)
            continue;
        for (ULONG_PTR i = 0; i < count; ++i) {
            const auto page = reinterpret_cast<std::uintptr_t>(pages[i]);
            const auto first = std::max(heap.base, page);
            const auto last = std::min(heap.end, page + size);
            for (auto at =
                     heap.base + (first - heap.base + heap.stride - 1) / heap.stride * heap.stride;
                 at + heap.stride <= last; at += heap.stride)
                decode_written_in(heap, {at});
        }
    }
}
void decode_written(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    ShadowHeap found{};
    {
        const std::lock_guard lock(shadow_mutex);
        if (const auto *const live = shadow_heap(handle.ptr))
            found = *live;
    }
    if (found.base)
        decode_written_in(found, handle);
}
std::mutex heap_proxy_mutex;
std::atomic<unsigned> shadows_released{0};
std::set<const void *> heap_proxies;
ID3D12DescriptorHeap *host_heap(void *heap) {
    const std::lock_guard lock(heap_proxy_mutex);
    return heap_proxies.contains(heap) ? static_cast<HeapProxy *>(heap)->host
                                       : static_cast<ID3D12DescriptorHeap *>(heap);
}
std::uint64_t STDMETHODCALLTYPE cpu_heap_start(void *self) {
    const std::lock_guard lock(shadow_mutex);
    const auto found = shadow_of.find(self);
    return found != shadow_of.end()
               ? found->second
               : static_cast<HeapProxy *>(self)->host->GetCPUDescriptorHandleForHeapStart().ptr;
}
std::uint64_t STDMETHODCALLTYPE gpu_heap_start(void *self) {
    {
        const std::lock_guard lock(shadow_mutex);
        const auto found = shadow_of.find(self);
        if (found != shadow_of.end() && shadow_heaps[found->second].shader_visible)
            return found->second;
    }
    return static_cast<HeapProxy *>(self)->host->GetGPUDescriptorHandleForHeapStart().ptr;
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE heap_method(void *self, std::uint64_t a, std::uint64_t b,
                                            std::uint64_t c, std::uint64_t d) {
    auto *const host = static_cast<HeapProxy *>(self)->host;
    return reinterpret_cast<std::uint64_t(STDMETHODCALLTYPE *)(void *, std::uint64_t, std::uint64_t,
                                                               std::uint64_t, std::uint64_t)>(
        (*reinterpret_cast<Slot **>(host))[Index])(host, a, b, c, d);
}
HRESULT STDMETHODCALLTYPE heap_query(void *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    const auto &mapped = host_d3d12_iid(iid);
    if (is_any<IUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12DescriptorHeap>(
            mapped)) {
        ++static_cast<HeapProxy *>(self)->references;
        *object = self;
        return S_OK;
    }
    return static_cast<HeapProxy *>(self)->host->QueryInterface(mapped, object);
}
ULONG STDMETHODCALLTYPE heap_add_ref(void *self) {
    return ++static_cast<HeapProxy *>(self)->references;
}
ULONG STDMETHODCALLTYPE heap_release(void *self) {
    auto *const proxy = static_cast<HeapProxy *>(self);
    const auto left = --proxy->references;
    if (left == 0) {
        {
            const std::lock_guard lock(heap_proxy_mutex);
            heap_proxies.erase(proxy);
        }
        // its shadow goes with it: the host's descriptors it stood for are no more
        {
            const std::lock_guard lock(shadow_mutex);
            if (const auto found = shadow_of.find(proxy); found != shadow_of.end()) {
                if (!shadow_heaps[found->second].borrowed)
                    VirtualFree(reinterpret_cast<void *>(found->second), 0, MEM_RELEASE);
                shadow_heaps.erase(found->second);
                shadow_of.erase(found);
                ++shadows_released;
            }
        }
        if (proxy->suballocated_gpu)
            release_suballocated_visible_heap(proxy->host, proxy->suballocated_gpu,
                                              proxy->desc.NumDescriptors);
        note_default_visible_heap(proxy->host, proxy->desc.Type, true);
        proxy->host->Release();
        delete proxy;
    }
    return left;
}
D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE heap_get_desc(void *self,
                                                            D3D12_DESCRIPTOR_HEAP_DESC *out) {
    *out = static_cast<HeapProxy *>(self)->desc;
    return out;
}
template <std::size_t... Index> std::array<Slot, 11> heap_vtable_of(std::index_sequence<Index...>) {
    std::array<Slot, 11> vtable{reinterpret_cast<Slot>(&heap_method<Index>)...};
    vtable[0] = reinterpret_cast<Slot>(&heap_query);
    vtable[1] = reinterpret_cast<Slot>(&heap_add_ref);
    vtable[2] = reinterpret_cast<Slot>(&heap_release);
    vtable[8] = reinterpret_cast<Slot>(&heap_get_desc);
    vtable[9] = reinterpret_cast<Slot>(&cpu_heap_start);
    vtable[10] = reinterpret_cast<Slot>(&gpu_heap_start);
    return vtable;
}
std::array<Slot, 11> heap_vtable = heap_vtable_of(std::make_index_sequence<11>{});
std::atomic<bool> later_queue{false};
std::mutex buffer_mutex;
std::map<std::uint64_t, BufferRange> buffers_at;    // by start
std::map<std::uint64_t, MappedBuffer> mapped_at;    // by the address the title has
std::map<const void *, std::uint64_t> mapped_start; // by resource
std::atomic<bool> buffers_gone{false};
void forget_buffer(void *gone) {
    if (buffers_gone.load(std::memory_order_acquire))
        return;
    const std::lock_guard lock(buffer_mutex);
    if (const auto it = mapped_start.find(gone); it != mapped_start.end()) {
        if (const auto m = mapped_at.find(it->second);
            m != mapped_at.end() && m->second.resource == gone)
            mapped_at.erase(m);
        mapped_start.erase(it);
    }
    for (auto it = buffers_at.begin(); it != buffers_at.end();) {
        if (it->second.resource == gone)
            it = buffers_at.erase(it);
        else
            ++it;
    }
}
bool mapped_address(const void *resource, std::uint64_t &address) {
    const std::lock_guard lock(buffer_mutex);
    const auto found = mapped_start.find(resource);
    if (found == mapped_start.end())
        return false;
    address = found->second;
    return true;
}
std::mutex title_heap_mutex;
std::map<std::pair<ID3D12Device *, std::uint64_t>, TitleHeap> title_heaps;
std::deque<ReleasedTitleHeap> released_title_heaps;
std::once_flag title_heap_hooked;
void drain_released_title_heaps(ULONGLONG now) {
    while (!released_title_heaps.empty() && now - released_title_heaps.front().when > 20000) {
        auto &old = released_title_heaps.front().entry;
        if (old.buffer)
            old.buffer->Release();
        if (old.heap)
            old.heap->Release();
        released_title_heaps.pop_front();
    }
}
bool title_memory_buffer(std::uint64_t address, ID3D12Resource *&resource, std::uint64_t &offset,
                         std::uint64_t &contiguous, std::uint64_t &gpu) {
    if (!address || console != Target::scarlett)
        return false;
    auto *const device = d3d12_device.load();
    if (!device)
        return false;
    SectionSpan span{};
    if (!title_memory_section(static_cast<std::uintptr_t>(address), span) || !span.section)
        return false;
    std::call_once(title_heap_hooked, [] {
        on_section_released([](std::uint64_t id) {
            const auto now = GetTickCount64();
            const std::lock_guard lock(title_heap_mutex);
            for (auto it = title_heaps.begin(); it != title_heaps.end();) {
                if (it->first.second == id) {
                    if (it->second.buffer || it->second.heap)
                        released_title_heaps.push_back({it->second, now});
                    it = title_heaps.erase(it);
                } else {
                    ++it;
                }
            }
            drain_released_title_heaps(now);
        });
        static const auto cleanup_title_heaps = +[] {
            const std::lock_guard lock(title_heap_mutex);
            for (auto &[k, th] : title_heaps) {
                if (th.buffer)
                    th.buffer->Release();
                if (th.heap)
                    th.heap->Release();
            }
            title_heaps.clear();
            for (auto &[th, when] : released_title_heaps) {
                if (th.buffer)
                    th.buffer->Release();
                if (th.heap)
                    th.heap->Release();
            }
            released_title_heaps.clear();
        };
        std::atexit(cleanup_title_heaps);
        detail::set_fatal_cleanup(cleanup_title_heaps);
    });
    const auto key = std::make_pair(device, span.id);
    const std::lock_guard lock(title_heap_mutex);
    auto found = title_heaps.find(key);
    if (found == title_heaps.end()) {
        TitleHeap made{};
        ID3D12Device3 *dev3 = nullptr;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dev3));
        if (SUCCEEDED(hr) && dev3) {
            hr = dev3->OpenExistingHeapFromFileMapping(span.section, IID_PPV_ARGS(&made.heap));
            dev3->Release();
        }
        if (SUCCEEDED(hr) && made.heap) {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = span.section_size;
            desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            hr = device->CreatePlacedResource(made.heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, IID_PPV_ARGS(&made.buffer));
            if (SUCCEEDED(hr) && made.buffer) {
                made.gpu = made.buffer->GetGPUVirtualAddress();
                made.size = span.section_size;
                if (static std::atomic<bool> told{false}; !told.exchange(true)) {
                    std::fprintf(
                        stderr,
                        "[Runtime] title memory sections are opened directly as GPU heaps\n");
                    std::fflush(stderr);
                }
            } else {
                made.heap->Release();
                made.heap = nullptr;
            }
        }
        if (!made.buffer) {
            if (static std::atomic<int> shown{0}; shown++ < 8) {
                std::fprintf(
                    stderr,
                    "[Runtime] opening a GPU heap over title memory (%llu bytes) failed: 0x%08lx\n",
                    static_cast<unsigned long long>(span.section_size),
                    static_cast<unsigned long>(hr));
                std::fflush(stderr);
            }
        }
        found = title_heaps.emplace(key, made).first;
    }
    if (!found->second.buffer)
        return false;
    resource = found->second.buffer;
    offset = span.offset;
    contiguous = span.contiguous;
    gpu = found->second.gpu + span.offset;
    return true;
}
std::uint64_t gpu_address(std::uint64_t address) {
    if (!address)
        return 0;
    {
        const std::lock_guard lock(buffer_mutex);
        if (const auto found = mapped_at.upper_bound(address);
            found != mapped_at.begin() && address < std::prev(found)->second.end)
            return std::prev(found)->second.gpu + (address - std::prev(found)->first);
        if (const auto found = buffers_at.upper_bound(address);
            found != buffers_at.begin() && address < std::prev(found)->second.end)
            return address;
    }
    MEMORY_BASIC_INFORMATION info{};
    const bool title_memory = VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
                              info.State == MEM_COMMIT;
    return title_memory ? 0 : address;
}
void track_buffer(ID3D12Resource *resource, bool mapped) {
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        // made where a released buffer was: that one's mapped address is not this one's
        const std::lock_guard lock(buffer_mutex);
        mapped_start.erase(resource);
        return;
    }
    static std::once_flag atexit_registered;
    std::call_once(atexit_registered, [] {
        std::atexit([] { buffers_gone.store(true, std::memory_order_release); });
    });
    auto start = resource->GetGPUVirtualAddress();
    void *memory = nullptr;
    const D3D12_RANGE nothing_read{0, 0};
    const bool kept = mapped && SUCCEEDED(resource->Map(0, &nothing_read, &memory)) && memory;
    ID3DDestructionNotifier *notifier = nullptr;
    if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&notifier))) && notifier) {
        UINT id = 0;
        notifier->RegisterDestructionCallback([](void *gone) { forget_buffer(gone); }, resource,
                                              &id);
        notifier->Release();
    }
    const std::lock_guard lock(buffer_mutex);
    if (kept) {
        const auto address = reinterpret_cast<std::uint64_t>(memory);
        // what was mapped here before is gone
        for (auto old = mapped_at.lower_bound(address);
             old != mapped_at.end() && old->first < address + desc.Width;)
            old = mapped_at.erase(old);
        mapped_at[address] = {address + desc.Width, start, resource};
        mapped_start[resource] = address;
        start = address;
    } else {
        mapped_start.erase(resource);
    }
    for (auto old = buffers_at.lower_bound(start);
         old != buffers_at.end() && old->first < start + desc.Width;)
        old = buffers_at.erase(old);
    buffers_at[start] = {start + desc.Width, resource};
}
bool buffer_at(std::uint64_t address, ID3D12Resource *&resource, std::uint64_t &offset,
               std::uint64_t &size) {
    const std::lock_guard lock(buffer_mutex);
    auto found = buffers_at.upper_bound(address);
    if (found == buffers_at.begin())
        return false;
    --found;
    if (address >= found->second.end)
        return false;
    resource = found->second.resource;
    offset = address - found->first;
    size = found->second.end - address;
    return true;
}
void check_address(const char *what, std::uint64_t address, std::uint64_t bytes) {
    if (!address)
        return;
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, size = 0;
    {
        const std::lock_guard lock(buffer_mutex);
        auto found = mapped_at.upper_bound(address);
        if (found != mapped_at.begin() && address < std::prev(found)->second.end)
            return;
    }
    if (buffer_at(address, resource, offset, size) && size >= bytes)
        return;
    if (static std::atomic<int> shown{0}; shown++ < 8) {
        MEMORY_BASIC_INFORMATION info{};
        const bool cpu = VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
                         info.State == MEM_COMMIT;
        std::fprintf(stderr, "[Runtime] %s at %llx (%llu bytes) is in no buffer known here%s\n",
                     what, static_cast<unsigned long long>(address),
                     static_cast<unsigned long long>(bytes),
                     cpu ? ": it is memory of the title's" : "");
        std::fflush(stderr);
    }
}
std::mutex signature_mutex;
std::map<const void *, std::vector<std::vector<TableRange>>> tables_of; // per parameter
std::map<const void *, std::string> signature_text; // XV_D3D_LOST: its parameters, in words
std::map<const void *, std::vector<RootParameter>> root_parameters;
std::map<const void *, std::uint64_t> signature_keys;              // by what it was made of
std::map<const void *, std::vector<std::uint8_t>> signature_blobs; // what it was made of
std::uint64_t bytes_key(const void *bytes, std::size_t size, std::uint64_t key) {
    for (const auto *at = static_cast<const std::uint8_t *>(bytes), *end = at + size; at < end;
         ++at)
        key = (key ^ *at) * 0x100000001b3ull;
    return key;
}
std::uint64_t signature_key(const void *signature) {
    const std::lock_guard lock(signature_mutex);
    const auto found = signature_keys.find(signature);
    return found == signature_keys.end() ? 0 : found->second;
}
void read_root_signature(const void *signature, const void *blob, SIZE_T size) {
    {
        const std::lock_guard lock(signature_mutex);
        signature_keys[signature] = bytes_key(blob, size);
        signature_blobs[signature].assign(static_cast<const std::uint8_t *>(blob),
                                          static_cast<const std::uint8_t *>(blob) + size);
    }
    using Create = HRESULT(WINAPI *)(const void *, SIZE_T, REFIID, void **);
    static const auto create = host_d3d12<Create>("D3D12CreateVersionedRootSignatureDeserializer");
    ID3D12VersionedRootSignatureDeserializer *reader = nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc = nullptr;
    if (!create || FAILED(create(blob, size, IID_PPV_ARGS(&reader))) ||
        FAILED(reader->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc))) {
        if (reader)
            reader->Release();
        return;
    }
    std::vector<std::vector<TableRange>> tables(desc->Desc_1_1.NumParameters);
    for (UINT i = 0; i < desc->Desc_1_1.NumParameters; ++i) {
        const auto &parameter = desc->Desc_1_1.pParameters[i];
        if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            continue;
        UINT next = 0;
        for (UINT r = 0; r < parameter.DescriptorTable.NumDescriptorRanges; ++r) {
            const auto &range = parameter.DescriptorTable.pDescriptorRanges[r];
            const UINT offset =
                range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                    ? next
                    : range.OffsetInDescriptorsFromTableStart;
            // an unbounded range: as many as a table here reads at most
            const UINT count = range.NumDescriptors == UINT_MAX ? 64 : range.NumDescriptors;
            tables[i].push_back({range.RangeType, offset, count});
            next = offset + count;
        }
    }
    std::string text = "flags " + std::to_string(desc->Desc_1_1.Flags) + ", " +
                       std::to_string(desc->Desc_1_1.NumStaticSamplers) + " static samplers";
    for (UINT i = 0; i < desc->Desc_1_1.NumParameters; ++i) {
        const auto &parameter = desc->Desc_1_1.pParameters[i];
        static const char *const kinds[] = {"table", "constants", "CBV", "SRV", "UAV"};
        text += std::string("; ") +
                (parameter.ParameterType < 5 ? kinds[parameter.ParameterType] : "?");
        if (parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            for (UINT r = 0; r < parameter.DescriptorTable.NumDescriptorRanges; ++r) {
                const auto &range = parameter.DescriptorTable.pDescriptorRanges[r];
                text += " [type " + std::to_string(range.RangeType) + " x" +
                        std::to_string(static_cast<int>(range.NumDescriptors)) + " r" +
                        std::to_string(range.BaseShaderRegister) + " space " +
                        std::to_string(range.RegisterSpace) + " flags " +
                        std::to_string(range.Flags) + "]";
            }
        else if (parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
            text += " r" + std::to_string(parameter.Constants.ShaderRegister) + " x" +
                    std::to_string(parameter.Constants.Num32BitValues);
        else
            text += " r" + std::to_string(parameter.Descriptor.ShaderRegister) + " space " +
                    std::to_string(parameter.Descriptor.RegisterSpace) + " flags " +
                    std::to_string(parameter.Descriptor.Flags);
        text += " visibility " + std::to_string(parameter.ShaderVisibility);
    }
    std::vector<RootParameter> parameters(desc->Desc_1_1.NumParameters);
    for (UINT i = 0; i < desc->Desc_1_1.NumParameters; ++i) {
        const auto &parameter = desc->Desc_1_1.pParameters[i];
        parameters[i] = {parameter.ParameterType,
                         parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS
                             ? parameter.Constants.Num32BitValues
                             : 0};
    }
    reader->Release();
    const std::lock_guard lock(signature_mutex);
    signature_text[signature] = std::move(text);
    tables_of[signature] = std::move(tables);
    root_parameters[signature] = std::move(parameters);
}
bool table_parameter(const void *signature, UINT parameter) {
    const std::lock_guard lock(signature_mutex);
    const auto found = root_parameters.find(signature);
    return found == root_parameters.end() ||
           (parameter < found->second.size() &&
            found->second[parameter].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
}
UINT constants_room(const void *signature, UINT parameter, UINT offset, UINT count) {
    const std::lock_guard lock(signature_mutex);
    const auto found = root_parameters.find(signature);
    if (found == root_parameters.end())
        return count;
    if (parameter >= found->second.size() ||
        found->second[parameter].type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ||
        offset >= found->second[parameter].constants)
        return 0;
    return std::min(count, found->second[parameter].constants - offset);
}
bool copy_raw_view(ID3D12Resource *&resource, D3D12_SHADER_RESOURCE_VIEW_DESC &view,
                   std::uint64_t &address) {
    const auto start = view.Buffer.FirstElement * 4;
    const auto bytes = std::uint64_t{view.Buffer.NumElements} * 4;
    if (bytes > (16ull << 20))
        return false;
    // the buffer's memory as the CPU has it: where it is kept mapped, or mapped now
    std::uint64_t kept = 0;
    const bool mapped = mapped_address(resource, kept);
    void *memory = reinterpret_cast<void *>(kept);
    const D3D12_RANGE read{static_cast<SIZE_T>(start), static_cast<SIZE_T>(start + bytes)};
    if (!mapped && (FAILED(resource->Map(0, &read, &memory)) || !memory))
        return false;
    ID3D12Resource *ring = nullptr;
    std::uint64_t offset = 0;
    const auto copy = ring_copy(static_cast<const std::uint8_t *>(memory) + start, bytes, bytes, 16,
                                &ring, &offset);
    if (!mapped) {
        const D3D12_RANGE nothing_written{0, 0};
        resource->Unmap(0, &nothing_written);
    }
    if (!copy)
        return false;
    address = (mapped ? kept : resource->GetGPUVirtualAddress()) + start;
    resource = ring;
    view.Buffer.FirstElement = offset / 4;
    return true;
}
void keep_raw_copy(D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_SHADER_RESOURCE_VIEW_DESC view,
                   std::uint64_t address) {
    MemoryView kept;
    kept.handle = handle;
    view.Buffer.FirstElement = 0;
    std::memcpy(kept.resource, &view, sizeof view);
    std::memcpy(kept.resource + sizeof view, &address, sizeof address);
    keep_memory_view(kept);
}
std::atomic<std::uint64_t> decoded[4];
std::mutex unmarked_mutex;
std::unordered_map<std::uintptr_t, Unmarked> unmarked;
bool is_unmarked(std::uintptr_t at, const std::uint32_t *words) {
    const std::lock_guard lock(unmarked_mutex);
    const auto found = unmarked.find(at);
    return found != unmarked.end() &&
           found->second.words == std::array<std::uint32_t, 8>{words[0], words[1], words[2],
                                                               words[3], words[4], words[5],
                                                               words[6], words[7]};
}

namespace {
DXGI_FORMAT gfx10_img_format_to_dxgi(std::uint32_t fmt) {
    switch (fmt) {
    case 1:
        return DXGI_FORMAT_R8_UNORM;
    case 2:
        return DXGI_FORMAT_R8_SNORM;
    case 5:
        return DXGI_FORMAT_R8_UINT;
    case 6:
        return DXGI_FORMAT_R8_SINT;
    case 9:
        return DXGI_FORMAT_R16_UNORM;
    case 10:
        return DXGI_FORMAT_R16_SNORM;
    case 13:
        return DXGI_FORMAT_R16_UINT;
    case 14:
        return DXGI_FORMAT_R16_SINT;
    case 15:
        return DXGI_FORMAT_R16_FLOAT;
    case 16:
        return DXGI_FORMAT_R8G8_UNORM;
    case 17:
        return DXGI_FORMAT_R8G8_SNORM;
    case 20:
        return DXGI_FORMAT_R8G8_UINT;
    case 21:
        return DXGI_FORMAT_R8G8_SINT;
    case 22:
        return DXGI_FORMAT_R32_UINT;
    case 23:
        return DXGI_FORMAT_R32_SINT;
    case 24:
        return DXGI_FORMAT_R32_FLOAT;
    case 25:
        return DXGI_FORMAT_R16G16_UNORM;
    case 26:
        return DXGI_FORMAT_R16G16_SNORM;
    case 29:
        return DXGI_FORMAT_R16G16_UINT;
    case 30:
        return DXGI_FORMAT_R16G16_SINT;
    case 31:
        return DXGI_FORMAT_R16G16_FLOAT;
    case 33:
    case 35:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case 38:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 42:
        return DXGI_FORMAT_R10G10B10A2_UINT;
    case 44:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 45:
        return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 48:
        return DXGI_FORMAT_R8G8B8A8_UINT;
    case 49:
        return DXGI_FORMAT_R8G8B8A8_SINT;
    case 50:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 51:
        return DXGI_FORMAT_R32G32_UINT;
    case 52:
        return DXGI_FORMAT_R32G32_SINT;
    case 53:
        return DXGI_FORMAT_R32G32_FLOAT;
    case 54:
        return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 55:
        return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 58:
        return DXGI_FORMAT_R16G16B16A16_UINT;
    case 59:
        return DXGI_FORMAT_R16G16B16A16_SINT;
    case 60:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 61:
        return DXGI_FORMAT_R32G32B32_UINT;
    case 62:
        return DXGI_FORMAT_R32G32B32_SINT;
    case 63:
        return DXGI_FORMAT_R32G32B32_FLOAT;
    case 64:
        return DXGI_FORMAT_R32G32B32A32_UINT;
    case 65:
        return DXGI_FORMAT_R32G32B32A32_SINT;
    case 66:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 73:
        return DXGI_FORMAT_B5G6R5_UNORM;
    case 75:
        return DXGI_FORMAT_B5G5R5A1_UNORM;
    case 77:
        return DXGI_FORMAT_B4G4R4A4_UNORM;
    case 82:
    case 87:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 89:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case 94:
        return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case 99:
        return DXGI_FORMAT_BC1_UNORM;
    case 100:
        return DXGI_FORMAT_BC1_UNORM_SRGB;
    case 101:
        return DXGI_FORMAT_BC2_UNORM;
    case 102:
        return DXGI_FORMAT_BC2_UNORM_SRGB;
    case 103:
        return DXGI_FORMAT_BC3_UNORM;
    case 104:
        return DXGI_FORMAT_BC3_UNORM_SRGB;
    case 105:
        return DXGI_FORMAT_BC4_UNORM;
    case 106:
        return DXGI_FORMAT_BC4_SNORM;
    case 107:
        return DXGI_FORMAT_BC5_UNORM;
    case 108:
        return DXGI_FORMAT_BC5_SNORM;
    case 109:
        return DXGI_FORMAT_BC6H_UF16;
    case 110:
        return DXGI_FORMAT_BC6H_SF16;
    case 111:
        return DXGI_FORMAT_BC7_UNORM;
    case 112:
        return DXGI_FORMAT_BC7_UNORM_SRGB;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT gcn_img_format_to_dxgi(std::uint32_t dfmt, std::uint32_t nfmt) {
    switch (dfmt) {
    case 1:
        return nfmt == 1   ? DXGI_FORMAT_R8_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R8_UINT
               : nfmt == 5 ? DXGI_FORMAT_R8_SINT
                           : DXGI_FORMAT_R8_UNORM;
    case 2:
        return nfmt == 1   ? DXGI_FORMAT_R16_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R16_UINT
               : nfmt == 5 ? DXGI_FORMAT_R16_SINT
               : nfmt == 7 ? DXGI_FORMAT_R16_FLOAT
                           : DXGI_FORMAT_R16_UNORM;
    case 3:
        return nfmt == 1   ? DXGI_FORMAT_R8G8_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R8G8_UINT
               : nfmt == 5 ? DXGI_FORMAT_R8G8_SINT
                           : DXGI_FORMAT_R8G8_UNORM;
    case 4:
        return nfmt == 4   ? DXGI_FORMAT_R32_UINT
               : nfmt == 5 ? DXGI_FORMAT_R32_SINT
                           : DXGI_FORMAT_R32_FLOAT;
    case 5:
        return nfmt == 1   ? DXGI_FORMAT_R16G16_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R16G16_UINT
               : nfmt == 5 ? DXGI_FORMAT_R16G16_SINT
               : nfmt == 7 ? DXGI_FORMAT_R16G16_FLOAT
                           : DXGI_FORMAT_R16G16_UNORM;
    case 6:
    case 7:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case 9:
        return nfmt == 4 ? DXGI_FORMAT_R10G10B10A2_UINT : DXGI_FORMAT_R10G10B10A2_UNORM;
    case 10:
        return nfmt == 1   ? DXGI_FORMAT_R8G8B8A8_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R8G8B8A8_UINT
               : nfmt == 5 ? DXGI_FORMAT_R8G8B8A8_SINT
               : nfmt == 9 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                           : DXGI_FORMAT_R8G8B8A8_UNORM;
    case 11:
        return nfmt == 4   ? DXGI_FORMAT_R32G32_UINT
               : nfmt == 5 ? DXGI_FORMAT_R32G32_SINT
                           : DXGI_FORMAT_R32G32_FLOAT;
    case 12:
        return nfmt == 1   ? DXGI_FORMAT_R16G16B16A16_SNORM
               : nfmt == 4 ? DXGI_FORMAT_R16G16B16A16_UINT
               : nfmt == 5 ? DXGI_FORMAT_R16G16B16A16_SINT
               : nfmt == 7 ? DXGI_FORMAT_R16G16B16A16_FLOAT
                           : DXGI_FORMAT_R16G16B16A16_UNORM;
    case 13:
        return nfmt == 4   ? DXGI_FORMAT_R32G32B32_UINT
               : nfmt == 5 ? DXGI_FORMAT_R32G32B32_SINT
                           : DXGI_FORMAT_R32G32B32_FLOAT;
    case 14:
        return nfmt == 4   ? DXGI_FORMAT_R32G32B32A32_UINT
               : nfmt == 5 ? DXGI_FORMAT_R32G32B32A32_SINT
                           : DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 16:
        return DXGI_FORMAT_B5G6R5_UNORM;
    case 17:
    case 18:
        return DXGI_FORMAT_B5G5R5A1_UNORM;
    case 19:
        return DXGI_FORMAT_B4G4R4A4_UNORM;
    case 20:
    case 21:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 22:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case 32:
        return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case 35:
        return nfmt == 9 ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
    case 36:
        return nfmt == 9 ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM;
    case 37:
        return nfmt == 9 ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
    case 38:
        return nfmt == 1 ? DXGI_FORMAT_BC4_SNORM : DXGI_FORMAT_BC4_UNORM;
    case 39:
        return nfmt == 1 ? DXGI_FORMAT_BC5_SNORM : DXGI_FORMAT_BC5_UNORM;
    case 40:
        return nfmt == 1 || nfmt == 5 ? DXGI_FORMAT_BC6H_SF16 : DXGI_FORMAT_BC6H_UF16;
    case 41:
        return nfmt == 9 ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool is_bgra_dxgi_format(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B5G6R5_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM ||
           fmt == DXGI_FORMAT_B4G4R4A4_UNORM;
}

DXGI_FORMAT srv_compatible_format(DXGI_FORMAT res_fmt, DXGI_FORMAT t_fmt) {
    switch (res_fmt) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return t_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || t_fmt == DXGI_FORMAT_R8G8B8A8_UINT ||
                       t_fmt == DXGI_FORMAT_R8G8B8A8_SINT || t_fmt == DXGI_FORMAT_R8G8B8A8_SNORM
                   ? t_fmt
                   : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return t_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                                        : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_BC1_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC1_UNORM_SRGB ? t_fmt : DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC2_UNORM_SRGB ? t_fmt : DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC3_UNORM_SRGB ? t_fmt : DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC4_SNORM ? t_fmt : DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC5_SNORM ? t_fmt : DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC6H_SF16 ? t_fmt : DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:
        return t_fmt == DXGI_FORMAT_BC7_UNORM_SRGB ? t_fmt : DXGI_FORMAT_BC7_UNORM;
    default:
        return res_fmt;
    }
}

UINT decode_t_sharp_component_mapping(std::uint32_t w3, bool bgra_resource) {
    auto map_one = [&](unsigned shift, D3D12_SHADER_COMPONENT_MAPPING fallback) {
        const unsigned sel = (w3 >> shift) & 7u;
        D3D12_SHADER_COMPONENT_MAPPING comp = fallback;
        if (sel == 0u)
            comp = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        else if (sel == 1u)
            comp = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
        else if (sel >= 4u && sel <= 7u)
            comp = static_cast<D3D12_SHADER_COMPONENT_MAPPING>(sel - 4u);
        if (bgra_resource) {
            if (comp == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0)
                comp = D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
            else if (comp == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2)
                comp = D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
        }
        return comp;
    };
    if ((w3 & 0xfffu) == 0u)
        return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        map_one(0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0),
        map_one(3, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1),
        map_one(6, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2),
        map_one(9, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3));
}

bool decode_raw_t_sharp(const ShadowHeap &heap, std::uintptr_t at, const std::uint32_t (&twords)[8],
                        D3D12_DESCRIPTOR_RANGE_TYPE range_type, D3D12_CPU_DESCRIPTOR_HANDLE host) {
    const unsigned img_type = twords[3] >> 28;
    if (img_type < 8u || img_type > 15u)
        return false;
    const bool scarlett = (console == Target::scarlett);
    const std::uint64_t addr_mask = scarlett ? 0xffffull : 0xffull;
    const std::uint64_t base_address =
        (((std::uint64_t{twords[1] & addr_mask} << 32) | std::uint64_t{twords[0]}) << 8) &
        ((1ull << 48) - 1);
    if (!base_address)
        return false;

    if (scarlett && (((twords[2] >> 12) & 3u) != 0u || (twords[2] >> 31) != 0u))
        return false;
    const UINT width = scarlett ? ((((twords[2] & 0xfffu) << 2) | (twords[1] >> 30)) + 1u)
                                : ((twords[2] & 0x3fffu) + 1u);
    const UINT height =
        (img_type == 8u || img_type == 12u) ? 1u : (((twords[2] >> 14) & 0x3fffu) + 1u);
    const UINT base_level = (twords[3] >> 12) & 0xfu;
    const UINT last_level = (twords[3] >> 16) & 0xfu;
    const UINT sw_mode = (twords[3] >> 20) & 0x1fu;
    const UINT samples = img_type >= 14u ? (1u << std::min<UINT>(last_level, 3u)) : 1u;
    const UINT mip_count =
        img_type >= 14u ? 1u : (last_level >= base_level ? last_level - base_level + 1u : 1u);
    const UINT max_mip_field = scarlett ? ((twords[5] >> 8) & 0xfu) : last_level;
    const UINT total_mips =
        img_type >= 14u ? 1u : std::max<UINT>({last_level + 1u, max_mip_field + 1u, 1u});

    UINT first_slice = 0, view_slices = 1, res_depth = 1;
    if (scarlett) {
        const UINT depth_field = twords[4] & 0x1fffu;
        first_slice = (twords[4] >> 16) & 0x1fffu;
        if (img_type == 10u) {
            first_slice = 0;
            view_slices = res_depth = depth_field + 1u;
        } else if (img_type == 11u) {
            if (depth_field + 1u >= first_slice + 6u)
                view_slices = (depth_field + 1u) - first_slice;
            else
                view_slices = std::max<UINT>((depth_field + 1u) * 6u, 6u);
            res_depth = first_slice + view_slices;
        } else if (img_type == 12u || img_type == 13u || img_type == 15u) {
            const UINT last_slice = std::max<UINT>(depth_field, first_slice);
            view_slices = last_slice - first_slice + 1u;
            res_depth = last_slice + 1u;
        } else {
            first_slice = 0;
        }
    } else {
        const UINT depth_field = (twords[4] & 0x1fffu) + 1u;
        first_slice = twords[5] & 0x1fffu;
        const UINT last_slice = (twords[5] >> 13) & 0x1fffu;
        if (img_type == 10u) {
            first_slice = 0;
            view_slices = res_depth = depth_field;
        } else if (img_type == 11u || img_type == 12u || img_type == 13u || img_type == 15u) {
            view_slices = last_slice >= first_slice ? (last_slice - first_slice + 1u) : depth_field;
            if (img_type == 11u && view_slices < 6u)
                view_slices = 6u;
            res_depth = std::max<UINT>(first_slice + view_slices, depth_field);
        } else {
            first_slice = 0;
        }
    }

    const UINT max_possible_mips =
        std::bit_width(std::max<UINT>({width, height, img_type == 10u ? res_depth : 1u}));
    if (img_type < 14u && (base_level > last_level || total_mips > max_possible_mips))
        return false;

    const DXGI_FORMAT decoded_fmt =
        scarlett ? gfx10_img_format_to_dxgi((twords[1] >> 20) & 0x1ffu)
                 : gcn_img_format_to_dxgi((twords[1] >> 20) & 0x3fu, (twords[1] >> 26) & 0xfu);

    ID3D12Resource *tex = nullptr;
    {
        const std::lock_guard lock(placed_texture_mutex);
        ID3D12Resource *fallback_match = nullptr;
        for (auto [it, stop] = placed_textures_by_va.equal_range(base_address); it != stop; ++it) {
            const auto pt = placed_textures.find(it->second);
            if (pt == placed_textures.end())
                continue;
            auto *cand = static_cast<ID3D12Resource *>(const_cast<void *>(it->second));
            if (pt->second.desc.Width == width && pt->second.desc.Height == height) {
                tex = cand;
                break;
            }
            if (!fallback_match)
                fallback_match = cand;
        }
        if (!tex)
            tex = fallback_match;
    }

    if (!tex && img_type < 14u && decoded_fmt != DXGI_FORMAT_UNKNOWN) {
        D3D12_RESOURCE_DESC synth{};
        synth.Dimension = (img_type == 8u || img_type == 12u) ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                          : (img_type == 10u)                 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                              : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        synth.Width = width;
        synth.Height = height;
        synth.DepthOrArraySize = static_cast<UINT16>(std::min<UINT>(res_depth, 0xffffu));
        synth.MipLevels = static_cast<UINT16>(total_mips);
        synth.Format = decoded_fmt;
        synth.SampleDesc = {samples, 0};
        synth.Layout = scarlett ? static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | sw_mode)
                                : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
            synth.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        tex = texture_at(heap.device, base_address, &synth);
    }

    if (!tex)
        return false;

    const auto host_res_desc = tex->GetDesc();
    const auto dropped = dropped_of(tex);
    const UINT host_mips = std::max<UINT>(host_res_desc.MipLevels, 1u);
    const UINT host_slices = host_res_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                 ? 1u
                                 : std::max<UINT>(host_res_desc.DepthOrArraySize, 1u);
    const DXGI_FORMAT view_fmt = srv_compatible_format(
        host_res_desc.Format,
        decoded_fmt != DXGI_FORMAT_UNKNOWN ? decoded_fmt : host_res_desc.Format);
    const float min_lod = static_cast<float>(twords[1] >> 8 & 0xfffu) / 256.0f;
    UINT adj_base_mip = base_level >= dropped.levels ? base_level - dropped.levels : 0u;
    if (adj_base_mip >= host_mips)
        adj_base_mip = host_mips - 1u;
    const UINT adj_mip_count = std::min<UINT>(mip_count, host_mips - adj_base_mip);
    const UINT adj_first_slice = std::min<UINT>(first_slice, host_slices - 1u);
    const UINT adj_slice_count = std::min<UINT>(view_slices, host_slices - adj_first_slice);

    if (range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
        if (!(host_res_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
            return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = view_fmt;
        if (host_res_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uav.Texture3D = {adj_base_mip, 0u, ~0u};
        } else if (host_res_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            if (img_type == 12u || host_slices > 1u) {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
                uav.Texture1DArray = {adj_base_mip, adj_first_slice, adj_slice_count};
            } else {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
                uav.Texture1D = {adj_base_mip};
            }
        } else if (img_type == 13u || img_type == 11u || adj_first_slice > 0u ||
                   adj_slice_count > 1u) {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            uav.Texture2DArray = {adj_base_mip, adj_first_slice, adj_slice_count, 0u};
        } else {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uav.Texture2D = {adj_base_mip, 0u};
        }
        original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *,
                                           D3D12_CPU_DESCRIPTOR_HANDLE)>(heap.device, 19)(
            heap.device, tex, nullptr, &uav, host);
        wrote(heap, at);
        set_mark(heap, at);
        return true;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = view_fmt;
    srv.Shader4ComponentMapping =
        decode_t_sharp_component_mapping(twords[3], is_bgra_dxgi_format(host_res_desc.Format));
    if (host_res_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        srv.Texture3D = {adj_base_mip, adj_mip_count, min_lod};
    } else if (host_res_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        if (img_type == 12u) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            srv.Texture1DArray = {adj_base_mip, adj_mip_count, adj_first_slice, adj_slice_count,
                                  min_lod};
        } else {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            srv.Texture1D = {adj_base_mip, adj_mip_count, min_lod};
        }
    } else if (host_res_desc.SampleDesc.Count > 1u) {
        if (img_type == 15u || adj_slice_count > 1u) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            srv.Texture2DMSArray = {adj_first_slice, adj_slice_count};
        } else {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        }
    } else if (img_type == 11u && adj_first_slice + 6u <= host_slices) {
        const UINT num_cubes = (host_slices - adj_first_slice) / 6u;
        const UINT req_cubes = std::max<UINT>(adj_slice_count / 6u, 1u);
        if (adj_first_slice > 0u || req_cubes > 1u) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            srv.TextureCubeArray = {adj_base_mip, adj_mip_count, adj_first_slice,
                                    std::min(req_cubes, num_cubes), min_lod};
        } else {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            srv.TextureCube = {adj_base_mip, adj_mip_count, min_lod};
        }
    } else if (img_type == 13u || img_type == 11u || adj_first_slice > 0u || adj_slice_count > 1u) {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Texture2DArray = {adj_base_mip, adj_mip_count, adj_first_slice, adj_slice_count,
                              0u,           min_lod};
    } else {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D = {adj_base_mip, adj_mip_count, 0u, min_lod};
    }

    original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, D3D12_CPU_DESCRIPTOR_HANDLE)>(
        heap.device, 18)(heap.device, tex, &srv, host);
    wrote(heap, at);
    set_mark(heap, at);
    return true;
}
} // namespace

void decode_as(const ShadowHeap &heap, std::uintptr_t at, D3D12_DESCRIPTOR_RANGE_TYPE type) {
    std::uint32_t words[8]{};
    const std::size_t copy_len =
        std::min<std::size_t>(sizeof words, heap.end > at ? heap.end - at : 16);
    if (!safe_shadow_read(at, words, copy_len))
        return;
    std::uint64_t first;
    std::memcpy(&first, words, sizeof first);
    if (first == host_mark) {
        resolve(heap, at);
        return;
    }
    // what was decoded to nothing here before and is still the same is that still
    const Unmarked seen{
        {words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]}, type};
    {
        const std::lock_guard lock(unmarked_mutex);
        if (const auto found = unmarked.find(at); found != unmarked.end() && found->second == seen)
            return;
    }
    const auto left_unmarked = [&] {
        const std::lock_guard lock(unmarked_mutex);
        if (unmarked.size() > 1'000'000)
            unmarked.clear();
        unmarked[at] = seen;
    };
    ++decoded[type & 3];
    if (static std::atomic<std::uint32_t> shown{0};
        std::getenv("XV_D3D_TRACE") && first != 0 && !(shown.fetch_or(1u << type) & (1u << type))) {
        std::uint32_t more[4]{};
        if (heap.stride >= 32)
            std::memcpy(more, reinterpret_cast<const void *>(at + 16), sizeof more);
        std::fprintf(stderr,
                     "[Runtime] title %s descriptor: %08x %08x %08x %08x | %08x %08x %08x %08x"
                     "\n",
                     type == 0   ? "SRV"
                     : type == 1 ? "UAV"
                     : type == 2 ? "CBV"
                                 : "sampler",
                     words[0], words[1], words[2], words[3], more[0], more[1], more[2], more[3]);
        std::fflush(stderr);
    }
    // A sampler the title wrote (S#): the hardware's four words of sampler state. Clamp
    // modes in bits 0 to 8 of the first, the comparison in 12 to 14, the anisotropy in 9 to
    // 11; the LOD range in the second (4.8 fixed point each); the bias in the low 14 bits of
    // the third (signed 5.8), then the filters; the border colour's kind in the top of the
    // last. A sampler slot the host is left without hangs the GPU when it is sampled with.
    if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
        static constexpr D3D12_TEXTURE_ADDRESS_MODE modes[] = {
            D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
            D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
        const auto magnify = (words[2] >> 20) & 3, minify = (words[2] >> 22) & 3,
                   mip = (words[2] >> 26) & 3, compare = (words[0] >> 12) & 7,
                   ratio = (words[0] >> 9) & 7, border = words[3] >> 30;
        const bool anisotropic = magnify >= 2 || minify >= 2;
        const bool compares = compare != 0 && compare != 7;
        D3D12_SAMPLER_DESC desc{};
        desc.Filter = static_cast<D3D12_FILTER>(
            (anisotropic ? 0x55u : (minify & 1) << 4 | (magnify & 1) << 2 | (mip == 2 ? 1u : 0u)) |
            (compares ? 0x80u : 0u));
        desc.AddressU = modes[words[0] & 7];
        desc.AddressV = modes[(words[0] >> 3) & 7];
        desc.AddressW = modes[(words[0] >> 6) & 7];
        desc.MipLODBias =
            static_cast<float>(static_cast<std::int32_t>(words[2] << 18) >> 18) / 256.0f;
        desc.MaxAnisotropy = anisotropic ? 1u << ratio : 1;
        desc.ComparisonFunc = compares ? static_cast<D3D12_COMPARISON_FUNC>(compare + 1)
                                       : D3D12_COMPARISON_FUNC_NEVER;
        const float colour = border == 2 ? 1.0f : 0.0f;
        desc.BorderColor[0] = desc.BorderColor[1] = desc.BorderColor[2] = colour;
        desc.BorderColor[3] = border == 0 ? 0.0f : 1.0f;
        desc.MinLOD = static_cast<float>(words[1] & 0xfff) / 256.0f;
        desc.MaxLOD = mip ? static_cast<float>((words[1] >> 12) & 0xfff) / 256.0f : desc.MinLOD;
        auto *const device = heap.device;
        original<void(STDMETHODCALLTYPE *)(void *, const void *, D3D12_CPU_DESCRIPTOR_HANDLE)>(
            device, 22)(device, &desc, host_slot(heap, at));
        set_mark(heap, at);
        return;
    }
    const auto host = host_slot(heap, at);
    auto *const device = heap.device;
    // the title wrote another descriptor here: a copy kept for what was here is not made again
    {
        const std::lock_guard lock(memory_view_mutex);
        memory_views.erase(host.ptr);
    }
    // a view of nothing, of a buffer or a texture
    const auto view_nothing = [&](bool buffer) {
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
            const D3D12_CONSTANT_BUFFER_VIEW_DESC view{};
            original<void(STDMETHODCALLTYPE *)(void *, const void *, D3D12_CPU_DESCRIPTOR_HANDLE)>(
                device, 17)(device, &view, host);
        } else if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = buffer ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
            view.ViewDimension =
                buffer ? D3D12_SRV_DIMENSION_BUFFER : D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (!buffer)
                view.Texture2D.MipLevels = 1;
            original<void(STDMETHODCALLTYPE *)(void *, void *, const void *,
                                               D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 18)(
                device, nullptr, &view, host);
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R32_UINT;
            view.ViewDimension =
                buffer ? D3D12_UAV_DIMENSION_BUFFER : D3D12_UAV_DIMENSION_TEXTURE2D;
            original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *,
                                               D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 19)(
                device, nullptr, nullptr, &view, host);
        }
        wrote(heap, at);
    };
    // a descriptor the title cleared is a null one, whose reads give 0: the host's slot may
    // hold anything until it is made so. What decodes to nothing is left unmarked, as it may
    // be no descriptor at all: a range of the title's signature runs past the descriptors it
    // wrote, into what it keeps after them (a draw's constants right after its
    // table), which the mark would overwrite. It is decoded again when it is read again.
    if ((first == 0 && words[2] == 0 && words[3] == 0) || null_buffer(words)) {
        view_nothing(false);
        left_unmarked();
        return;
    }
    if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && (words[3] >> 28) == 5u) {
        const std::uint64_t guest_bvh_va =
            ((first & 0x0000'ffff'ffff'ffffull) << 8) & 0xffff'ffff'ff00ull;
        if (const auto tlas_va = resolve_acceleration_structure_gpu_va(device, guest_bvh_va)) {
            D3D12_SHADER_RESOURCE_VIEW_DESC rt_srv{};
            rt_srv.Format = DXGI_FORMAT_UNKNOWN;
            rt_srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
            rt_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            rt_srv.RaytracingAccelerationStructure.Location = tlas_va;
            original<void(STDMETHODCALLTYPE *)(void *, void *, const void *,
                                               D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 18)(
                device, nullptr, &rt_srv, host);
            wrote(heap, at);
            set_mark(heap, at);
            return;
        }
        view_nothing(false);
        left_unmarked();
        return;
    }
    if ((type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) &&
        (words[3] >> 28) >= 8u) {
        if (!decode_raw_t_sharp(heap, at, words, type, host)) {
            view_nothing(false);
            left_unmarked();
        }
        return;
    }
    const std::uint64_t address = descriptor_address(first);
    const UINT stride = (words[1] >> 16) & 0x3fff;
    const std::uint64_t bytes = std::uint64_t{words[2]} * (stride ? stride : 1);
    // a buffer descriptor (type 0 in the last dword's top bits) of memory no buffer here
    // holds views nothing (see gpu_address)
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, room = 0;
    if (!buffer_at(address, resource, offset, room)) {
        if (type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV && words[3] >> 28 != 0)
            return;
        view_nothing(true);
        left_unmarked();
        return;
    }
    if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
        // the address is the one the title has for the buffer, which on Series is where
        // its memory is: the host is given its own for it, and no more than the buffer has
        const auto wanted =
            std::max<std::uint64_t>((constants_bytes(words, bytes) + 255) & ~255ull, 256);
        D3D12_CONSTANT_BUFFER_VIEW_DESC view{
            gpu_address(address),
            static_cast<UINT>(std::min<std::uint64_t>({wanted, 65536, room & ~255ull}))};
        if (console == Target::scarlett && (view.BufferLocation & 255) && view.SizeInBytes) {
            if (const auto avail =
                    readable_bytes(reinterpret_cast<const void *>(address), view.SizeInBytes))
                if (const auto copy = ring_copy(reinterpret_cast<const void *>(address), avail))
                    view.BufferLocation = copy;
        }
        if (!view.SizeInBytes || !constants_placeable(view.BufferLocation))
            view_nothing(true);
        else
            original<void(STDMETHODCALLTYPE *)(void *, const void *, D3D12_CPU_DESCRIPTOR_HANDLE)>(
                device, 17)(device, &view, host);
    } else {
        const auto size = std::min(room, bytes ? bytes : room);
        // structured when the descriptor has a stride that is not a format's, raw otherwise;
        // promote RAW / stride-4 / stride-8 buffers to stride 16 for translated heap shaders
        const bool want_s16 = console == Target::scarlett &&
                              console_heap_shaders_active.load(std::memory_order_acquire) &&
                              (offset % 16 == 0);
        const UINT use_stride = stride >= 16 && offset % stride == 0 ? stride
                                : want_s16                           ? 16u
                                           : (stride > 4 && offset % stride == 0 ? stride : 0u);
        const bool structured = use_stride != 0;
        const UINT element = structured ? use_stride : 4;
        if (type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
            view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Buffer = {offset / element, static_cast<UINT>(size / element),
                           structured ? use_stride : 0,
                           structured ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
            std::uint64_t copied = 0;
            if (!fit_buffer_view(resource, view) ||
                (raw_off_16(view) && !copy_raw_view(resource, view, copied))) {
                view_nothing(true);
            } else {
                original<void(STDMETHODCALLTYPE *)(void *, void *, const void *,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 18)(
                    device, resource, &view, host);
                const std::lock_guard lock(memory_view_mutex);
                buffer_views[host.ptr] = {resource, view, address};
            }
            if (copied)
                keep_raw_copy({at}, view, copied);
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
            view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            view.Buffer = {offset / element, static_cast<UINT>(size / element),
                           structured ? use_stride : 0, 0,
                           structured ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW};
            // a raw view not on 16 bytes is of nothing: a copy would lose what the GPU writes
            if (!fit_buffer_view(resource, view) || raw_off_16(view)) {
                view_nothing(true);
            } else {
                original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE)>(device, 19)(
                    device, resource, nullptr, &view, host);
                D3D12_UNORDERED_ACCESS_VIEW_DESC raw_orig{};
                bool from_raw = false;
                if (want_s16 && stride <= 4) {
                    raw_orig = view;
                    raw_orig.Format = DXGI_FORMAT_R32_TYPELESS;
                    raw_orig.Buffer = {offset / 4, static_cast<UINT>(size / 4), 0, 0,
                                       D3D12_BUFFER_UAV_FLAG_RAW};
                    from_raw = true;
                }
                const std::lock_guard lock(memory_view_mutex);
                uav_views[host.ptr] = {resource, view, raw_orig, from_raw};
            }
        }
    }
    set_mark(heap, at);
}
void decode_table(const void *signature, UINT parameter, std::uint64_t gpu) {
    std::vector<TableRange> ranges;
    {
        const std::lock_guard lock(signature_mutex);
        const auto found = tables_of.find(signature);
        if (found == tables_of.end() || parameter >= found->second.size())
            return;
        ranges = found->second[parameter];
    }
    ShadowHeap heap{};
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *found = shadow_heap(gpu);
        if (!found || !found->shader_visible)
            return;
        heap = *found;
    }
    const std::uintptr_t table = gpu;
    for (const auto &range : ranges)
        for (UINT i = 0; i < range.count; ++i) {
            const auto at = table + std::uintptr_t{range.offset + i} * heap.stride;
            if (at + heap.stride > heap.end)
                break;
            decode_as(heap, at, range.type);
        }
}
DXGI_FORMAT host_format(DXGI_FORMAT format, bool resource) {
    switch (static_cast<int>(format)) {
    case 118:
        return resource ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_D24_UNORM_S8_UINT;
    case 119:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 120:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    default:
        return format;
    }
}
bool packed_16(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_B5G5R5A1_UNORM || format == DXGI_FORMAT_B4G4R4A4_UNORM;
}
DXGI_FORMAT target_format(DXGI_FORMAT format) {
    return packed_16(format)                          ? DXGI_FORMAT_R8G8B8A8_UNORM
           : format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                      : format;
}
DXGI_FORMAT view_format(ID3D12Resource *resource, DXGI_FORMAT format) {
    format = host_format(format);
    const auto drawn = target_format(format);
    return drawn != format && resource && resource->GetDesc().Format == drawn ? drawn : format;
}
const D3D12_CLEAR_VALUE *host_clear(const D3D12_CLEAR_VALUE *clear, D3D12_CLEAR_VALUE &host) {
    if (!clear || target_format(host_format(clear->Format)) == clear->Format)
        return clear;
    host = *clear;
    host.Format = target_format(host_format(clear->Format));
    return &host;
}
thread_local void *copying_for = nullptr;
std::uint64_t readable_bytes(const void *address, std::uint64_t bytes) {
    const auto start = reinterpret_cast<std::uint64_t>(address);
    if (start && bytes)
        modules::materialize_title_memory(
            static_cast<std::uintptr_t>(start),
            static_cast<std::size_t>(std::min<std::uint64_t>(bytes, 64ull << 20)));
    std::uint64_t readable = 0;
    while (readable < bytes) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(start + readable), &info, sizeof info) ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            break;
        readable = reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize - start;
    }
    return std::min(readable, bytes);
}
void STDMETHODCALLTYPE create_cbv(ID3D12Device *self, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                  Handle handle) {
    D3D12_CONSTANT_BUFFER_VIEW_DESC host{};
    bool copied = false;
    if (desc) {
        host = *desc;
        // the console takes a view of any size; the host wants multiples of 256 bytes, and
        // removes the device over one that is not. No more than the buffer has, as for the
        // other views (see fit_buffer_view), where it has 256 bytes.
        ID3D12Resource *buffer = nullptr;
        std::uint64_t offset = 0, room = 0;
        host.SizeInBytes = (host.SizeInBytes + 255u) & ~255u;
        if (buffer_at(host.BufferLocation, buffer, offset, room) && room < host.SizeInBytes &&
            room >= 256)
            host.SizeInBytes = static_cast<UINT>(room & ~255ull);
        // On the Series console the view may be of any memory the title has, a buffer or
        // not, and start anywhere: the host drops the device over an address that is in no
        // buffer of its own. Such constants are copied to where the host takes them, as
        // they are when the view is made (a title may make its views as it draws).
        const auto given = host.BufferLocation;
        const auto direct = gpu_address(given);
        host.BufferLocation = direct ? direct : root_address(given);
        MEMORY_BASIC_INFORMATION info{};
        const bool readable_title =
            VirtualQuery(reinterpret_cast<void *>(given), &info, sizeof info) &&
            info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        // root_address has copied what is memory of the title's and in no buffer
        copied = !direct && host.BufferLocation != given && readable_title;
        if (host.BufferLocation & 255) {
            if (readable_title) {
                const auto avail =
                    readable_bytes(reinterpret_cast<const void *>(given), host.SizeInBytes);
                if (avail)
                    if (const auto copy = ring_copy(reinterpret_cast<const void *>(given), avail)) {
                        host.BufferLocation = copy;
                        copied = true;
                    }
            } else if (buffer) {
                const auto avail = std::min<std::uint64_t>(host.SizeInBytes, room);
                std::uint64_t kept = 0;
                const bool mapped = mapped_address(buffer, kept);
                void *memory = reinterpret_cast<void *>(kept);
                const D3D12_RANGE read{static_cast<SIZE_T>(offset),
                                       static_cast<SIZE_T>(offset + avail)};
                if (avail && (mapped || (SUCCEEDED(buffer->Map(0, &read, &memory)) && memory))) {
                    const auto copy =
                        ring_copy(static_cast<const std::uint8_t *>(memory) + offset, avail);
                    if (!mapped) {
                        const D3D12_RANGE none{0, 0};
                        buffer->Unmap(0, &none);
                    }
                    if (copy) {
                        host.BufferLocation = copy;
                        copied = true;
                    }
                }
            }
            if (host.BufferLocation & 255)
                host.BufferLocation = buffer ? (host.BufferLocation & ~255ull) : 0;
        }
        if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 12) {
            std::fprintf(stderr,
                         "[Lost] CreateConstantBufferView(%llx, %u bytes) -> %llx, %u bytes, "
                         "from %s%c",
                         static_cast<unsigned long long>(given), desc->SizeInBytes,
                         static_cast<unsigned long long>(host.BufferLocation), host.SizeInBytes,
                         detail::guest_location(_ReturnAddress()).c_str(), 10);
            float words[16]{};
            if (desc->SizeInBytes >= 0x1a0 && info.State == MEM_COMMIT)
                std::memcpy(words, reinterpret_cast<const void *>(given + 0x160), sizeof words);
            std::fprintf(stderr,
                         "[Lost]   at 0x160: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g "
                         "%g%c",
                         words[0], words[1], words[2], words[3], words[4], words[5], words[6],
                         words[7], words[8], words[9], words[10], words[11], words[12], words[13],
                         words[14], words[15], 10);
            std::fflush(stderr);
        }
        // Memory the title has reserved and not yet committed is in no buffer and cannot be
        // copied: the view is of nothing for now, and made again when a draw reads it, by
        // which time the title has the memory and what it put there.
        if (console == Target::scarlett && given && host.BufferLocation == given && !copied &&
            VirtualQuery(reinterpret_cast<void *>(given), &info, sizeof info) &&
            info.State == MEM_RESERVE) {
            host.BufferLocation = 0;
            copied = true;
        }
        // memory the host's GPU cannot see and has no copy of: a view of nothing, whose
        // reads give 0
        if (!host.BufferLocation)
            host = {};
    }
    original<void(STDMETHODCALLTYPE *)(void *, const void *, Handle)>(self, 17)(
        self, desc ? &host : nullptr, host_handle(handle));
    mark_host(handle);
    if (copied) {
        MemoryView view;
        view.handle = handle;
        view.constants = true;
        view.buffer = *desc;
        keep_memory_view(view);
    }
}
DXGI_FORMAT typed_format(DXGI_FORMAT format, bool srgb) {
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_BC1_TYPELESS:
        return srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:
        return srgb ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:
        return srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:
        return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:
        return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return srgb ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:
        return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:
        return srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
    default:
        return format;
    }
}
D3D12_SHADER_RESOURCE_VIEW_DESC whole_shader_view(const D3D12_RESOURCE_DESC &of,
                                                  DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const UINT slices = of.DepthOrArraySize;
    if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Texture3D.MipLevels = UINT_MAX;
    } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        view.ViewDimension =
            slices > 1 ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
        view.Texture1DArray = {0, UINT_MAX, 0, slices, 0};
    } else if (of.SampleDesc.Count > 1) {
        view.ViewDimension =
            slices > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
        view.Texture2DMSArray = {0, slices};
    } else if (slices > 1) {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray = {0, UINT_MAX, 0, slices, 0, 0};
    } else {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = UINT_MAX;
    }
    return view;
}
} // namespace impl
} // namespace xv::runtime::modules::d3d12x
