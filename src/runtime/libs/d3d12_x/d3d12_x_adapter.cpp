#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
Target console = Target::durango;
AdapterWrapper adapter_wrapper = nullptr;
std::atomic<ID3D12CommandQueue *> first_direct_queue{nullptr};
std::atomic<bool> active_d3d12_vulkan{false};
const VulkanD3D12Modules &vulkan_d3d12_modules() {
    static const VulkanD3D12Modules loaded = [] {
        VulkanD3D12Modules m{};
        const auto base = host::executable_directory();
        const DWORD search = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
        m.dxgi = LoadLibraryExW((base / graphics::vulkan_dxgi_module).c_str(), nullptr, search);
        if (!m.dxgi)
            m.dxgi = LoadLibraryExW((base / graphics::legacy_vulkan_dxgi_module).c_str(), nullptr,
                                    search);
        m.d3d12 = LoadLibraryExW((base / graphics::vulkan_d3d12_module).c_str(), nullptr, search);
        return m;
    }();
    return loaded;
}
bool prefer_vulkan_d3d12() {
    return active_d3d12_vulkan.load() || graphics::effective_backend() == graphics::Backend::vulkan;
}
HRESULT create_dxgi_factory_for(bool use_vulkan, UINT flags, REFIID iid, void **factory) {
    if (use_vulkan) {
        if (const auto dxgi_lib = vulkan_d3d12_modules().dxgi) {
            using Create2 = HRESULT(WINAPI *)(UINT, REFIID, void **);
            if (const auto fn =
                    reinterpret_cast<Create2>(GetProcAddress(dxgi_lib, "CreateDXGIFactory2")))
                return fn(flags, iid, factory);
            using Create1 = HRESULT(WINAPI *)(REFIID, void **);
            if (const auto fn1 =
                    reinterpret_cast<Create1>(GetProcAddress(dxgi_lib, "CreateDXGIFactory1")))
                return fn1(iid, factory);
        }
    }
    return CreateDXGIFactory2(flags, iid, factory);
}
HRESULT WINAPI serialize_root_signature(const void *desc, UINT version, void **blob,
                                        void **errors) {
    using Serialize = HRESULT(WINAPI *)(const void *, UINT, void **, void **);
    const auto serialize = host_d3d12<Serialize>("D3D12SerializeRootSignature");
    if (!serialize)
        return E_NOTIMPL;
    const auto *typed = static_cast<const D3D12_ROOT_SIGNATURE_DESC *>(desc);
    D3D12_ROOT_SIGNATURE_DESC known{};
    if (typed && (typed->Flags & ~0xfff)) {
        known = *typed;
        known.Flags &= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0xfff);
        typed = &known;
    }
    auto result = serialize(typed, version, blob, errors);
    if (result == E_INVALIDARG && typed && (typed->Flags & 0xc00)) {
        if (errors && *errors) {
            static_cast<IUnknown *>(*errors)->Release();
            *errors = nullptr;
        }
        known = *typed;
        known.Flags &= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x3ff);
        result = serialize(&known, version, blob, errors);
    }
    return result;
}
HRESULT WINAPI serialize_versioned_root_signature(const void *desc, void **blob, void **errors) {
    using Serialize = HRESULT(WINAPI *)(const void *, void **, void **);
    const auto serialize = host_d3d12<Serialize>("D3D12SerializeVersionedRootSignature");
    // the console's own flags (0x1000000 and 0x2000000 seen), which the host turns down
    const auto *versioned = static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *>(desc);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC known{};
    if (versioned && versioned->Desc_1_1.Flags & ~0xfff) {
        known = *versioned;
        known.Desc_1_1.Flags &= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0xfff);
        versioned = &known;
    }
    ID3DBlob *said = nullptr;
    auto result =
        serialize ? serialize(versioned, blob, reinterpret_cast<void **>(&said)) : E_NOTIMPL;
    // A host without the heaps a shader indexes itself (the flags 0x400 and 0x800, which
    // Windows 10's Direct3D 12 does not know): the signature is made without them, so that
    // the title has one, and shaders that index the heaps are not served by it.
    if (result == E_INVALIDARG && versioned && versioned->Desc_1_1.Flags & 0xc00) {
        if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] the host's Direct3D 12 has no directly indexed descriptor "
                         "heaps (root signature flags 0x%x): made without\n",
                         versioned->Desc_1_1.Flags);
            std::fflush(stderr);
        }
        if (said)
            said->Release();
        said = nullptr;
        known = *versioned;
        known.Desc_1_1.Flags &= static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x3ff);
        versioned = &known;
        result = serialize(versioned, blob, reinterpret_cast<void **>(&said));
    }
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Runtime] D3D12SerializeVersionedRootSignature version %d, %u parameters, "
                     "%u static samplers, flags 0x%x: 0x%08lx %s\n",
                     versioned ? versioned->Version : 0,
                     versioned ? versioned->Desc_1_1.NumParameters : 0,
                     versioned ? versioned->Desc_1_1.NumStaticSamplers : 0,
                     versioned ? versioned->Desc_1_1.Flags : 0, static_cast<unsigned long>(result),
                     said ? static_cast<const char *>(said->GetBufferPointer()) : "");
        std::fflush(stderr);
    }
    if (errors)
        *errors = said;
    else if (said)
        said->Release();
    return result;
}
HRESULT WINAPI root_signature_deserializer(const void *blob, SIZE_T size, REFIID iid,
                                           void **reader) {
    using Create = HRESULT(WINAPI *)(const void *, SIZE_T, REFIID, void **);
    const auto create = host_d3d12<Create>("D3D12CreateRootSignatureDeserializer");
    return create ? create(blob, size, iid, reader) : E_NOTIMPL;
}
HRESULT WINAPI versioned_root_signature_deserializer(const void *blob, SIZE_T size, REFIID iid,
                                                     void **reader) {
    using Create = HRESULT(WINAPI *)(const void *, SIZE_T, REFIID, void **);
    const auto create = host_d3d12<Create>("D3D12CreateVersionedRootSignatureDeserializer");
    return create ? create(blob, size, iid, reader) : E_NOTIMPL;
}
HRESULT WINAPI create_device_12(void *adapter, UINT, REFIID iid, void **device) {
    if (!device) {
        IUnknown *probe = nullptr;
        const auto hr =
            xbox_create_device(adapter, nullptr, iid, reinterpret_cast<void **>(&probe));
        if (probe)
            probe->Release();
        return SUCCEEDED(hr) ? S_FALSE : hr;
    }
    return xbox_create_device(adapter, nullptr, iid, device);
}
Slot *original_vtable(void *object) {
    return static_cast<Slot *>((*static_cast<Slot **>(object))[-1]);
}
std::array<CodeRange, 4> test_code;
std::mutex test_code_mutex;
bool title_code(const void *address) {
    if (detail::in_title(address))
        return true;
    const auto *const at = static_cast<const std::uint8_t *>(address);
    for (const auto &range : test_code)
        if (at >= range.start.load() && at < range.end.load())
            return true;
    return false;
}
bool title_called_slot(const void *address, std::size_t index) {
    if (!title_code(address))
        return false;
    const auto *code = static_cast<const std::uint8_t *>(address);
    const auto offset = static_cast<std::uint32_t>(index * 8);
    std::uint32_t disp32;
    std::memcpy(&disp32, code - 4, 4);
    // FF /2 with a 32-bit displacement: FF 90+r, or FF 94 and a SIB byte
    if (disp32 == offset &&
        ((code[-6] == 0xff && (code[-5] & 0xf8) == 0x90) || (code[-7] == 0xff && code[-6] == 0x94)))
        return true;
    // slot 0, no displacement: FF 10+r
    if (offset == 0 && code[-2] == 0xff && (code[-1] & 0xf8) == 0x10)
        return true;
    // with an 8-bit displacement: FF 50+r d8
    if (offset < 0x80 && code[-1] == offset && code[-3] == 0xff && (code[-2] & 0xf8) == 0x50)
        return true;
    // `call reg` (FF D0+r, with a prefix for r8 to r15), or Control Flow Guard's
    // `call [rip + disp32]` (FF 15 disp32, target in RAX): the slot was loaded into the
    // register first, with `mov reg, [reg + Index * 8]` a few instructions back.
    std::int32_t rip_disp = 0;
    std::memcpy(&rip_disp, code - 4, 4);
    const bool cfg_call = code[-6] == 0xff && code[-5] == 0x15 && title_code(code + rip_disp);
    const std::size_t cfg_len = cfg_call ? ((code[-7] & 0xf0) == 0x40 ? 7u : 6u) : 0u;
    if ((code[-2] == 0xff && (code[-1] & 0xf8) == 0xd0) ||
        (code[-3] == 0xff && (code[-2] & 0xf8) == 0xd0 && (code[-3 - 0 + 0] || true) &&
         (code[-4] & 0xf8) == 0x40) ||
        cfg_call) {
        const std::size_t call_bytes = cfg_call ? cfg_len : 2u;
        for (const auto *at = code - call_bytes - 1; at > code - 160; --at) {
            if (at[0] != 0x8b)
                continue;
            if (cfg_call && ((at[1] & 0x38) != 0 || (at[-1] & 0xf8) != 0x48))
                continue;
            const auto mode = at[1] >> 6;
            if (mode == 3)
                continue;
            const std::size_t skip = (at[1] & 7) == 4 ? 3 : 2; // a SIB byte follows
            std::uint32_t loaded = ~0u;
            if (mode == 2)
                std::memcpy(&loaded, at + skip, 4);
            else if (mode == 1)
                loaded = at[skip];
            else if (mode == 0)
                loaded = 0;
            if (loaded == offset && (mode != 0 || offset == 0))
                return true;
            if (cfg_call)
                return false;
        }
        return false;
    }
    // Another slot's call is the host's runtime going on from one method to the next. A call
    // of a function of the title's own is the title's: the function ends in a jump through
    // the slot (the out-of-line side of the device's inline methods does).
    if ((code[-6] == 0xff && (code[-5] & 0xf8) == 0x90) || (code[-7] == 0xff && code[-6] == 0x94) ||
        (code[-3] == 0xff && (code[-2] & 0xf8) == 0x50) ||
        (code[-2] == 0xff && (code[-1] & 0xf8) == 0x10))
        return false;
    std::int32_t relative;
    std::memcpy(&relative, code - 4, 4);
    return code[-5] == 0xe8 && title_code(code + relative);
}
std::mutex console_vtables_mutex;
std::set<const void *> console_vtables;
bool console_vtable_at(const void *vtable) {
    const std::lock_guard lock(console_vtables_mutex);
    return console_vtables.contains(vtable);
}
bool small_colour(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_B5G6R5_UNORM || format == DXGI_FORMAT_B5G5R5A1_UNORM ||
           format == DXGI_FORMAT_B4G4R4A4_UNORM;
}
bool host_draws(ID3D12Device *device, DXGI_FORMAT format) {
    static std::atomic<int> answers[3]{}; // 1 yes, -1 no, 0 not asked yet
    auto &answer = answers[format == DXGI_FORMAT_B5G6R5_UNORM     ? 0
                           : format == DXGI_FORMAT_B5G5R5A1_UNORM ? 1
                                                                  : 2];
    if (const int known = answer.load())
        return known > 0;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    if (!device ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)))
        return false;
    const bool draws = (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) &&
                       (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
                       (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    answer = draws ? 1 : -1;
    return draws;
}
DXGI_FORMAT host_format(ID3D12Device *device, DXGI_FORMAT format, FormatUse use,
                        D3D12_RESOURCE_FLAGS flags) {
    // (as a number: the console's own are no values of the host's enumeration)
    switch (static_cast<int>(format)) {
    case XBOX_DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT:
    case XBOX_DXGI_FORMAT_R10G10B10_6E4_A2_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case XBOX_DXGI_FORMAT_D16_UNORM_S8_UINT:
    case XBOX_DXGI_FORMAT_R16_UNORM_X8_TYPELESS:
    case XBOX_DXGI_FORMAT_X16_TYPELESS_G8_UINT:
        return use == FormatUse::resource     ? DXGI_FORMAT_R24G8_TYPELESS
               : use == FormatUse::depth_view ? DXGI_FORMAT_D24_UNORM_S8_UINT
               : format == XBOX_DXGI_FORMAT_X16_TYPELESS_G8_UINT
                   ? DXGI_FORMAT_X24_TYPELESS_G8_UINT
                   : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case XBOX_DXGI_FORMAT_R10G10B10_SNORM_A2_UNORM:
        return DXGI_FORMAT_R16G16B16A16_SNORM;
    case XBOX_DXGI_FORMAT_R4G4_UNORM:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM: {
        const bool drawn =
            use == FormatUse::target_view ||
            (use == FormatUse::resource && (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
        return drawn && !host_draws(device, format) ? DXGI_FORMAT_R8G8B8A8_UNORM : format;
    }
    default:
        return format;
    }
}
const D3D12_CLEAR_VALUE *host_clear_value(ID3D12Device *device, const D3D12_CLEAR_VALUE *clear,
                                          D3D12_RESOURCE_FLAGS flags, D3D12_CLEAR_VALUE &host) {
    if (!clear)
        return nullptr;
    host = *clear;
    host.Format =
        host_format(device, clear->Format,
                    flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ? FormatUse::depth_view
                                                                    : FormatUse::target_view);
    return &host;
}
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
resource_allocation_info(D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Device *self, UINT mask,
                         UINT count, const D3D12_RESOURCE_DESC *descs) {
    // A Series title's texture takes what the console's layout of it does, in the swizzle
    // mode it names or the one the console picks. That is how its archives store one that is
    // only read: a title may read a streamed texture in pieces of this size, and the console's
    // reader stops on a piece that does not end where one of the archive's does, smaller or
    // larger. A title also lays out the targets of a frame in memory by these sizes, against
    // a budget of the console's: the host's, larger for small ones, go past a Series S's. The
    // host lays out its own resources, which are made apart from the title's memory.
    std::uint64_t laid_size = 0, laid_alignment = 1;
    if (console == Target::scarlett && descs && count == 1 &&
        !series_allocation(descs, laid_size, laid_alignment))
        laid_size = 0;
    const struct Laid {
        D3D12_RESOURCE_ALLOCATION_INFO *info;
        std::uint64_t size;
        ~Laid() {
            if (size && info->SizeInBytes != UINT64_MAX)
                info->SizeInBytes = size;
        }
    } laid{info, laid_size};
    std::vector<D3D12_RESOURCE_DESC> host(descs, descs + (descs ? count : 0));
    for (auto &desc : host) {
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(desc.Flags & 0xff);
        host_resource_format(self, desc);
        // the console's own layouts (0x100 and up) are the host's to choose
        if (desc.Layout >= 0x100)
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    using Get = D3D12_RESOURCE_ALLOCATION_INFO *(
        STDMETHODCALLTYPE *)(void *, D3D12_RESOURCE_ALLOCATION_INFO *, UINT, UINT,
                             const D3D12_RESOURCE_DESC *);
    const auto get = original<Get>(self, 25);
    get(self, info, mask, count, host.data());
    // an alignment the console takes and the host does not (4 KiB for any texture): the
    // host's own, and the size it has then
    if (info->SizeInBytes == UINT64_MAX) {
        for (auto &desc : host)
            desc.Alignment = 0;
        get(self, info, mask, count, host.data());
        // a texture the host has no such thing as (a format it does not draw to): the
        // size of its plain layout, for a title that sizes its memory by this
        if (info->SizeInBytes == UINT64_MAX && !host.empty()) {
            std::uint64_t total = 0;
            for (const auto &desc : host) {
                const auto bytes =
                    desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                        ? desc.Width
                        : modules::texture_bytes(static_cast<std::uint32_t>(desc.Width),
                                                 desc.Height, desc.MipLevels, desc.DepthOrArraySize,
                                                 static_cast<std::uint32_t>(desc.Format));
                total += (bytes + 0xffff) & ~std::uint64_t{0xffff};
            }
            if (static std::atomic<int> shown{0}; shown++ < 8)
                std::fprintf(stderr,
                             "[Runtime] GetResourceAllocationInfo: the host has no size for "
                             "dimension %d %llux%ux%u mips %u format %d samples %u layout %d "
                             "flags 0x%x: %llu bytes by the plain layout\n",
                             host[0].Dimension, host[0].Width, host[0].Height,
                             host[0].DepthOrArraySize, host[0].MipLevels, host[0].Format,
                             host[0].SampleDesc.Count, host[0].Layout, host[0].Flags, total);
            *info = {total, 0x10000};
        }
    }
    return info;
}
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE
resource_allocation_info_2(D3D12_RESOURCE_ALLOCATION_INFO *info, ID3D12Device *self, UINT mask,
                           UINT count, const std::uint8_t *descs, std::uint64_t *each) {
    std::vector<D3D12_RESOURCE_DESC> plain(descs ? count : 0);
    for (UINT i = 0; i < plain.size(); ++i)
        std::memcpy(&plain[i], descs + std::size_t{i} * 72, sizeof plain[i]);
    resource_allocation_info(info, self, mask, static_cast<UINT>(plain.size()), plain.data());
    std::uint64_t offset = 0;
    for (UINT i = 0; each && i < plain.size(); ++i) {
        D3D12_RESOURCE_ALLOCATION_INFO one{};
        resource_allocation_info(&one, self, mask, 1, &plain[i]);
        const auto alignment = std::max<std::uint64_t>(one.Alignment, 1);
        offset = (offset + alignment - 1) / alignment * alignment;
        each[3 * i] = offset;
        each[3 * i + 1] = one.Alignment;
        each[3 * i + 2] = one.SizeInBytes;
        offset += one.SizeInBytes;
    }
    return info;
}
D3D12_HEAP_PROPERTIES *STDMETHODCALLTYPE custom_heap_properties(D3D12_HEAP_PROPERTIES *properties,
                                                                ID3D12Device *self, UINT node,
                                                                D3D12_HEAP_TYPE type) {
    using Get = D3D12_HEAP_PROPERTIES *(STDMETHODCALLTYPE *)(void *, D3D12_HEAP_PROPERTIES *, UINT,
                                                             D3D12_HEAP_TYPE);
    return original<Get>(self, 26)(self, properties, node, type);
}
HRESULT STDMETHODCALLTYPE no_console_method(void *) { return E_NOTIMPL; }
std::mutex live_resource_mutex;
std::set<const void *> tracked_resources;
std::set<const void *> destroyed_resources;
bool is_live_resource(const void *resource) {
    if (!resource)
        return false;
    {
        const std::lock_guard lock(live_resource_mutex);
        if (destroyed_resources.contains(resource))
            return false;
    }
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(resource, &info, sizeof info) && info.State == MEM_COMMIT &&
           !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}
void console_resource(void *resource) {
    if (!resource)
        return;
    bool register_cb = false;
    {
        const std::lock_guard lock(live_resource_mutex);
        destroyed_resources.erase(resource);
        register_cb = tracked_resources.insert(resource).second;
    }
    if (register_cb) {
        if (ID3DDestructionNotifier *notifier = nullptr;
            SUCCEEDED(static_cast<IUnknown *>(resource)->QueryInterface(IID_PPV_ARGS(&notifier))) &&
            notifier) {
            UINT id = 0;
            notifier->RegisterDestructionCallback(
                [](void *gone) {
                    const std::lock_guard lock(live_resource_mutex);
                    tracked_resources.erase(gone);
                    destroyed_resources.insert(gone);
                },
                resource, &id);
            notifier->Release();
        }
    }
    if (std::getenv("XV_PATCH_RESOURCES"))
        console_vtable<Family::resource>(resource, 15, 17,
                                         {{15, reinterpret_cast<Slot>(&no_console_method)},
                                          {16, reinterpret_cast<Slot>(&no_console_method)}});
}
} // namespace impl
} // namespace xv::runtime::modules::d3d12x
