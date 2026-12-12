#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"
#include "shader/inflate.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
std::mutex proxy_mutex;
std::set<const void *> list_proxies;
void mark_pipeline(ListProxy *list, ID3D12PipelineState *state) {
    if (!dred_marks() || !state)
        return;
    std::wstring text;
    {
        const std::lock_guard lock(kept_mutex);
        const auto found = pipeline_marks.find(state);
        text = found == pipeline_marks.end() ? L"?" : found->second;
    }
    list->host->SetMarker(0, L"", sizeof(wchar_t));
    const std::lock_guard lock(proxy_mutex);
    if (list->marks.empty())
        list->marks.emplace_back();
    list->marks.back().push_back(std::move(text));
}
void STDMETHODCALLTYPE ignored_list_marker(void *, UINT, const void *, UINT) {}
std::wstring marked_pipeline(const void *host, const D3D12_AUTO_BREADCRUMB_OP *history, UINT count,
                             UINT done) {
    UINT before = 0, all = 0;
    for (UINT i = 0; i < count; ++i)
        if (history[i] == D3D12_AUTO_BREADCRUMB_OP_SETMARKER)
            ++all, before += i < done;
    const std::lock_guard lock(proxy_mutex);
    for (const auto *const proxy : list_proxies) {
        const auto *const list = static_cast<const ListProxy *>(proxy);
        if (list->host != host)
            continue;
        for (auto at = list->marks.rbegin(); at != list->marks.rend(); ++at)
            if (at->size() == all)
                return before ? (*at)[before - 1] : L"(none yet)";
        return L"(not kept)";
    }
    return L"(not a list of the title's)";
}
ID3D12CommandList *host_list(void *list) {
    const std::lock_guard lock(proxy_mutex);
    return list_proxies.contains(list) ? static_cast<ListProxy *>(list)->host
                                       : static_cast<ID3D12CommandList *>(list);
}
List *host_of(void *self) { return static_cast<ListProxy *>(self)->host; }
std::array<std::size_t, list_slots> list_map{};
void map_list_slots() {
    for (std::size_t slot = 0; slot < list_slots; ++slot)
        list_map[slot] = slot <= 27               ? slot
                         : slot < 32              ? slot + 24
                         : slot < 56              ? slot - 4
                         : slot < host_list_slots ? slot
                                                  : unmapped;
    // CopyTextureRegion with one more argument, which the host's has not
    list_map[83] = 16;
    // DispatchX and CopyResourceX likewise: Dispatch and CopyResource, and flags
    list_map[78] = 14;
    list_map[84] = 17;
    if (console == Target::durango) {
        for (std::size_t slot = 104; slot <= 110; ++slot)
            list_map[slot] = slot - 44;
        return;
    }
    for (std::size_t slot = 105; slot <= 121; ++slot)
        list_map[slot] = slot - 45;
    list_map[124] = 77; // RSSetShadingRate
    list_map[125] = 78; // RSSetShadingRateImage
    list_map[127] = 79; // DispatchMesh
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE list_method(void *self, std::uint64_t a, std::uint64_t b,
                                            std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                            std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                            std::uint64_t i, std::uint64_t j) {
    static const bool tracing = std::getenv("XV_D3D_TRACE") != nullptr;
    if (static std::atomic<int> calls{0}; tracing && calls++ < 2) {
        std::fprintf(
            stderr,
            "[Runtime] Direct3D 12 command list slot %zu (%llx %llx %llx %llx %llx) from %s\n",
            Index, a, b, c, d, e, detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    const auto target = list_map[Index];
    if (target == unmapped) {
        if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] unimplemented Direct3D 12 call: command list slot %zu (%llx, "
                         "%llx) from %s\n",
                         Index, a, b, detail::guest_location(_ReturnAddress()).c_str());
            std::fflush(stderr);
        }
        return E_NOTIMPL;
    }
    auto *const host = host_of(self);
    const auto result = reinterpret_cast<Raw>((*reinterpret_cast<Slot **>(host))[target])(
        host, a, b, c, d, e, f, g, h, i, j);
    lost_check("list", Index, _ReturnAddress(), self);
    return result;
}
HRESULT STDMETHODCALLTYPE list_query(void *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    // The later interfaces are the same object on the console, and on the host: the proxy
    // answers for those the host's list has. ID3D12GraphicsCommandList5 and 6 had other
    // interface IDs in the kits than the ones the desktop shipped with.
    static constexpr GUID kit_list5{
        0x55050859, 0x4024, 0x474c, {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
    static constexpr GUID kit_list6{
        0xc3827890, 0x4024, 0x474c, {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
    static constexpr GUID kit_list8{
        0xee936ef9, 0x599d, 0x4d28, {0x93, 0x8e, 0x23, 0xc4, 0xad, 0x05, 0xce, 0x51}};
    const auto &host_iid = iid == kit_list5   ? __uuidof(ID3D12GraphicsCommandList5)
                           : iid == kit_list6 ? __uuidof(ID3D12GraphicsCommandList6)
                                              : host_d3d12_iid(iid);
    bool ours = is_any<IUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12CommandList,
                       ID3D12GraphicsCommandList>(host_iid) ||
                iid == kit_list8;
    if (!ours &&
        is_any<ID3D12GraphicsCommandList1, ID3D12GraphicsCommandList2, ID3D12GraphicsCommandList3,
               ID3D12GraphicsCommandList4, ID3D12GraphicsCommandList5, ID3D12GraphicsCommandList6,
               ID3D12GraphicsCommandList7>(host_iid)) {
        IUnknown *later = nullptr;
        if (SUCCEEDED(host_of(self)->QueryInterface(host_iid, reinterpret_cast<void **>(&later)))) {
            later->Release();
            ours = true;
        }
    }
    if (ours) {
        ++static_cast<ListProxy *>(self)->references;
        *object = self;
        return S_OK;
    }
    return host_of(self)->QueryInterface(host_iid, object);
}
ULONG STDMETHODCALLTYPE list_add_ref(void *self) {
    return ++static_cast<ListProxy *>(self)->references;
}
ULONG STDMETHODCALLTYPE list_release(void *self) {
    auto *const proxy = static_cast<ListProxy *>(self);
    const auto left = --proxy->references;
    if (left == 0) {
        {
            const std::lock_guard lock(proxy_mutex);
            list_proxies.erase(proxy);
        }
        if (proxy->inflight_fence)
            proxy->inflight_fence->Release();
        if (proxy->is_dma) {
            auto *const dma = static_cast<DmaProxy *>(proxy);
            if (dma->allocator)
                dma->allocator->Release();
            dma->host->Release();
            delete dma;
        } else {
            if (proxy->private_allocator)
                proxy->private_allocator->Release();
            proxy->host->Release();
            delete proxy;
        }
    }
    return left;
}
std::atomic<ID3D12Device *> d3d12_device{nullptr};
void lost_check(const char *kind, std::size_t index, void *from, void *object) {
    static const bool checking = std::getenv("XV_D3D_LOST") != nullptr;
    static std::atomic<bool> told{false};
    if (!checking || told.load(std::memory_order_relaxed))
        return;
    struct Call {
        const char *kind;
        std::size_t index;
        void *from, *object;
        DWORD thread;
    };
    // a thread of its own that does nothing but look, and says where every thread is when
    // the device goes
    static const bool watching = [] {
        // what the host's runtime and driver say for a debugger (OutputDebugString raises
        // an exception to hand its text over), and from where
        AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS *exception) -> LONG {
            const auto *const record = exception->ExceptionRecord;
            if ((record->ExceptionCode != 0x40010006 && record->ExceptionCode != 0x4001000a) ||
                record->NumberParameters < 2)
                return EXCEPTION_CONTINUE_SEARCH;
            const bool wide = record->ExceptionCode == 0x4001000a;
            const auto text = record->ExceptionInformation[1];
            const bool removing =
                wide ? std::wcsstr(reinterpret_cast<const wchar_t *>(text), L"Removing") != nullptr
                     : std::strstr(reinterpret_cast<const char *>(text), "Removing") != nullptr;
            if (wide)
                std::fprintf(stderr, "[Said] thread %lu: %ls", GetCurrentThreadId(),
                             reinterpret_cast<const wchar_t *>(text));
            else
                std::fprintf(stderr, "[Said] thread %lu: %s", GetCurrentThreadId(),
                             reinterpret_cast<const char *>(text));
            std::fflush(stderr);
            // the thread that says so is the one whose call the host drops the device for
            if (removing) {
                std::fputs(lost_last, stderr);
                std::fflush(stderr);
            }
            if (removing)
                detail::report_thread_stacks(exception->ContextRecord->Rsp);
            return EXCEPTION_CONTINUE_SEARCH;
        });
        std::thread([] {
            for (const auto *name : {L"D3D12Core.dll", L"d3d12.dll", L"dxgi.dll", L"nvwgf2umx.dll",
                                     L"xvboot.exe", L"d3d12SDKLayers.dll"})
                std::fprintf(stderr, "[Stacks] %ls is at %llx%c", name,
                             static_cast<unsigned long long>(
                                 reinterpret_cast<std::uintptr_t>(GetModuleHandleW(name))),
                             10);
            std::fflush(stderr);
            for (;;) {
                auto *const watched = d3d12_device.load();
                if (watched && FAILED(watched->GetDeviceRemovedReason()))
                    break;
                YieldProcessor();
            }
            std::fprintf(stderr, "[Runtime] the host has dropped the device; the threads:%c", 10);
            detail::report_thread_stacks();
        }).detach();
        return true;
    }();
    static_cast<void>(watching);
    static Call ring[64];
    static std::atomic<std::uint64_t> next{0};
    const auto at = next++;
    ring[at % 64] = {kind, index, from, object, GetCurrentThreadId()};
    auto *const device = d3d12_device.load();
    if (!device || SUCCEEDED(device->GetDeviceRemovedReason()) || told.exchange(true))
        return;
    std::fprintf(stderr, "[Runtime] the host has dropped the device (0x%08lx) by call %llu:%c",
                 static_cast<unsigned long>(device->GetDeviceRemovedReason()),
                 static_cast<unsigned long long>(at), 10);
    for (std::uint64_t i = at >= 63 ? at - 63 : 0; i <= at; ++i) {
        const auto &call = ring[i % 64];
        std::fprintf(stderr, "[Runtime]   thread %lu %s %p slot %zu from %s%c", call.thread,
                     call.kind, call.object, call.index, detail::guest_location(call.from).c_str(),
                     10);
    }
    std::fflush(stderr);
}
HRESULT STDMETHODCALLTYPE close_list(void *self) {
    auto *const lp = static_cast<ListProxy *>(self);
    if (lp->clamp_ring_used && !lp->is_dma) {
        auto *const host = host_of(self);
        const int which = host->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : 0;
        if (ID3D12Resource *ring = clamper.rings[which]) {
            D3D12_RESOURCE_BARRIER decay{};
            decay.Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                D3D12_RESOURCE_STATE_COMMON};
            host->ResourceBarrier(1, &decay);
        }
        lp->clamp_ring_used = false;
    }
    const auto result = host_of(self)->Close();
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 4000) {
        std::fprintf(stderr, "[Lost] thread %lu list %p (type %d) closed: 0x%08lx%c",
                     GetCurrentThreadId(), self, static_cast<int>(host_of(self)->GetType()),
                     static_cast<unsigned long>(result), 10);
        std::fflush(stderr);
    }
    if (FAILED(result)) {
        lp->broken = true;
        // the host drops the device when such a list is executed: what was wrong in it is
        // the debug layer's to say
        if (static std::atomic<int> shown{0}; shown++ < 8) {
            std::fprintf(
                stderr, "[Runtime] a command list (type %d) closes with 0x%08lx, from %s\n",
                static_cast<int>(host_of(self)->GetType()), static_cast<unsigned long>(result),
                detail::guest_location(_ReturnAddress()).c_str());
            std::fflush(stderr);
        }
        report_messages();
    }
    return result;
}
D3D12_RESOURCE_STATES host_state(D3D12_RESOURCE_STATES state) {
    if (state == static_cast<D3D12_RESOURCE_STATES>(0x8c3))
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    if (console == Target::durango)
        return state & ~static_cast<D3D12_RESOURCE_STATES>(0x0fd00000);
    constexpr auto structure = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    state &= ~static_cast<D3D12_RESOURCE_STATES>(0x100000);
    return state & structure && state != structure ? state & ~structure : state;
}
std::mutex state_mutex;
std::map<ID3D12Resource *, D3D12_RESOURCE_STATES> target_states;
void STDMETHODCALLTYPE resource_barrier(void *self, UINT count,
                                        const D3D12_RESOURCE_BARRIER *barriers) {
    std::vector<D3D12_RESOURCE_BARRIER> host(barriers, barriers + (barriers ? count : 0));
    for (auto &barrier : host)
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            if (barrier.Transition.pResource) {
                D3D12_HEAP_PROPERTIES heap_props{};
                if (SUCCEEDED(
                        barrier.Transition.pResource->GetHeapProperties(&heap_props, nullptr)) &&
                    (heap_props.Type == D3D12_HEAP_TYPE_UPLOAD ||
                     heap_props.Type == D3D12_HEAP_TYPE_READBACK)) {
                    barrier.Transition.StateAfter = barrier.Transition.StateBefore;
                    continue;
                }
            }
            barrier.Transition.StateBefore = host_state(barrier.Transition.StateBefore);
            barrier.Transition.StateAfter = host_state(barrier.Transition.StateAfter);
            // a depth buffer the console also writes otherwise is only one here (host_rules):
            // those states are its writing one
            if (barrier.Transition.pResource && barrier.Transition.pResource->GetDesc().Flags &
                                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
                for (auto *const state :
                     {&barrier.Transition.StateBefore, &barrier.Transition.StateAfter}) {
                    constexpr auto others =
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET;
                    if (*state & others)
                        *state = (*state & ~others) | D3D12_RESOURCE_STATE_DEPTH_WRITE;
                    if (*state & D3D12_RESOURCE_STATE_DEPTH_WRITE)
                        *state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                }
            // a level the host has not (texture_lod) is a transition of nothing, left out below
            if (const auto sub =
                    host_subresource(barrier.Transition.pResource, barrier.Transition.Subresource);
                sub == no_subresource)
                barrier.Transition.StateAfter = barrier.Transition.StateBefore;
            else
                barrier.Transition.Subresource = sub;
            if (barrier.Transition.StateAfter & D3D12_RESOURCE_STATE_RENDER_TARGET ||
                barrier.Transition.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) {
                const std::lock_guard lock(state_mutex);
                target_states[barrier.Transition.pResource] = barrier.Transition.StateAfter;
            }
        }
    // The title's placed resources are committed ones here, each with memory of its own:
    // none aliases another, and the host turns a list down for saying so.
    std::erase_if(host, [](const D3D12_RESOURCE_BARRIER &barrier) {
        return barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING ||
               (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                barrier.Transition.StateBefore == barrier.Transition.StateAfter);
    });
    // The console takes two transitions of one subresource in a call, one after the other;
    // the host takes a subresource once per call, so the call is split where one comes again.
    const auto again = [&](std::size_t first, std::size_t at) {
        if (host[at].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
            return false;
        const auto &now = host[at].Transition;
        for (auto i = first; i < at; ++i)
            if (host[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                host[i].Transition.pResource == now.pResource &&
                (host[i].Transition.Subresource == now.Subresource ||
                 host[i].Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                 now.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
                return true;
        return false;
    };
    for (std::size_t first = 0, at = 0; at <= host.size(); ++at)
        if (at == host.size() || again(first, at)) {
            if (at > first)
                host_of(self)->ResourceBarrier(static_cast<UINT>(at - first), host.data() + first);
            first = at;
        }
}
void remember_state(ID3D12Resource *resource, D3D12_RESOURCE_STATES state) {
    const std::lock_guard lock(state_mutex);
    target_states[resource] = state;
}
bool host_has_enhanced_barriers(List *host) {
    static const bool has = [host] {
        ID3D12Device *device = nullptr;
        if (FAILED(host->GetDevice(IID_PPV_ARGS(&device))))
            return false;
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
        const bool found = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,
                                                                 &options, sizeof options)) &&
                           options.EnhancedBarriersSupported;
        device->Release();
        return found;
    }();
    return has;
}
std::vector<UINT> range_subresources(ID3D12Resource *resource,
                                     const D3D12_BARRIER_SUBRESOURCE_RANGE &range) {
    const auto dropped = dropped_of(resource);
    if (!range.NumMipLevels) {
        const auto sub = host_subresource(resource, range.IndexOrFirstMipLevel);
        return sub == no_subresource ? std::vector<UINT>{} : std::vector<UINT>{sub};
    }
    const auto desc = resource->GetDesc();
    // in the title's levels, which a texture without its first levels has more of
    const UINT mips = dropped.levels ? dropped.title_mips : std::max<UINT>(desc.MipLevels, 1);
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                            ? 1
                            : std::max<UINT>(desc.DepthOrArraySize, 1);
    UINT planes = 1;
    if (ID3D12Device *device = nullptr; SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&device)))) {
        D3D12_FEATURE_DATA_FORMAT_INFO info{desc.Format};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof info)))
            planes = std::max<UINT>(info.PlaneCount, 1);
        device->Release();
    }
    const auto end = [](UINT first, UINT count, UINT limit) {
        return static_cast<UINT>(std::min<std::uint64_t>(std::uint64_t{first} + count, limit));
    };
    const UINT mip_end = end(range.IndexOrFirstMipLevel, range.NumMipLevels, mips);
    const UINT slice_end = end(range.FirstArraySlice, range.NumArraySlices, slices);
    const UINT plane_end = end(range.FirstPlane, range.NumPlanes, planes);
    if (!range.IndexOrFirstMipLevel && mip_end == mips && !range.FirstArraySlice &&
        slice_end == slices && !range.FirstPlane && plane_end == planes)
        return {D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES};
    std::vector<UINT> indices;
    for (UINT plane = range.FirstPlane; plane < plane_end; ++plane)
        for (UINT slice = range.FirstArraySlice; slice < slice_end; ++slice)
            for (UINT mip = range.IndexOrFirstMipLevel; mip < mip_end; ++mip)
                if (const auto sub =
                        host_subresource(resource, mip + (slice + plane * slices) * mips);
                    sub != no_subresource)
                    indices.push_back(sub);
    return indices;
}
void STDMETHODCALLTYPE enhanced_barriers(void *self, UINT32 count,
                                         const D3D12_BARRIER_GROUP *groups) {
    auto *const host = host_of(self);
    ID3D12GraphicsCommandList7 *enhanced = nullptr;
    if (!static_cast<ListProxy *>(self)->legacy_barriers && host_has_enhanced_barriers(host))
        host->QueryInterface(IID_PPV_ARGS(&enhanced));
    std::vector<D3D12_RESOURCE_BARRIER> legacy;
    std::vector<std::pair<ID3D12Resource *, UINT>> discards;
    std::vector<D3D12_GLOBAL_BARRIER> globals;
    std::vector<D3D12_BUFFER_BARRIER> buffers;
    // work before and work after in order, for one resource or for all
    const auto order = [&](ID3D12Resource *resource, D3D12_BARRIER_SYNC sync_before,
                           D3D12_BARRIER_SYNC sync_after, D3D12_BARRIER_ACCESS access_before,
                           D3D12_BARRIER_ACCESS access_after) {
        sync_before &= known_sync;
        sync_after &= known_sync;
        if (sync_before == D3D12_BARRIER_SYNC_NONE || sync_after == D3D12_BARRIER_SYNC_NONE)
            return;
        if (enhanced) {
            const D3D12_GLOBAL_BARRIER known{sync_before, sync_after, access_before & known_access,
                                             access_after & known_access};
            if (resource && resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                buffers.push_back({known.SyncBefore, known.SyncAfter, known.AccessBefore,
                                   known.AccessAfter, resource, 0, UINT64_MAX});
            else
                globals.push_back(known);
            return;
        }
        if (sync_after == D3D12_BARRIER_SYNC_SPLIT)
            return;
        D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
        if (resource && resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            barrier.UAV.pResource = resource;
        legacy.push_back(barrier);
    };
    const bool direct = host->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const auto state = [direct](D3D12_RESOURCE_STATES of) {
        return direct ? of : of & ~D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    };
    const auto texture = [&](const D3D12_TEXTURE_BARRIER &of) {
        constexpr auto undefined = D3D12_BARRIER_LAYOUT_UNDEFINED;
        // with no layout after, what was there is not wanted: the texture stays as it is
        if (of.LayoutAfter == undefined) {
            if (of.LayoutBefore == undefined)
                order(of.pResource, of.SyncBefore, of.SyncAfter, of.AccessBefore, of.AccessAfter);
            return;
        }
        const auto before = state(of.LayoutBefore == undefined
                                      ? tracked_state(of.pResource, D3D12_RESOURCE_STATE_COMMON)
                                      : legacy_state(of.LayoutBefore));
        const auto after = state(legacy_state(of.LayoutAfter));
        const bool begins = of.SyncAfter == D3D12_BARRIER_SYNC_SPLIT;
        constexpr auto discardable = D3D12_RESOURCE_STATE_RENDER_TARGET |
                                     D3D12_RESOURCE_STATE_DEPTH_WRITE |
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const bool discard = !begins && of.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD &&
                             of.LayoutBefore == undefined &&
                             after & (direct ? discardable : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // the same state before and after: only work to order, unordered access with no
        // enhanced barriers
        if (before == after && (enhanced || after == D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            order(of.pResource, of.SyncBefore, of.SyncAfter, of.AccessBefore, of.AccessAfter);
        if (before == after && !discard)
            return;
        const auto subresources = range_subresources(of.pResource, of.Subresources);
        for (const auto subresource : subresources) {
            if (before == after)
                break;
            D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
            barrier.Flags = begins ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                            : of.SyncBefore == D3D12_BARRIER_SYNC_SPLIT
                                ? D3D12_RESOURCE_BARRIER_FLAG_END_ONLY
                                : D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition = {of.pResource, subresource, before, after};
            legacy.push_back(barrier);
        }
        if (!begins)
            remember_state(of.pResource, after);
        if (discard)
            for (const auto subresource : subresources)
                discards.emplace_back(of.pResource, subresource);
    };
    for (UINT32 group = 0; groups && group < count; ++group) {
        const auto &of = groups[group];
        for (UINT32 i = 0; of.pGlobalBarriers && i < of.NumBarriers; ++i)
            if (of.Type == D3D12_BARRIER_TYPE_GLOBAL) {
                const auto &barrier = of.pGlobalBarriers[i];
                order(nullptr, barrier.SyncBefore, barrier.SyncAfter, barrier.AccessBefore,
                      barrier.AccessAfter);
            } else if (of.Type == D3D12_BARRIER_TYPE_TEXTURE && of.pTextureBarriers[i].pResource) {
                texture(of.pTextureBarriers[i]);
            } else if (of.Type == D3D12_BARRIER_TYPE_BUFFER && of.pBufferBarriers[i].pResource) {
                const auto &barrier = of.pBufferBarriers[i];
                order(barrier.pResource, barrier.SyncBefore, barrier.SyncAfter,
                      barrier.AccessBefore, barrier.AccessAfter);
            }
    }
    resource_barrier(self, static_cast<UINT>(legacy.size()), legacy.data());
    for (const auto &[resource, subresource] : discards) {
        D3D12_DISCARD_REGION region{0, nullptr, subresource, 1};
        host->DiscardResource(
            resource, subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? nullptr : &region);
    }
    if (!enhanced)
        return;
    D3D12_BARRIER_GROUP made[2]{{D3D12_BARRIER_TYPE_GLOBAL}, {D3D12_BARRIER_TYPE_BUFFER}};
    made[0].NumBarriers = static_cast<UINT32>(globals.size());
    made[0].pGlobalBarriers = globals.data();
    made[1].NumBarriers = static_cast<UINT32>(buffers.size());
    made[1].pBufferBarriers = buffers.data();
    const auto *const first = globals.empty() ? made + 1 : made;
    if (const auto groups_made = static_cast<UINT32>(!globals.empty() + !buffers.empty()))
        enhanced->Barrier(groups_made, first);
    enhanced->Release();
}
std::mutex staging_mutex;
std::deque<Staging> staging;
std::mutex decoded_feedback_mutex;
std::map<ID3D12Resource *, DecodedFeedback> decoded_feedback; // by map
struct FeedbackScaler {
    bool tried = false;
    ID3D12RootSignature *signature = nullptr;
    ID3D12PipelineState *pipeline = nullptr;
};
std::mutex feedback_scaler_mutex;
FeedbackScaler feedback_scaler;
constexpr char feedback_scale_source[] = R"(
cbuffer Constants : register(b0) { uint word_count; };
RWByteAddressBuffer data : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= word_count) return;
    uint w = data.Load(id.x * 4);
    uint out_w = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        uint b = (w >> (i * 8)) & 0xffu;
        b = (b >= 0x1fu) ? 0xffu : (b << 3);
        out_w |= b << (i * 8);
    }
    data.Store(id.x * 4, out_w);
}
)";
bool make_feedback_scaler(ID3D12Device *device) {
    const std::lock_guard lock(feedback_scaler_mutex);
    if (feedback_scaler.tried)
        return feedback_scaler.pipeline != nullptr;
    feedback_scaler.tried = true;
    using Compile =
        HRESULT(WINAPI *)(const void *, SIZE_T, const char *, const void *, void *, const char *,
                          const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
    const auto library =
        LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile =
        library ? reinterpret_cast<Compile>(GetProcAddress(library, "D3DCompile")) : nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    if (!compile ||
        FAILED(compile(feedback_scale_source, sizeof feedback_scale_source - 1, "feedback_scale",
                       nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
        return false;
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, 1};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC desc{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    using Serialize = HRESULT(WINAPI *)(const D3D12_ROOT_SIGNATURE_DESC *,
                                        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    static const auto serialize = host_d3d12<Serialize>("D3D12SerializeRootSignature");
    ID3DBlob *blob = nullptr;
    if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&feedback_scaler.signature));
    if (blob)
        blob->Release();
    if (feedback_scaler.signature) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
        state.pRootSignature = feedback_scaler.signature;
        state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        device->CreateComputePipelineState(&state, IID_PPV_ARGS(&feedback_scaler.pipeline));
    }
    code->Release();
    return feedback_scaler.pipeline != nullptr;
}
bool copy_feedback_map(void *self, List *host, const D3D12_TEXTURE_COPY_LOCATION *target,
                       const D3D12_TEXTURE_COPY_LOCATION *source) {
    if (!target || !source || !target->pResource || !source->pResource ||
        target->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
        source->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        target->PlacedFootprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
        return false;
    ID3D12Resource2 *map = nullptr;
    if (FAILED(source->pResource->QueryInterface(IID_PPV_ARGS(&map))))
        return false;
    const auto desc = map->GetDesc1();
    map->Release();
    if (desc.Format != DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE)
        return false;
    const auto &region = desc.SamplerFeedbackMipRegion;
    const auto width = std::max<UINT64>(desc.Width / std::max<UINT>(region.Width, 1), 1);
    const auto height = std::max<UINT>(desc.Height / std::max<UINT>(region.Height, 1), 1);
    ID3D12GraphicsCommandList1 *list = nullptr;
    if (FAILED(host->QueryInterface(IID_PPV_ARGS(&list))))
        return false;
    ID3D12Resource *texture = nullptr;
    {
        const std::lock_guard lock(decoded_feedback_mutex);
        auto &decoded = decoded_feedback[source->pResource];
        if (decoded.texture && (decoded.width != width || decoded.height != height)) {
            decoded.texture->Release();
            decoded.texture = nullptr;
        }
        ID3D12Device *device = nullptr;
        if (!decoded.texture && SUCCEEDED(host->GetDevice(IID_PPV_ARGS(&device)))) {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC bytes{};
            bytes.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            bytes.Width = width;
            bytes.Height = height;
            bytes.DepthOrArraySize = desc.DepthOrArraySize;
            bytes.MipLevels = 1;
            bytes.Format = DXGI_FORMAT_R8_UINT;
            bytes.SampleDesc.Count = 1;
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bytes,
                                            D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
                                            IID_PPV_ARGS(&decoded.texture));
            device->Release();
            decoded.width = width;
            decoded.height = height;
        }
        texture = decoded.texture;
    }
    if (!texture) {
        list->Release();
        return false;
    }
    const auto transition = [&](ID3D12Resource *resource, D3D12_RESOURCE_STATES from,
                                D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        host->ResourceBarrier(1, &barrier);
    };
    transition(source->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE,
               D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    list->ResolveSubresourceRegion(texture, ~0u, 0, 0, source->pResource, ~0u, nullptr,
                                   DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
    list->Release();
    transition(source->pResource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(texture, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto placed = *target;
    auto &footprint = placed.PlacedFootprint.Footprint;
    footprint.Format = DXGI_FORMAT_R8_UINT;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex =
        source->SubresourceIndex < desc.DepthOrArraySize ? source->SubresourceIndex : 0;
    const UINT copy_w = static_cast<UINT>(std::min<UINT64>(width, footprint.Width));
    const UINT copy_h = std::min(height, footprint.Height);
    const D3D12_BOX part{0, 0, 0, copy_w, copy_h, 1};
    ID3D12Device *device = nullptr;
    ID3D12Resource *scaled = nullptr;
    const UINT64 copy_bytes = copy_h ? UINT64{copy_h - 1} * footprint.RowPitch + copy_w : UINT64{0};
    const UINT64 aligned_bytes =
        (std::max<UINT64>(UINT64{footprint.RowPitch} * copy_h, 4) + 3) & ~UINT64{3};
    if (copy_bytes && SUCCEEDED(host->GetDevice(IID_PPV_ARGS(&device)))) {
        if (make_feedback_scaler(device)) {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC buf_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                               0,
                                               aligned_bytes,
                                               1,
                                               1,
                                               1,
                                               DXGI_FORMAT_UNKNOWN,
                                               {1, 0},
                                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&scaled));
        }
        if (!scaled)
            device->Release();
    }
    if (scaled) {
        auto staged = placed;
        staged.pResource = scaled;
        staged.PlacedFootprint.Offset = 0;
        host->CopyTextureRegion(&staged, 0, 0, 0, &from, &part);
        transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        transition(scaled, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT word_count = static_cast<UINT>(aligned_bytes / 4);
        const UINT groups = std::max<UINT>((word_count + 63) / 64, 1);
        host->SetPipelineState(feedback_scaler.pipeline);
        host->SetComputeRootSignature(feedback_scaler.signature);
        host->SetComputeRoot32BitConstants(0, 1, &word_count, 0);
        host->SetComputeRootUnorderedAccessView(1, scaled->GetGPUVirtualAddress());
        host->Dispatch(groups, 1, 1);
        ListProxy *proxy = nullptr;
        {
            const std::lock_guard lock(proxy_mutex);
            if (list_proxies.contains(self))
                proxy = static_cast<ListProxy *>(self);
        }
        if (proxy) {
            if (proxy->drawn)
                host->SetPipelineState(proxy->drawn);
            if (proxy->compute_ours_bound)
                host->SetComputeRootSignature(heap_signature(device));
            else if (proxy->compute_root)
                title_compute_back(proxy);
        }
        device->Release();
        transition(scaled, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        host->CopyBufferRegion(target->pResource, target->PlacedFootprint.Offset, scaled, 0,
                               copy_bytes);
        const std::lock_guard lock(staging_mutex);
        staging.push_back({scaled, GetTickCount64()});
        return true;
    }
    host->CopyTextureRegion(&placed, 0, 0, 0, &from, &part);
    transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    return true;
}
bool foreign_footprint(const D3D12_TEXTURE_COPY_LOCATION *footprint,
                       const D3D12_TEXTURE_COPY_LOCATION *texture) {
    if (!footprint || footprint->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
        return false;
    const auto format = footprint->PlacedFootprint.Footprint.Format;
    return host_format(nullptr, format, FormatUse::shader_view) != format ||
           (small_colour(format) && texture && texture->pResource &&
            texture->pResource->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM);
}
void STDMETHODCALLTYPE copy_texture_region(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                           UINT x, UINT y, UINT z,
                                           const D3D12_TEXTURE_COPY_LOCATION *source,
                                           const D3D12_BOX *box) {
    if (foreign_footprint(target, source) || foreign_footprint(source, target))
        return;
    // a texture without its first levels (texture_lod): the host's level of the title's, and
    // no copy into or out of a level it has not
    D3D12_TEXTURE_COPY_LOCATION ends[2];
    for (auto *const end : {&target, &source})
        if (*end && (*end)->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
            dropped_of((*end)->pResource).levels) {
            auto &copy = ends[end == &target ? 0 : 1];
            copy = **end;
            copy.SubresourceIndex = host_subresource(copy.pResource, copy.SubresourceIndex);
            if (copy.SubresourceIndex == no_subresource)
                return;
            *end = &copy;
        }
    auto *const host = host_of(self);
    if (!x && !y && !z && copy_feedback_map(self, host, target, source))
        return;
    ID3D12Device *device = nullptr;
    // the other way, a texture read into a buffer at such an offset: into a buffer of ours
    // at 0, and from there to where the title wants it
    if (target && source && target->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
        target->PlacedFootprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT &&
        target->pResource && !x && !y && !z && SUCCEEDED(host->GetDevice(IID_PPV_ARGS(&device)))) {
        const auto &footprint = target->PlacedFootprint.Footprint;
        const auto offset = target->PlacedFootprint.Offset;
        const auto room = target->pResource->GetDesc().Width;
        const auto rows = footprint.Height; // block formats have fewer; the room caps it
        const auto bytes = std::min<UINT64>(UINT64{footprint.RowPitch} * rows * footprint.Depth,
                                            room > offset ? room - offset : 0);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_BUFFER,
            0,
            std::max<UINT64>(UINT64{footprint.RowPitch} * rows * footprint.Depth, 1),
            1,
            1,
            1,
            DXGI_FORMAT_UNKNOWN,
            {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ID3D12Resource *buffer = nullptr;
        const auto made = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&buffer));
        device->Release();
        if (SUCCEEDED(made) && bytes) {
            auto staged = *target;
            staged.pResource = buffer;
            staged.PlacedFootprint.Offset = 0;
            host->CopyTextureRegion(&staged, 0, 0, 0, source, box);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {buffer, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE};
            host->ResourceBarrier(1, &barrier);
            host->CopyBufferRegion(target->pResource, offset, buffer, 0, bytes);
            const std::lock_guard lock(staging_mutex);
            staging.push_back({buffer, GetTickCount64()});
            return;
        }
        if (buffer)
            buffer->Release();
        device = nullptr;
    }
    if (!source || source->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
        source->PlacedFootprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0 ||
        !source->pResource || FAILED(host->GetDevice(IID_PPV_ARGS(&device)))) {
        host->CopyTextureRegion(target, x, y, z, source, box);
        return;
    }
    const auto &footprint = source->PlacedFootprint.Footprint;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = footprint.Depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                            : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = footprint.Width;
    texture.Height = footprint.Height;
    texture.DepthOrArraySize = static_cast<UINT16>(footprint.Depth);
    texture.MipLevels = 1;
    texture.Format = footprint.Format;
    texture.SampleDesc.Count = 1;
    UINT rows = footprint.Height;
    device->GetCopyableFootprints(&texture, 0, 1, 0, nullptr, &rows, nullptr, nullptr);
    const auto offset = source->PlacedFootprint.Offset;
    const auto available = source->pResource->GetDesc().Width;
    const auto bytes = std::min<UINT64>(UINT64{footprint.RowPitch} * rows * footprint.Depth,
                                        available > offset ? available - offset : 0);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                   0,
                                   std::max<UINT64>(bytes, 1),
                                   1,
                                   1,
                                   1,
                                   DXGI_FORMAT_UNKNOWN,
                                   {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource *buffer = nullptr;
    const auto made = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      IID_PPV_ARGS(&buffer));
    device->Release();
    if (FAILED(made) || !bytes) {
        std::fprintf(stderr,
                     "[Runtime] CopyTextureRegion from offset %llu of a buffer of %llu bytes, "
                     "%ux%ux%u format %d pitch %u: no way round the offset (0x%08lx)\n",
                     offset, available, footprint.Width, footprint.Height, footprint.Depth,
                     footprint.Format, footprint.RowPitch, static_cast<unsigned long>(made));
        host->CopyTextureRegion(target, x, y, z, source, box);
        return;
    }
    host->CopyBufferRegion(buffer, 0, source->pResource, offset, bytes);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {buffer, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    host->ResourceBarrier(1, &barrier);
    auto staged = *source;
    staged.pResource = buffer;
    staged.PlacedFootprint.Offset = 0;
    host->CopyTextureRegion(target, x, y, z, &staged, box);
    const std::lock_guard lock(staging_mutex);
    const auto now = GetTickCount64();
    staging.push_back({buffer, now});
    while (!staging.empty() && now - staging.front().made > 20000) {
        staging.front().buffer->Release();
        staging.pop_front();
    }
}
void STDMETHODCALLTYPE copy_texture_region_x(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                             UINT x, UINT y, UINT z,
                                             const D3D12_TEXTURE_COPY_LOCATION *source,
                                             const D3D12_BOX *box, UINT) {
    copy_texture_region(self, target, x, y, z, source, box);
}
void STDMETHODCALLTYPE execute_bundle(void *self, ID3D12GraphicsCommandList *bundle) {
    host_of(self)->ExecuteBundle(static_cast<List *>(host_list(bundle)));
    // the bundle's work on memory, there in the list
    {
        const std::lock_guard lock(proxy_mutex);
        if (!list_proxies.contains(bundle))
            return;
    }
    auto &into = static_cast<ListProxy *>(self)->on_memory;
    const auto &from = static_cast<ListProxy *>(static_cast<void *>(bundle))->on_memory;
    into.insert(into.end(), from.begin(), from.end());
}
void trace_handle(const char *method, Handle handle) {
    static const bool tracing = std::getenv("XV_D3D_TRACE") != nullptr;
    static std::atomic<int> calls{0};
    if (tracing && calls++ < 24) {
        std::fprintf(stderr, "[Runtime] Direct3D 12 %s(%llx -> %llx)\n", method,
                     static_cast<unsigned long long>(handle.ptr),
                     static_cast<unsigned long long>(host_handle(handle).ptr));
        std::fflush(stderr);
    }
}
void STDMETHODCALLTYPE set_descriptor_heaps(void *self, UINT count,
                                            ID3D12DescriptorHeap *const *heaps) {
    auto *const list = static_cast<ListProxy *>(self);
    ID3D12DescriptorHeap *host[2]{};
    list->heaps[0] = list->heaps[1] = nullptr;
    for (UINT i = 0; i < count && i < 2; ++i) {
        host[i] = host_heap(heaps[i]);
        list->heaps[host[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER] = host[i];
    }
    host_of(self)->SetDescriptorHeaps(std::min(count, 2u), host);
}
void bind_heap_of(void *self, std::uint64_t handle) {
    void *owner = nullptr;
    bool samplers = false;
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *heap = shadow_heap(handle);
        if (!heap || !heap->shader_visible)
            return;
        owner = heap->owner;
        samplers = heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    }
    auto *const list = static_cast<ListProxy *>(self);
    auto *const host = host_heap(owner);
    if (list->heaps[samplers] == host)
        return;
    list->heaps[samplers] = host;
    ID3D12DescriptorHeap *bound[2]{};
    UINT count = 0;
    for (auto *heap : list->heaps)
        if (heap)
            bound[count++] = heap;
    host_of(self)->SetDescriptorHeaps(count, bound);
}
struct RetiredHostList {
    ID3D12Device *device = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12GraphicsCommandList *host = nullptr;
    ID3D12CommandAllocator *allocator = nullptr;
    ID3D12Fence *fence = nullptr;
    UINT64 value = 0;
};
std::mutex retired_list_mutex;
std::vector<RetiredHostList> retired_host_lists;

HRESULT swap_inflight_host_list(ListProxy *list, ID3D12CommandAllocator *allocator,
                                ID3D12PipelineState *state, bool retire_current = true) {
    ID3D12Device *device = nullptr;
    if (FAILED(list->host->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        const AsHostObject host_allocator(allocator);
        return list->host->Reset(allocator, state);
    }
    const auto htype = list->host->GetType();
    ID3D12GraphicsCommandList *reused = nullptr;
    ID3D12CommandAllocator *reused_alloc = nullptr;
    {
        const std::lock_guard lock(retired_list_mutex);
        for (auto it = retired_host_lists.begin(); it != retired_host_lists.end(); ++it) {
            if (it->device == device && it->type == htype && it->allocator &&
                (!it->fence || it->fence->GetCompletedValue() >= it->value)) {
                reused = it->host;
                reused_alloc = it->allocator;
                if (it->fence)
                    it->fence->Release();
                retired_host_lists.erase(it);
                break;
            }
        }
        if (retire_current) {
            retired_host_lists.push_back({device, htype, list->host, list->private_allocator,
                                          list->inflight_fence, list->inflight_value});
            list->private_allocator = nullptr;
            list->inflight_fence = nullptr;
            list->inflight_value = 0;
        }
    }
    HRESULT hr = E_FAIL;
    if (reused && reused_alloc) {
        reused_alloc->Reset();
        hr = reused->Reset(reused_alloc, state);
        if (SUCCEEDED(hr)) {
            if (!retire_current) {
                if (list->private_allocator)
                    list->private_allocator->Release();
                list->host->Release();
            }
            list->host = reused;
            list->private_allocator = reused_alloc;
            device->Release();
            return hr;
        }
        reused->Release();
        reused_alloc->Release();
    }
    ID3D12CommandAllocator *new_alloc = nullptr;
    ID3D12GraphicsCommandList *created = nullptr;
    hr = device->CreateCommandAllocator(htype, IID_PPV_ARGS(&new_alloc));
    if (SUCCEEDED(hr))
        hr = device->CreateCommandList(0, htype, new_alloc, state, IID_PPV_ARGS(&created));
    device->Release();
    if (SUCCEEDED(hr) && new_alloc && created) {
        if (!retire_current) {
            if (list->private_allocator)
                list->private_allocator->Release();
            list->host->Release();
        }
        list->private_allocator = new_alloc;
        list->host = created;
        return hr;
    }
    if (new_alloc)
        new_alloc->Release();
    if (created)
        created->Release();
    return hr;
}

HRESULT STDMETHODCALLTYPE reset_list(void *self, ID3D12CommandAllocator *allocator,
                                     ID3D12PipelineState *state) {
    auto *const list = static_cast<ListProxy *>(self);
    list->heaps[0] = list->heaps[1] = nullptr;
    list->topology = 0;
    list->indices = {};
    list->title_index_address = 0;
    list->no_pipeline = state && !(state = list_pipeline(state));
    list->pipeline = list->drawn = state;
    list->target_samples = 0;
    list->heap_uses = state ? heap_uses(state) : nullptr;
    list->graphics_arguments.clear();
    list->compute_arguments.clear();
    list->ours_bound = false;
    list->compute_ours_bound = false;
    list->waits_memory = false;
    list->memory_waits.clear();
    list->memory_writes.clear();
    list->broken = false;
    list->on_memory.clear();
    list->clamp_ring_used = false;
    if (dred_marks()) {
        const std::lock_guard lock(proxy_mutex);
        list->marks.emplace_back();
        if (list->marks.size() > 8)
            list->marks.pop_front();
    }
    const bool still_inflight =
        list->inflight_fence && list->inflight_fence->GetCompletedValue() < list->inflight_value;
    HRESULT result = E_FAIL;
    if (still_inflight) {
        result = swap_inflight_host_list(list, allocator, state, true);
    } else if (list->private_allocator) {
        list->private_allocator->Reset();
        result = host_of(self)->Reset(list->private_allocator, state);
        if (FAILED(result))
            result = swap_inflight_host_list(list, allocator, state, false);
    } else {
        {
            const AsHostObject host_allocator(allocator);
            result = host_of(self)->Reset(allocator, state);
        }
        if (FAILED(result))
            result = swap_inflight_host_list(list, allocator, state, false);
    }
    if (static std::atomic<int> shown{0};
        std::getenv("XV_D3D_LOST") && (FAILED(result) || shown < 80) && shown++ < 200) {
        std::fprintf(stderr, "[Lost] thread %lu list %p reset (allocator %p, state %p): 0x%08lx%c",
                     GetCurrentThreadId(), self, static_cast<void *>(allocator),
                     static_cast<void *>(state), static_cast<unsigned long>(result), 10);
        std::fflush(stderr);
    }
    return result;
}
UINT visible_slot(ListProxy *list, const ShadowHeap &heap, std::uint64_t index, UINT span) {
    auto *const twin = heap.twin.get();
    span = std::max(span, 1u);
    if (!twin || !twin->ring_count || index + span <= twin->limit || index >= twin->count)
        return static_cast<UINT>(std::min<std::uint64_t>(index, heap.host_count - 1));
    span =
        static_cast<UINT>(std::min<std::uint64_t>({span, twin->ring_count, twin->count - index}));
    UINT start = twin->ring_next.load(std::memory_order_relaxed), next;
    do {
        next = start + span <= twin->ring_count ? start : 0;
    } while (!twin->ring_next.compare_exchange_weak(start, next + span, std::memory_order_relaxed));
    const auto slot = twin->ring_first + next;
    list->on_memory.push_back([shared = heap.twin, slot, index, span] {
        using Copy =
            void(STDMETHODCALLTYPE *)(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                      D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
        original<Copy>(shared->device,
                       24)(shared->device, span, {shared->visible.ptr + slot * shared->step},
                           {shared->start.ptr + index * shared->step}, shared->type);
    });
    return slot;
}
D3D12_GPU_DESCRIPTOR_HANDLE host_gpu(ListProxy *list, D3D12_GPU_DESCRIPTOR_HANDLE handle,
                                     UINT span) {
    ShadowHeap heap{};
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *const found = shadow_heap(handle.ptr);
        if (!found || !found->shader_visible)
            return handle;
        heap = *found;
    }
    return {heap.gpu +
            std::uint64_t{visible_slot(list, heap, (handle.ptr - heap.base) / heap.stride, span)} *
                heap.host_stride};
}
UINT table_span(const void *signature, UINT parameter) {
    const std::lock_guard lock(signature_mutex);
    const auto found = tables_of.find(signature);
    if (found == tables_of.end() || parameter >= found->second.size())
        return 1;
    UINT span = 1;
    for (const auto &range : found->second[parameter])
        span = std::max(span, range.offset + range.count);
    return span;
}
std::mutex default_heap_mutex;
ID3D12DescriptorHeap *default_heaps[2]{};
void note_default_visible_heap(ID3D12DescriptorHeap *host_heap, D3D12_DESCRIPTOR_HEAP_TYPE type,
                               bool removing) {
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        return;
    const std::size_t idx = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0;
    const std::lock_guard lock(default_heap_mutex);
    if (removing) {
        if (default_heaps[idx] == host_heap)
            default_heaps[idx] = nullptr;
    } else if (host_heap) {
        default_heaps[idx] = host_heap;
    }
}
ID3D12DescriptorHeap *default_visible_heap(D3D12_DESCRIPTOR_HEAP_TYPE type) {
    const std::size_t idx = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0;
    const std::lock_guard lock(default_heap_mutex);
    return default_heaps[idx];
}
void ensure_default_heaps_bound(ListProxy *list) {
    if (!list || !list->host || (list->heaps[0] && list->heaps[1]))
        return;
    bool changed = false;
    if (!list->heaps[0]) {
        if (auto *h0 = default_visible_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
            list->heaps[0] = h0;
            changed = true;
        }
    }
    if (!list->heaps[1]) {
        if (auto *h1 = default_visible_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
            list->heaps[1] = h1;
            changed = true;
        }
    }
    if (!changed)
        return;
    ID3D12DescriptorHeap *bound[2]{};
    UINT count = 0;
    for (auto *h : list->heaps)
        if (h)
            bound[count++] = h;
    if (count)
        list->host->SetDescriptorHeaps(count, bound);
}

void STDMETHODCALLTYPE set_compute_root_signature(void *self, ID3D12RootSignature *signature) {
    auto *const list = static_cast<ListProxy *>(self);
    list->compute_root = signature;
    list->compute_arguments.clear();
    list->compute_ours_bound = false;
    if (signature) {
        ensure_default_heaps_bound(list);
        host_of(self)->SetComputeRootSignature(signature);
    }
}
void STDMETHODCALLTYPE set_graphics_root_signature(void *self, ID3D12RootSignature *signature) {
    auto *const list = static_cast<ListProxy *>(self);
    list->graphics_root = signature;
    list->graphics_arguments.clear();
    list->ours_bound = false;
    if (signature) {
        ensure_default_heaps_bound(list);
        host_of(self)->SetGraphicsRootSignature(signature);
    }
}
void STDMETHODCALLTYPE set_compute_root_table(void *self, UINT parameter,
                                              D3D12_GPU_DESCRIPTOR_HANDLE table) {
    auto *const list = static_cast<ListProxy *>(self);
    list->argument(parameter, true) = {1, table.ptr, {}};
    decode_table(list->compute_root, parameter, table.ptr);
    bind_heap_of(self, table.ptr);
    bool visible = false;
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *const heap = shadow_heap(table.ptr);
        visible = heap && heap->shader_visible;
    }
    // a handle in no heap shaders see is no handle of the host's: its driver faults on it
    if (!visible) {
        if (static std::atomic<bool> told{false}; !told.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] a compute table at %llx, in no heap shaders see, set from "
                         "%s, is left out\n",
                         static_cast<unsigned long long>(table.ptr),
                         detail::guest_location(_ReturnAddress()).c_str());
            std::fflush(stderr);
        }
        return;
    }
    if (!table_parameter(list->compute_root, parameter)) {
        if (static std::atomic<bool> told{false}; !told.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] a compute table for parameter %u of a root signature that has "
                         "no table there, set from %s, is left out\n",
                         parameter, detail::guest_location(_ReturnAddress()).c_str());
            std::fflush(stderr);
        }
        return;
    }
    if (!list->compute_ours_bound)
        if (!host_set_table(host_of(self), parameter,
                            host_gpu(list, table, table_span(list->compute_root, parameter)))) {
            if (static std::atomic<bool> told{false}; !told.exchange(true)) {
                std::fprintf(stderr,
                             "[Runtime] the host's driver faults on a compute table set from %s "
                             "(parameter %u of root signature %p, table %llx, pipeline %p): its "
                             "list is not executed\n",
                             detail::guest_location(_ReturnAddress()).c_str(), parameter,
                             list->compute_root, static_cast<unsigned long long>(table.ptr),
                             static_cast<void *>(list->pipeline));
                std::fflush(stderr);
            }
            list->no_pipeline = true;
            list->broken = true;
        }
}
void STDMETHODCALLTYPE set_graphics_root_table(void *self, UINT parameter,
                                               D3D12_GPU_DESCRIPTOR_HANDLE table) {
    auto *const list = static_cast<ListProxy *>(self);
    list->argument(parameter) = {1, table.ptr, {}};
    decode_table(list->graphics_root, parameter, table.ptr);
    bind_heap_of(self, table.ptr);
    if (!list->ours_bound && list->graphics_root && table_parameter(list->graphics_root, parameter))
        host_of(self)->SetGraphicsRootDescriptorTable(
            parameter, host_gpu(list, table, table_span(list->graphics_root, parameter)));
}
void keep_constants(ListProxy *list, bool compute, UINT parameter, UINT count, const void *data,
                    UINT offset) {
    auto &argument = list->argument(parameter, compute);
    argument.kind = 5;
    if (data && offset + count <= 256) {
        if (argument.words.size() < offset + count)
            argument.words.resize(offset + count);
        std::memcpy(argument.words.data() + offset, data, 4 * std::size_t{count});
    }
}
void host_constants(ListProxy *list, bool compute, UINT parameter, UINT count, const void *data,
                    UINT offset, void *from) {
    auto *const root = compute ? list->compute_root : list->graphics_root;
    if (!root)
        return;
    const auto room = constants_room(root, parameter, offset, count);
    if (room < count)
        if (static std::atomic<int> told{0}; told++ < 4) {
            std::fprintf(stderr,
                         "[Runtime] %u root constants from %u for %s parameter %u, which has room "
                         "for %u of them, from %s: the rest are left out\n",
                         count, offset, compute ? "compute" : "graphics", parameter, room,
                         detail::guest_location(from).c_str());
            std::fflush(stderr);
        }
    if (!room)
        return;
    if (compute)
        list->host->SetComputeRoot32BitConstants(parameter, room, data, offset);
    else
        list->host->SetGraphicsRoot32BitConstants(parameter, room, data, offset);
}
void STDMETHODCALLTYPE set_graphics_root_constant(void *self, UINT parameter, UINT value,
                                                  UINT offset) {
    auto *const list = static_cast<ListProxy *>(self);
    keep_constants(list, false, parameter, 1, &value, offset);
    if (!list->ours_bound)
        host_constants(list, false, parameter, 1, &value, offset, _ReturnAddress());
}
void STDMETHODCALLTYPE set_graphics_root_constants(void *self, UINT parameter, UINT count,
                                                   const void *data, UINT offset) {
    auto *const list = static_cast<ListProxy *>(self);
    keep_constants(list, false, parameter, count, data, offset);
    if (!list->ours_bound)
        host_constants(list, false, parameter, count, data, offset, _ReturnAddress());
}
void STDMETHODCALLTYPE set_compute_root_constant(void *self, UINT parameter, UINT value,
                                                 UINT offset) {
    auto *const list = static_cast<ListProxy *>(self);
    keep_constants(list, true, parameter, 1, &value, offset);
    if (!list->compute_ours_bound)
        host_constants(list, true, parameter, 1, &value, offset, _ReturnAddress());
}
void STDMETHODCALLTYPE set_compute_root_constants(void *self, UINT parameter, UINT count,
                                                  const void *data, UINT offset) {
    auto *const list = static_cast<ListProxy *>(self);
    keep_constants(list, true, parameter, count, data, offset);
    if (!list->compute_ours_bound)
        host_constants(list, true, parameter, count, data, offset, _ReturnAddress());
}
template <class View>
void fill_user(ListProxy *list, const HeapUses::Stage &stage,
               const std::vector<ListProxy::RootArgument> &arguments, std::uint32_t first,
               std::uint32_t (&user)[24], std::uint32_t (&bounds)[2], View view) {
    std::uintptr_t tables[24]{};
    ShadowHeap heaps[24]{};
    std::memset(user, 0, sizeof user);
    bounds[0] = bounds[1] = 0;
    for (const auto &entry : stage.entries) {
        const auto at = entry.reg - first;
        const auto *const argument =
            entry.slot < arguments.size() ? &arguments[entry.slot] : nullptr;
        if (entry.reg < first || at >= 24 || !argument)
            continue;
        if (entry.kind == 1 && argument->kind == 1) {
            {
                const std::lock_guard lock(shadow_mutex);
                if (const auto *const in = shadow_heap(argument->value); in && in->shader_visible) {
                    heaps[at] = *in;
                    tables[at] = argument->value;
                }
            }
            // the table's first descriptor in the host's heap, for as many as the shader reads
            if (tables[at]) {
                const void *const root = first == 0 ? list->compute_root : list->graphics_root;
                UINT span = std::max(1u, table_span(root, entry.slot));
                for (const auto &use : stage.uses)
                    if (use.reg == entry.reg)
                        span = std::max(span, use.place + 1);
                user[at] = visible_slot(list, heaps[at],
                                        (tables[at] - heaps[at].base) / heaps[at].stride, span);
            }
        } else if (entry.kind == 5 && argument->kind == 5) {
            for (UINT n = 0; n < entry.count && at + n < 24; ++n)
                if (n < argument->words.size())
                    user[at + n] = argument->words[n];
        } else if (entry.kind == 2 && argument->kind == 3) {
            bounds[0] = root_view_limit(argument->value);
            view(2, root_address(argument->value));
        } else if (entry.kind == 2 && argument->kind == 2) {
            view(3, root_constants(argument->value));
        } else if (entry.kind == 2 && argument->kind == 4) {
            bounds[1] = root_view_limit(argument->value);
            view(4, root_uav_address(argument->value));
        }
    }
    for (const auto &use : stage.uses)
        if (const auto at = use.reg - first; use.reg >= first && at < 24 && tables[at]) {
            const auto where = tables[at] + std::uintptr_t{use.place} * heaps[at].stride;
            if (where + heaps[at].stride > heaps[at].end)
                continue;
            // a view of the title's memory is of that memory as it is now
            std::uint64_t words[2];
            std::memcpy(words, reinterpret_cast<const void *>(where), sizeof words);
            if (words[0] == host_mark)
                refresh_memory_view(words[1]);
            decode_as(heaps[at], where, use.type);
            if (use.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && use.stride > 0)
                structured_view(heaps[at].device, host_slot(heaps[at], where).ptr,
                                std::max<std::uint32_t>(use.stride, 16u));
            else if (use.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
                structured_uav_view(heaps[at].device, host_slot(heaps[at], where).ptr,
                                    std::max<std::uint32_t>(use.stride, 16u));
        }
    if (!stage.samplers.empty()) {
        ShadowHeap samplers{};
        {
            const std::lock_guard lock(shadow_mutex);
            for (const auto &[base, heap] : shadow_heaps)
                if (heap.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && heap.shader_visible)
                    samplers = heap;
        }
        for (const auto in : stage.samplers)
            if (const auto at = in - first; in >= first && at < 24 && samplers.base) {
                const auto where = samplers.base + std::uintptr_t{user[at]} * samplers.stride;
                if (where + samplers.stride <= samplers.end)
                    decode_as(samplers, where, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER);
            }
    }
}
void title_compute_back(ListProxy *list) {
    list->compute_ours_bound = false;
    list->host->SetComputeRootSignature(const_cast<ID3D12RootSignature *>(
        static_cast<const ID3D12RootSignature *>(list->compute_root)));
    const auto arguments = list->compute_arguments;
    for (UINT parameter = 0; parameter < arguments.size(); ++parameter) {
        const auto &argument = arguments[parameter];
        if (argument.kind == 1)
            set_compute_root_table(list, parameter, {argument.value});
        else if (argument.kind == 2)
            set_compute_root_cbv(list, parameter, argument.value);
        else if (argument.kind == 3)
            set_compute_root_srv(list, parameter, argument.value);
        else if (argument.kind == 4)
            set_compute_root_uav(list, parameter, argument.value);
        else if (argument.kind == 5 && !argument.words.empty())
            host_constants(list, true, parameter, static_cast<UINT>(argument.words.size()),
                           argument.words.data(), 0, _ReturnAddress());
    }
}
void prepare_dispatch(ListProxy *list) {
    const CopyingFor copying(list);
    const bool ours = list->heap_uses && list->heap_uses->compute;
    if (!ours) {
        if (list->compute_ours_bound)
            title_compute_back(list);
        return;
    }
    auto *const signature = heap_signature(d3d12_device.load());
    if (!signature)
        return;
    if (!list->compute_ours_bound) {
        list->host->SetComputeRootSignature(signature);
        list->compute_ours_bound = true;
    }
    std::uint32_t user[24], bounds[2];
    fill_user(list, list->heap_uses->stages[0], list->compute_arguments, 0, user, bounds,
              [&](UINT parameter, std::uint64_t address) {
                  if (parameter == 2)
                      list->host->SetComputeRootShaderResourceView(parameter, address);
                  else if (parameter == 3)
                      list->host->SetComputeRootConstantBufferView(parameter, address);
                  else
                      list->host->SetComputeRootUnorderedAccessView(parameter, address);
              });
    list->host->SetComputeRoot32BitConstants(0, 24, user, 0);
    list->host->SetComputeRoot32BitConstants(5, 2, bounds, 0);
}
void prepare_draw(ListProxy *list) {
    const CopyingFor copying(list);
    if (!list->heap_uses || list->heap_uses->compute) {
        if (!list->ours_bound)
            return;
        list->ours_bound = false;
        list->host->SetGraphicsRootSignature(const_cast<ID3D12RootSignature *>(
            static_cast<const ID3D12RootSignature *>(list->graphics_root)));
        const auto arguments = list->graphics_arguments;
        for (UINT parameter = 0; parameter < arguments.size(); ++parameter) {
            const auto &argument = arguments[parameter];
            if (argument.kind == 1)
                set_graphics_root_table(list, parameter, {argument.value});
            else if (argument.kind == 2)
                set_graphics_root_cbv(list, parameter, argument.value);
            else if (argument.kind == 3)
                set_graphics_root_srv(list, parameter, argument.value);
            else if (argument.kind == 4)
                set_graphics_root_uav(list, parameter, argument.value);
            else if (argument.kind == 5 && !argument.words.empty())
                host_constants(list, false, parameter, static_cast<UINT>(argument.words.size()),
                               argument.words.data(), 0, _ReturnAddress());
        }
        return;
    }
    auto *const ours = heap_signature(d3d12_device.load());
    if (!ours)
        return;
    if (!list->ours_bound) {
        list->host->SetGraphicsRootSignature(ours);
        list->ours_bound = true;
    }
    // the user registers from s8 on: a table's first descriptor, constants as they are
    std::uint32_t user[24]{}, bounds[2]{}, both[2]{};
    const auto &arguments = list->graphics_arguments;
    for (UINT index = 0; index < 2; ++index) {
        fill_user(list, list->heap_uses->stages[index], arguments, 8, user, bounds,
                  [&](UINT parameter, std::uint64_t address) {
                      if (parameter == 2)
                          list->host->SetGraphicsRootShaderResourceView(parameter, address);
                      else if (parameter == 3)
                          list->host->SetGraphicsRootConstantBufferView(parameter, address);
                      else
                          list->host->SetGraphicsRootUnorderedAccessView(parameter, address);
                  });
        list->host->SetGraphicsRoot32BitConstants(index, 24, user, 0);
        // the stages share the root views
        both[0] = std::max(both[0], bounds[0]), both[1] = std::max(both[1], bounds[1]);
    }
    list->host->SetGraphicsRoot32BitConstants(5, 2, both, 0);
    // XV_D3D_LOST: what the first of these draws are given
    if (static std::atomic<int> shown{0};
        std::getenv("XV_D3D_LOST") && (shown++ < 24 || lost_again)) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC made{};
        {
            const std::lock_guard lock(kept_mutex);
            if (const auto kept = kept_pipelines.find(list->pipeline); kept != kept_pipelines.end())
                made = kept->second.desc;
        }
        D3D12_RESOURCE_DESC target{};
        if (list->target)
            target = list->target->GetDesc();
        std::string text;
        for (std::size_t p = 0; p < arguments.size(); ++p) {
            char one[64];
            std::snprintf(one, sizeof one, " %zu:%d/%llx", p, arguments[p].kind,
                          arguments[p].kind == 5 && !arguments[p].words.empty()
                              ? static_cast<unsigned long long>(arguments[p].words[0])
                              : static_cast<unsigned long long>(arguments[p].value));
            text += one;
        }
        std::fprintf(stderr,
                     "[Lost] a draw with the title's programs: pipeline %p, %u targets of format "
                     "%d, depth %d, %u inputs; bound target %llux%u format %d; topology %u; "
                     "registers %x %x %x %x %x %x; %zu parameters, arguments%s; shaders %s%c",
                     static_cast<void *>(list->pipeline), made.NumRenderTargets, made.RTVFormats[0],
                     made.DSVFormat, made.InputLayout.NumElements, target.Width, target.Height,
                     target.Format, list->topology, user[0], user[1], user[2], user[3], user[4],
                     user[5], list->heap_uses->stages[1].entries.size(), text.c_str(),
                     list->heap_uses->made.c_str(), 10);
        {
            float first[18]{};
            MEMORY_BASIC_INFORMATION info{};
            const auto at = list->vertices.BufferLocation;
            const bool memory =
                at && VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info) &&
                info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
            if (memory)
                std::memcpy(first, reinterpret_cast<const void *>(at), sizeof first);
            std::fprintf(stderr,
                         "[Lost]   vertices set %u times on this list; stream 0 at %llx, %u bytes, "
                         "stride %u, %s: %g %g %g %g %g %g %g %g; then %g %g; %g %g %g; %g %g%c",
                         list->vertex_calls, static_cast<unsigned long long>(at),
                         list->vertices.SizeInBytes, list->vertices.StrideInBytes,
                         memory ? "memory" : "not memory here", first[0], first[1], first[2],
                         first[3], first[4], first[5], first[6], first[7], first[10], first[11],
                         first[12], first[13], first[14], first[16], first[17], 10);
        }
        // what each stage reads, by the table its register has
        for (UINT index = 0; index < 2; ++index) {
            const auto &stage = list->heap_uses->stages[index];
            for (const auto &entry : stage.entries) {
                const auto *const argument =
                    entry.slot < arguments.size() ? &arguments[entry.slot] : nullptr;
                std::fprintf(stderr,
                             "[Lost]   %s s%u: kind %d x%u of parameter %u, given %d/%llx%c",
                             index ? "pixel" : "vertex", entry.reg, entry.kind, entry.count,
                             entry.slot, argument ? argument->kind : 0,
                             static_cast<unsigned long long>(argument ? argument->value : 0), 10);
            }
            for (const auto &use : stage.uses) {
                std::uintptr_t table = 0;
                ShadowHeap heap{};
                for (const auto &entry : stage.entries)
                    if (entry.kind == 1 && entry.reg == use.reg && entry.slot < arguments.size() &&
                        arguments[entry.slot].kind == 1) {
                        const std::lock_guard lock(shadow_mutex);
                        if (const auto *const in = shadow_heap(arguments[entry.slot].value)) {
                            heap = *in;
                            table = arguments[entry.slot].value;
                        }
                    }
                if (!table)
                    continue;
                std::uint64_t words[4]{};
                std::memcpy(
                    words,
                    reinterpret_cast<const void *>(table + std::uintptr_t{use.place} * heap.stride),
                    std::min<std::size_t>(sizeof words, heap.stride));
                ID3D12Resource *resource = nullptr;
                std::uint64_t offset = 0, room = 0;
                const bool marked = words[0] == host_mark;
                const bool buffer =
                    !marked && buffer_at(descriptor_address(words[0]), resource, offset, room);
                std::fprintf(
                    stderr,
                    "[Lost]   %s s%u place %u type %d (heap slot %llu): %016llx %016llx "
                    "%016llx %016llx, %s%c",
                    index ? "pixel" : "vertex", use.reg, use.place, use.type,
                    static_cast<unsigned long long>((table - heap.base) / heap.stride + use.place),
                    static_cast<unsigned long long>(words[0]),
                    static_cast<unsigned long long>(words[1]),
                    static_cast<unsigned long long>(words[2]),
                    static_cast<unsigned long long>(words[3]),
                    marked   ? "the host's"
                    : buffer ? "the title's, of a buffer known here"
                             : "the title's, of NO buffer known here",
                    10);
                // the memory a view of the title's memory is of, as it is now
                MemoryView view;
                bool kept = false;
                {
                    const std::lock_guard lock(memory_view_mutex);
                    if (const auto found = lost_views.find(words[1]);
                        marked && found != lost_views.end())
                        std::fprintf(stderr, "[Lost]     %s%c", found->second.c_str(), 10);
                    if (const auto found = memory_views.find(words[1]);
                        marked && found != memory_views.end()) {
                        view = found->second;
                        kept = true;
                    }
                }
                if (kept) {
                    std::uint64_t address = view.buffer.BufferLocation;
                    if (!view.constants)
                        std::memcpy(&address,
                                    view.resource + sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC),
                                    sizeof address);
                    else if (view.buffer.SizeInBytes >= 0x1a0)
                        address += 0x160;
                    float first[16]{};
                    MEMORY_BASIC_INFORMATION info{};
                    if (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
                        info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                        std::memcpy(first, reinterpret_cast<const void *>(address), sizeof first);
                    std::fprintf(stderr,
                                 "[Lost]     of memory at %llx (%s): %g %g %g %g | %g %g %g %g | "
                                 "%g %g %g %g | %g %g %g %g%c",
                                 static_cast<unsigned long long>(address),
                                 view.constants ? "constants" : "a buffer", first[0], first[1],
                                 first[2], first[3], first[4], first[5], first[6], first[7],
                                 first[8], first[9], first[10], first[11], first[12], first[13],
                                 first[14], first[15], 10);
                }
            }
        }
        std::fflush(stderr);
    }
}
std::mutex draw_mutex;
std::map<ID3D12Resource *, std::uint64_t> draws_into;
void capture_call(void *self, const char *method, UINT count, UINT instances, UINT first,
                  INT base) {
    if (!capturing())
        return;
    const auto *const list = static_cast<ListProxy *>(self);
    std::fprintf(
        stderr,
        "[Capture] %s %u x%u from %u base %d, topology %u, pipeline %p%s, target %p, "
        "vertices %llx (%u bytes, stride %u), indices %llx (%u bytes, format %d)\n",
        method, count, instances, first, base, list->topology, static_cast<void *>(list->pipeline),
        list->heap_uses ? " (heaps)" : "", static_cast<void *>(list->target),
        static_cast<unsigned long long>(list->vertices.BufferLocation), list->vertices.SizeInBytes,
        list->vertices.StrideInBytes, static_cast<unsigned long long>(list->indices.BufferLocation),
        list->indices.SizeInBytes, list->indices.Format);
}
void count_draw(void *self) {
    capture_draw(static_cast<ListProxy *>(self)->target);
    static const bool probing = std::getenv("XV_D3D_PROBE") != nullptr;
    if (!probing)
        return;
    const std::lock_guard lock(draw_mutex);
    ++draws_into[static_cast<ListProxy *>(self)->target];
}
void STDMETHODCALLTYPE set_topology(void *self, UINT topology) {
    static_cast<ListProxy *>(self)->topology = topology;
    host_of(self)->IASetPrimitiveTopology(topology == rectangle_list || topology == quad_list
                                              ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
                                              : static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology));
}
D3D12_INDEX_BUFFER_VIEW quad_indices(UINT quads) {
    static std::mutex mutex;
    static ID3D12Resource *buffer = nullptr;
    static UINT capacity = 0;
    const std::lock_guard lock(mutex);
    auto *const device = d3d12_device.load();
    if (quads > capacity && device) {
        const UINT wanted = std::max(quads, std::max(capacity * 2, 4096u));
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                       0,
                                       std::uint64_t{wanted} * 6 * sizeof(std::uint32_t),
                                       1,
                                       1,
                                       1,
                                       DXGI_FORMAT_UNKNOWN,
                                       {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        ID3D12Resource *larger = nullptr;
        void *mapped = nullptr;
        if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&larger))) &&
            SUCCEEDED(larger->Map(0, nullptr, &mapped))) {
            auto *const index = static_cast<std::uint32_t *>(mapped);
            constexpr UINT corners[] = {0, 1, 2, 0, 2, 3};
            for (UINT quad = 0; quad < wanted; ++quad)
                for (UINT corner = 0; corner < 6; ++corner)
                    index[quad * 6 + corner] = quad * 4 + corners[corner];
            larger->Unmap(0, nullptr);
            buffer = larger;
            capacity = wanted;
        }
    }
    if (!buffer || quads > capacity)
        return {};
    return {buffer->GetGPUVirtualAddress(), quads * 6 * static_cast<UINT>(sizeof(std::uint32_t)),
            DXGI_FORMAT_R32_UINT};
}
bool host_set_pipeline(ID3D12GraphicsCommandList *list, ID3D12PipelineState *state) {
    XV_TRY {
        list->SetPipelineState(state);
        return true;
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool host_set_table(ID3D12GraphicsCommandList *list, UINT parameter,
                    D3D12_GPU_DESCRIPTOR_HANDLE table) {
    XV_TRY {
        list->SetComputeRootDescriptorTable(parameter, table);
        return true;
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void STDMETHODCALLTYPE set_pipeline_state(void *self, ID3D12PipelineState *state) {
    auto *const list = static_cast<ListProxy *>(self);
    list->no_pipeline = state && !(state = list_pipeline(state));
    list->pipeline = state;
    list->heap_uses = state ? heap_uses(state) : nullptr;
    mark_pipeline(list, state);
    list->drawn = pipeline_for_samples(state, list->target_samples);
    if (state && !host_set_pipeline(list->host, list->drawn)) {
        if (static std::atomic<bool> told{false}; !told.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] the host's driver faults on a pipeline set from %s: its list "
                         "is not executed\n",
                         detail::guest_location(_ReturnAddress()).c_str());
            std::fflush(stderr);
        }
        list->no_pipeline = true;
    }
}
void lost_draw(void *self, const char *method, UINT count) {
    // how the pipelines the title draws with were made, every so many draws
    if (static const bool checking = std::getenv("XV_D3D_LOST") != nullptr; checking) {
        static std::mutex mutex;
        static std::map<std::string, std::uint64_t> kinds;
        static std::uint64_t draws = 0;
        std::string kind = "not known";
        {
            const std::lock_guard lock(kept_mutex);
            if (const auto made = made_pipelines.find(static_cast<ListProxy *>(self)->pipeline);
                made != made_pipelines.end())
                kind = made->second.rfind("stream", 0) == 0
                           ? "stream" +
                                 made->second.substr(
                                     made->second.rfind(", ", made->second.rfind(", root") - 1),
                                     made->second.rfind(", root") -
                                         made->second.rfind(", ", made->second.rfind(", root") - 1))
                           : made->second.substr(0, made->second.find(", root"));
        }
        const std::lock_guard lock(mutex);
        if (static_cast<ListProxy *>(self)->heap_uses)
            kind += ", of the title's programs";
        ++kinds[kind];
        static const std::uint64_t again = [] {
            const auto *const text = std::getenv("XV_D3D_LOST_AT");
            return text ? std::strtoull(text, nullptr, 10) : 0ull;
        }();
        lost_again = again && draws >= again && draws < again + 12;
        if (++draws % 500 == 0) {
            std::fprintf(stderr, "[Lost] %llu draws:", static_cast<unsigned long long>(draws));
            for (const auto &[name, number] : kinds)
                std::fprintf(stderr, " %llu %s;", static_cast<unsigned long long>(number),
                             name.c_str());
            std::fprintf(stderr, "%c", 10);
            std::fflush(stderr);
        }
    }
    static std::atomic<int> shown{0};
    if (!std::getenv("XV_D3D_LOST") || (shown++ >= 16 && !lost_again))
        return;
    auto *const list = static_cast<ListProxy *>(self);
    const void *root = nullptr;
    bool known = false;
    std::string how = "?";
    {
        const std::lock_guard lock(kept_mutex);
        if (const auto made = made_pipelines.find(list->pipeline); made != made_pipelines.end())
            how = made->second;
        if (const auto found = kept_pipelines.find(list->pipeline); found != kept_pipelines.end()) {
            known = true;
            root = found->second.desc.pRootSignature;
        }
    }
    {
        const std::lock_guard lock(signature_mutex);
        const auto found = signature_text.find(list->graphics_root);
        std::fprintf(stderr, "[Lost] root signature %p: %s%c", list->graphics_root,
                     found == signature_text.end() ? "not read" : found->second.c_str(), 10);
    }
    auto *const device = d3d12_device.load();
    std::fprintf(stderr,
                 "[Lost] thread %lu list %p %s(%u): pipeline %p (%s; %s, its root signature %p), "
                 "root signature set %p, topology %u, device 0x%08lx%c",
                 GetCurrentThreadId(), self, method, count, static_cast<void *>(list->pipeline),
                 how.c_str(), known ? "kept" : "not kept", root, list->graphics_root,
                 list->topology,
                 device ? static_cast<unsigned long>(device->GetDeviceRemovedReason()) : 0ul, 10);
    std::fflush(stderr);
}
bool skipped_work(char kind) {
    static const char *const kinds = std::getenv("XV_D3D_NO_WORK");
    return kinds && std::strchr(kinds, kind);
}
void STDMETHODCALLTYPE draw_instanced(void *self, UINT vertices, UINT instances, UINT first,
                                      UINT first_instance) {
    if (static_cast<ListProxy *>(self)->no_pipeline || skipped_work('d'))
        return;
    count_draw(self);
    capture_call(self, "DrawInstanced", vertices, instances, first, 0);
    lost_draw(self, "DrawInstanced", vertices);
    auto *const list = static_cast<ListProxy *>(self);
    prepare_draw(list);
    // XV_D3D_LOST_PSO: the draw with a pipeline of ours that draws nothing, to tell whether
    // it is the title's pipeline the host drops the device for
    if (std::getenv("XV_D3D_LOST_PSO") && list->graphics_root) {
        const auto vertex = modules::empty_vertex_shader(), pixel = modules::empty_pixel_shader();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = const_cast<ID3D12RootSignature *>(
            static_cast<const ID3D12RootSignature *>(list->graphics_root));
        desc.VS = {vertex.data(), vertex.size()};
        desc.PS = {pixel.data(), pixel.size()};
        desc.SampleMask = ~0u;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.SampleDesc.Count = 1;
        ID3D12PipelineState *ours = nullptr;
        const auto made =
            d3d12_device.load()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&ours));
        std::fprintf(stderr, "[Lost] a pipeline of ours for the draw: 0x%08lx%c",
                     static_cast<unsigned long>(made), 10);
        std::fflush(stderr);
        if (ours)
            list->host->SetPipelineState(ours);
    }
    if (list->topology == quad_list) {
        const auto view = quad_indices(vertices / 4);
        if (!view.BufferLocation)
            return;
        list->host->IASetIndexBuffer(&view);
        list->host->DrawIndexedInstanced(vertices / 4 * 6, instances, 0, static_cast<INT>(first),
                                         first_instance);
        list->host->IASetIndexBuffer(list->indices.BufferLocation ? &list->indices : nullptr);
        return;
    }
    host_of(self)->DrawInstanced(vertices, instances, first, first_instance);
}
void STDMETHODCALLTYPE draw_indexed_instanced(void *self, UINT indices, UINT instances, UINT first,
                                              INT base, UINT first_instance) {
    if (static_cast<ListProxy *>(self)->no_pipeline || skipped_work('d'))
        return;
    count_draw(self);
    capture_call(self, "DrawIndexedInstanced", indices, instances, first, base);
    lost_draw(self, "DrawIndexedInstanced", indices);
    prepare_draw(static_cast<ListProxy *>(self));
    auto *const list = static_cast<ListProxy *>(self);
    if (list->topology == quad_list && indices >= 4) {
        const bool is_u16 = list->indices.Format == DXGI_FORMAT_R16_UINT;
        const std::size_t stride = is_u16 ? 2u : 4u;
        const std::uint64_t src_addr = list->title_index_address + std::uint64_t{first} * stride;
        const UINT quads = indices / 4;
        const std::uint64_t src_bytes = std::uint64_t{quads} * 4 * stride;
        if ((is_u16 || list->indices.Format == DXGI_FORMAT_R32_UINT) &&
            title_memory(src_addr, src_bytes, false)) {
            std::vector<std::uint32_t> expanded(std::size_t{quads} * 6);
            constexpr UINT corners[] = {0, 1, 2, 0, 2, 3};
            if (is_u16) {
                const auto *in = reinterpret_cast<const std::uint16_t *>(src_addr);
                for (UINT q = 0; q < quads; ++q)
                    for (UINT c = 0; c < 6; ++c)
                        expanded[q * 6 + c] = in[q * 4 + corners[c]];
            } else {
                const auto *in = reinterpret_cast<const std::uint32_t *>(src_addr);
                for (UINT q = 0; q < quads; ++q)
                    for (UINT c = 0; c < 6; ++c)
                        expanded[q * 6 + c] = in[q * 4 + corners[c]];
            }
            const auto bytes = expanded.size() * sizeof(std::uint32_t);
            if (const auto gpu = ring_copy(expanded.data(), bytes)) {
                const D3D12_INDEX_BUFFER_VIEW temp{gpu, static_cast<UINT>(bytes),
                                                   DXGI_FORMAT_R32_UINT};
                list->host->IASetIndexBuffer(&temp);
                list->host->DrawIndexedInstanced(quads * 6, instances, 0, base, first_instance);
                list->host->IASetIndexBuffer(list->indices.BufferLocation ? &list->indices
                                                                          : nullptr);
                return;
            }
        }
        if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
            std::fprintf(stderr,
                         "[Runtime] an indexed quad list is drawn as a triangle list, which "
                         "is not the same picture\n");
            std::fflush(stderr);
        }
    }
    host_of(self)->DrawIndexedInstanced(indices, instances, first, base, first_instance);
}
void trace_address(const char *method, std::uint64_t address) {
    static const bool tracing = std::getenv("XV_D3D_TRACE") != nullptr;
    static std::atomic<int> calls{0};
    if (!tracing || calls++ >= 24)
        return;
    MEMORY_BASIC_INFORMATION info{};
    const bool cpu = VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
                     info.State == MEM_COMMIT;
    std::fprintf(stderr, "[Runtime] Direct3D 12 %s(%llx)%s\n", method,
                 static_cast<unsigned long long>(address), cpu ? " in the title's memory" : "");
    std::fflush(stderr);
}
std::uint64_t within_buffer(std::uint64_t address, std::uint64_t bytes) {
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, room = 0;
    return buffer_at(address, resource, offset, room) ? std::min(bytes, room) : bytes;
}
std::uint64_t geometry_address(const char *what, std::uint64_t address, UINT &bytes) {
    bytes = static_cast<UINT>(within_buffer(address, bytes));
    if (!address || console != Target::scarlett) {
        check_address(what, address, bytes);
        return gpu_address(address);
    }
    {
        const std::lock_guard lock(buffer_mutex);
        auto found = mapped_at.upper_bound(address);
        if (found != mapped_at.begin() && address < std::prev(found)->second.end)
            return std::prev(found)->second.gpu + (address - std::prev(found)->first);
        auto buffer = buffers_at.upper_bound(address);
        if (buffer != buffers_at.begin() && address < std::prev(buffer)->second.end)
            return address;
    }
    ID3D12Resource *tbuf = nullptr;
    std::uint64_t toff = 0, tcontig = 0, tgpu = 0;
    if (title_memory_buffer(address, tbuf, toff, tcontig, tgpu) && tcontig >= bytes)
        return tgpu;
    // as much of it as is memory
    const auto readable = readable_bytes(reinterpret_cast<const void *>(address), bytes);
    const auto copy =
        readable ? ring_copy(reinterpret_cast<const void *>(address), readable, readable) : 0;
    if (copy)
        bytes = static_cast<UINT>(readable);
    else
        check_address(what, address, bytes);
    // memory the host's GPU cannot see and has no copy of is 0: no buffer, whose reads give 0
    return copy ? copy : gpu_address(address);
}
void STDMETHODCALLTYPE set_vertex_buffers(void *self, UINT start, UINT count,
                                          const D3D12_VERTEX_BUFFER_VIEW *views) {
    const CopyingFor copying(self);
    if (views && count)
        trace_address("IASetVertexBuffers", views->BufferLocation);
    std::vector<D3D12_VERTEX_BUFFER_VIEW> host;
    if (views && count && start == 0)
        static_cast<ListProxy *>(self)->vertices = views[0];
    ++static_cast<ListProxy *>(self)->vertex_calls;
    if (views) {
        host.assign(views, views + count);
        for (auto &view : host) {
            view.BufferLocation =
                geometry_address("a vertex buffer", view.BufferLocation, view.SizeInBytes);
            if (!view.BufferLocation)
                view.SizeInBytes = 0;
        }
    }
    host_of(self)->IASetVertexBuffers(start, count, views ? host.data() : nullptr);
}
void STDMETHODCALLTYPE set_index_buffer(void *self, const D3D12_INDEX_BUFFER_VIEW *view) {
    const CopyingFor copying(self);
    if (view)
        trace_address("IASetIndexBuffer", view->BufferLocation);
    auto host = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
    host.BufferLocation =
        geometry_address("an index buffer", host.BufferLocation, host.SizeInBytes);
    if (!host.BufferLocation)
        host.SizeInBytes = 0;
    static_cast<ListProxy *>(self)->indices = host;
    static_cast<ListProxy *>(self)->title_index_address = view ? view->BufferLocation : 0;
    host_of(self)->IASetIndexBuffer(view ? &host : nullptr);
}
void copy_title_memory(void *to, const void *from, std::size_t bytes) {
    XV_TRY { std::memcpy(to, from, bytes); }
    XV_EXCEPT(GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                               : EXCEPTION_CONTINUE_SEARCH) {}
}
std::uint64_t ring_copy(const void *source, std::uint64_t bytes, std::uint64_t most,
                        std::uint64_t align, ID3D12Resource **buffer, std::uint64_t *offset) {
    constexpr std::uint64_t ring_size = 256ull << 20;
    most = std::min(most, ring_size);
    static std::mutex mutex;
    static ID3D12Resource *ring = nullptr;
    static std::uint8_t *memory = nullptr;
    static std::uint64_t next = 0;
    const std::lock_guard lock(mutex);
    if (!ring) {
        auto *const device = d3d12_device.load();
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = ring_size;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void *mapped = nullptr;
        if (!device ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&ring))) ||
            FAILED(ring->Map(0, nullptr, &mapped))) {
            ring = nullptr;
            return 0;
        }
        memory = static_cast<std::uint8_t *>(mapped);
        std::fprintf(stderr, "[Runtime] root descriptors the host cannot take where they are are "
                             "copied into a buffer of its own\n");
        std::fflush(stderr);
    }
    bytes = std::min(bytes, most);
    if (next + most + align > ring_size)
        next = 0;
    const auto at = align ? (next + align - 1) / align * align : next;
    next = (at + bytes + 255) & ~255ull;
    // A list's copy is made when a queue is given the list, each time it is, as the title
    // has the memory then: titles record their lists first and fill what they draw with
    // after. Memory the title has let go of by then is left as it was; a copy may span many
    // regions of memory, as the title's vertices do.
    if (copying_for) {
        const auto *const from = static_cast<const std::uint8_t *>(source);
        auto *const to = memory + at;
        when_run(copying_for, [from, to, bytes] {
            copy_title_memory(to, from, static_cast<std::size_t>(readable_bytes(from, bytes)));
        });
    }
    copy_title_memory(memory + at, source, bytes);
    if (buffer)
        *buffer = ring;
    if (offset)
        *offset = at;
    return ring->GetGPUVirtualAddress() + at;
}
std::uint64_t unseen_root_address(bool written) {
    static std::mutex mutex;
    static ID3D12Resource *buffers[2]{};
    const std::lock_guard lock(mutex);
    auto *&buffer = buffers[written ? 1 : 0];
    if (auto *const device = d3d12_device.load(); !buffer && device) {
        const D3D12_HEAP_PROPERTIES heap{written ? D3D12_HEAP_TYPE_DEFAULT
                                                 : D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = most_copied;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags =
            written ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        // the one to write starts common, which a list takes it out of for its writes itself
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   written ? D3D12_RESOURCE_STATE_COMMON
                                                           : D3D12_RESOURCE_STATE_GENERIC_READ,
                                                   nullptr, IID_PPV_ARGS(&buffer))))
            buffer = nullptr;
    }
    return buffer ? buffer->GetGPUVirtualAddress() : 0;
}
std::uint64_t root_address(std::uint64_t address) {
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
    ID3D12Resource *tbuf = nullptr;
    std::uint64_t toff = 0, tcontig = 0, tgpu = 0;
    if (title_memory_buffer(address, tbuf, toff, tcontig, tgpu)) {
        const auto want = readable_bytes(reinterpret_cast<const void *>(address), most_copied);
        if (tcontig >= want)
            return tgpu;
    }
    if (const auto host = gpu_address(address); !tbuf && host)
        return host;
    if (const auto readable = readable_bytes(reinterpret_cast<const void *>(address), most_copied))
        if (const auto copy = ring_copy(reinterpret_cast<const void *>(address), readable))
            return copy;
    return unseen_root_address(false);
}
std::uint32_t root_view_limit(std::uint64_t address) {
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, bytes = 0, tgpu = 0;
    if (!address)
        bytes = 0;
    else if (buffer_at(address, resource, offset, bytes)) {
    } else if (title_memory_buffer(address, resource, offset, bytes, tgpu)) {
        const auto want = readable_bytes(reinterpret_cast<const void *>(address), most_copied);
        if (bytes < want)
            bytes = std::max<std::uint64_t>(want, most_copied);
    } else if (gpu_address(address))
        bytes = ~std::uint64_t{0};
    else
        bytes = std::max<std::uint64_t>(
            readable_bytes(reinterpret_cast<const void *>(address), most_copied), most_copied);
    return bytes < 4 ? 0u
                     : static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes - 4, 0xfffffffcu));
}
std::uint64_t root_uav_address(std::uint64_t address) {
    if (!address)
        return 0;
    if (const auto host = gpu_address(address))
        return host;
    ID3D12Resource *tbuf = nullptr;
    std::uint64_t toff = 0, tcontig = 0, tgpu = 0;
    if (title_memory_buffer(address, tbuf, toff, tcontig, tgpu))
        return tgpu;
    return unseen_root_address(true);
}
std::uint64_t root_constants(std::uint64_t address) {
    const auto host = root_address(address);
    if (!(host & 255))
        return host;
    if (console == Target::scarlett) {
        ID3D12Resource *tbuf = nullptr;
        std::uint64_t toff = 0, tcontig = 0, tgpu = 0;
        if (title_memory_buffer(address, tbuf, toff, tcontig, tgpu)) {
            if (const auto avail = readable_bytes(reinterpret_cast<const void *>(address), 65536))
                if (const auto copy = ring_copy(reinterpret_cast<const void *>(address), avail))
                    return copy;
        }
        return host;
    }
    if (console != Target::durango)
        return host;
    ID3D12Resource *buffer = nullptr;
    std::uint64_t start = 0, end = 0;
    {
        const std::lock_guard lock(buffer_mutex);
        const auto found = buffers_at.upper_bound(host);
        if (found == buffers_at.begin() || host >= std::prev(found)->second.end)
            return host;
        start = std::prev(found)->first;
        end = std::prev(found)->second.end;
        buffer = std::prev(found)->second.resource;
    }
    void *memory = nullptr;
    const D3D12_RANGE nothing_read{0, 0};
    if (FAILED(buffer->Map(0, &nothing_read, &memory)) || !memory)
        return host;
    const auto copy =
        ring_copy(static_cast<const std::uint8_t *>(memory) + (host - start), end - host);
    buffer->Unmap(0, &nothing_read);
    return copy ? copy : host;
}
void STDMETHODCALLTYPE set_graphics_root_cbv(void *self, UINT index, std::uint64_t address) {
    const CopyingFor copying(self);
    static_cast<ListProxy *>(self)->argument(index) = {2, address, {}};
    if (static_cast<ListProxy *>(self)->ours_bound)
        return;
    trace_address("SetGraphicsRootConstantBufferView", address);
    const auto host = root_constants(address);
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 16) {
        std::fprintf(stderr,
                     "[Lost] thread %lu list %p SetGraphicsRootConstantBufferView(%u, %llx) -> "
                     "%llx%c",
                     GetCurrentThreadId(), self, index, static_cast<unsigned long long>(address),
                     static_cast<unsigned long long>(host), 10);
        std::fflush(stderr);
    }
    host_of(self)->SetGraphicsRootConstantBufferView(index, host);
}
void STDMETHODCALLTYPE set_compute_root_cbv(void *self, UINT index, std::uint64_t address) {
    const CopyingFor copying(self);
    auto *const list = static_cast<ListProxy *>(self);
    list->argument(index, true) = {2, address, {}};
    if (!list->compute_ours_bound)
        host_of(self)->SetComputeRootConstantBufferView(index, root_constants(address));
}
void STDMETHODCALLTYPE set_compute_root_srv(void *self, UINT index, std::uint64_t address) {
    const CopyingFor copying(self);
    auto *const list = static_cast<ListProxy *>(self);
    list->argument(index, true) = {3, address, {}};
    if (!list->compute_ours_bound) {
        const auto host = (address && is_known_acceleration_structure(address))
                              ? resolve_acceleration_structure_gpu_va(d3d12_device.load(), address)
                              : 0;
        host_of(self)->SetComputeRootShaderResourceView(index, host ? host : root_address(address));
    }
}
void STDMETHODCALLTYPE set_graphics_root_srv(void *self, UINT index, std::uint64_t address) {
    const CopyingFor copying(self);
    static_cast<ListProxy *>(self)->argument(index) = {3, address, {}};
    if (static_cast<ListProxy *>(self)->ours_bound)
        return;
    const auto tlas = (address && is_known_acceleration_structure(address))
                          ? resolve_acceleration_structure_gpu_va(d3d12_device.load(), address)
                          : 0;
    const auto host = tlas ? tlas : root_address(address);
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 16) {
        MEMORY_BASIC_INFORMATION info{};
        const bool cpu = VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
                         info.State == MEM_COMMIT;
        std::fprintf(stderr,
                     "[Lost] thread %lu list %p SetGraphicsRootShaderResourceView(%u, %llx%s) "
                     "-> %llx, from %s%c",
                     GetCurrentThreadId(), self, index, static_cast<unsigned long long>(address),
                     cpu ? " = memory of the title's" : "", static_cast<unsigned long long>(host),
                     detail::guest_location(_ReturnAddress()).c_str(), 10);
        std::fflush(stderr);
    }
    host_of(self)->SetGraphicsRootShaderResourceView(index, host);
}
void STDMETHODCALLTYPE set_compute_root_uav(void *self, UINT index, std::uint64_t address) {
    auto *const list = static_cast<ListProxy *>(self);
    list->argument(index, true) = {4, address, {}};
    if (!list->compute_ours_bound)
        host_of(self)->SetComputeRootUnorderedAccessView(index, root_uav_address(address));
}
void STDMETHODCALLTYPE dispatch(void *self, UINT x, UINT y, UINT z) {
    if (capturing()) // XV_CAPTURE: the dispatches of the frame, as its draws
        std::fprintf(stderr, "[Capture] Dispatch %u %u %u pipeline %p%s%s\n", x, y, z,
                     static_cast<void *>(static_cast<ListProxy *>(self)->pipeline),
                     static_cast<ListProxy *>(self)->no_pipeline ? " NO PIPELINE" : "",
                     static_cast<ListProxy *>(self)->heap_uses ? " (heaps)" : "");
    if (static_cast<ListProxy *>(self)->no_pipeline || skipped_work('c'))
        return;
    prepare_dispatch(static_cast<ListProxy *>(self));
    host_of(self)->Dispatch(x, y, z);
}
void STDMETHODCALLTYPE dispatch_x(void *self, UINT x, UINT y, UINT z, UINT) {
    dispatch(self, x, y, z);
}
void STDMETHODCALLTYPE set_graphics_root_uav(void *self, UINT index, std::uint64_t address) {
    static_cast<ListProxy *>(self)->argument(index) = {4, address, {}};
    if (static_cast<ListProxy *>(self)->ours_bound)
        return;
    host_of(self)->SetGraphicsRootUnorderedAccessView(index, root_uav_address(address));
}
void STDMETHODCALLTYPE so_set_targets(void *self, UINT start, UINT count,
                                      const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views) {
    std::vector<D3D12_STREAM_OUTPUT_BUFFER_VIEW> host;
    if (views) {
        host.assign(views, views + count);
        // a target in memory the host's GPU cannot see is none: what goes there is lost
        for (auto &view : host) {
            const auto location = gpu_address(view.BufferLocation),
                       filled = gpu_address(view.BufferFilledSizeLocation);
            view = (location || !view.BufferLocation) && (filled || !view.BufferFilledSizeLocation)
                       ? D3D12_STREAM_OUTPUT_BUFFER_VIEW{location,
                                                         within_buffer(view.BufferLocation,
                                                                       view.SizeInBytes),
                                                         filled}
                       : D3D12_STREAM_OUTPUT_BUFFER_VIEW{};
        }
    }
    host_of(self)->SOSetTargets(start, count, views ? host.data() : nullptr);
}
void STDMETHODCALLTYPE set_viewports(void *self, UINT count, const D3D12_VIEWPORT *viewports) {
    static const bool tracing = std::getenv("XV_D3D_TRACE") != nullptr;
    if (static std::atomic<int> calls{0}; tracing && viewports && count && calls++ < 6) {
        std::fprintf(stderr, "[Runtime] Direct3D 12 RSSetViewports(%u: %g %g %g %g %g %g)\n", count,
                     viewports->TopLeftX, viewports->TopLeftY, viewports->Width, viewports->Height,
                     viewports->MinDepth, viewports->MaxDepth);
        std::fflush(stderr);
    }
    host_of(self)->RSSetViewports(count, viewports);
}
void STDMETHODCALLTYPE set_scissors(void *self, UINT count, const D3D12_RECT *rects) {
    static const bool tracing = std::getenv("XV_D3D_TRACE") != nullptr;
    if (static std::atomic<int> calls{0}; tracing && rects && count && calls++ < 6) {
        std::fprintf(stderr, "[Runtime] Direct3D 12 RSSetScissorRects(%u: %ld %ld %ld %ld)\n",
                     count, rects->left, rects->top, rects->right, rects->bottom);
        std::fflush(stderr);
    }
    host_of(self)->RSSetScissorRects(count, rects);
}
void STDMETHODCALLTYPE om_set_render_targets(void *self, UINT count, const Handle *targets,
                                             BOOL single, const Handle *depth) {
    if (targets && count)
        trace_handle("OMSetRenderTargets", targets[0]);
    std::vector<Handle> host(targets ? (single ? 1 : count) : 0);
    for (std::size_t i = 0; i < host.size(); ++i)
        host[i] = host_view(targets[i]);
    // one handle for a run of descriptors: the rest follow it in the heap
    const auto stride = console_stride(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 1; targets && single && i < count; ++i)
        host_view({targets[0].ptr + std::size_t{i} * stride});
    // only for XV_D3D_PROBE: the title may have let go of a resource its view is still
    // listed for
    static const bool probing = std::getenv("XV_D3D_PROBE") != nullptr;
    if (probing && !host.empty()) {
        const std::lock_guard lock(target_mutex);
        if (const auto found = target_of.find(host[0].ptr); found != target_of.end()) {
            last_target = found->second;
            static_cast<ListProxy *>(self)->target = found->second;
            const auto desc = found->second->GetDesc();
            if (bound_targets.size() < 12 &&
                std::none_of(bound_targets.begin(), bound_targets.end(), [&](auto *other) {
                    const auto known = other->GetDesc();
                    return known.Width == desc.Width && known.Height == desc.Height &&
                           known.Format == desc.Format;
                }))
                bound_targets.push_back(found->second);
        }
    }
    Handle host_depth{};
    if (depth)
        host_depth = host_view(*depth);
    // XV_CAPTURE: what this frame draws into, and the first target for its draws
    if (capturing()) {
        ID3D12Resource *first = nullptr;
        {
            const std::lock_guard lock(target_mutex);
            for (const auto &view : host)
                if (const auto found = target_of.find(view.ptr); found != target_of.end()) {
                    capture_bound(found->second, false);
                    first = first ? first : found->second;
                }
            if (depth)
                if (const auto found = target_of.find(host_depth.ptr); found != target_of.end())
                    capture_bound(found->second, true);
        }
        static_cast<ListProxy *>(self)->target = first;
    }
    if (static std::atomic<int> shown{0};
        std::getenv("XV_D3D_LOST") && (shown++ < 16 || lost_again)) {
        const std::lock_guard lock(target_mutex);
        const auto say = [](std::uint64_t handle) {
            const auto found = view_text.find(handle);
            return found == view_text.end() ? std::string("a view never made") : found->second;
        };
        std::fprintf(stderr, "[Lost] thread %lu list %p OMSetRenderTargets(%u, single %d)%c",
                     GetCurrentThreadId(), self, count, single, 10);
        for (const auto &view : host)
            std::fprintf(stderr, "[Lost]   target %llx: %s%c",
                         static_cast<unsigned long long>(view.ptr), say(view.ptr).c_str(), 10);
        if (depth)
            std::fprintf(stderr, "[Lost]   depth %llx -> %llx: %s%c",
                         static_cast<unsigned long long>(depth->ptr),
                         static_cast<unsigned long long>(host_depth.ptr),
                         say(host_depth.ptr).c_str(), 10);
        std::fflush(stderr);
    }
    host_of(self)->OMSetRenderTargets(count, targets ? host.data() : nullptr, single,
                                      depth ? &host_depth : nullptr);
    bind_targets(static_cast<ListProxy *>(self), !host.empty() ? host[0].ptr
                                                 : depth       ? host_depth.ptr
                                                               : 0);
}
void STDMETHODCALLTYPE clear_depth_stencil(void *self, Handle view, D3D12_CLEAR_FLAGS flags,
                                           FLOAT depth, UINT8 stencil, UINT count,
                                           const D3D12_RECT *rects) {
    host_of(self)->ClearDepthStencilView(host_view(view), flags, depth, stencil, count, rects);
}
void STDMETHODCALLTYPE clear_render_target(void *self, Handle view, const FLOAT *color, UINT count,
                                           const D3D12_RECT *rects) {
    host_of(self)->ClearRenderTargetView(host_view(view), color, count, rects);
}
std::mutex feedback_mutex;
std::map<ID3D12Resource *, ID3D12Resource *> feedback_texture; // by map: what it is paired with
Handle feedback_clear_view(List *host, Handle view, ID3D12Resource *map) {
    constexpr UINT slots = 64;
    const std::lock_guard lock(feedback_mutex);
    const auto paired = feedback_texture.find(map);
    if (paired == feedback_texture.end())
        return view;
    ID3D12Device *device = nullptr;
    if (FAILED(host->GetDevice(IID_PPV_ARGS(&device))))
        return view;
    auto &views = feedback_views;
    if (!views.heap) {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots};
        using Create = HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *,
                                                    REFIID, void **);
        original<Create>(device, 14)(device, &desc, IID_PPV_ARGS(&views.heap));
        views.stride = device->GetDescriptorHandleIncrementSize(desc.Type);
    }
    if (views.heap) {
        view = {views.heap->GetCPUDescriptorHandleForHeapStart().ptr +
                std::size_t{views.next++ % slots} * views.stride};
        using Create = void(STDMETHODCALLTYPE *)(void *, ID3D12Resource *, ID3D12Resource *,
                                                 D3D12_CPU_DESCRIPTOR_HANDLE);
        original<Create>(device, 71)(device, paired->second, map, view);
    }
    device->Release();
    return view;
}
std::mutex uav_clearer_mutex;
UavClearer uav_clearer;
bool make_uav_clearer(ID3D12Device *device) {
    const std::lock_guard lock(uav_clearer_mutex);
    if (uav_clearer.tried)
        return uav_clearer.pipeline != nullptr;
    uav_clearer.tried = true;
    using Compile =
        HRESULT(WINAPI *)(const void *, SIZE_T, const char *, const void *, void *, const char *,
                          const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
    const auto library =
        LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile =
        library ? reinterpret_cast<Compile>(GetProcAddress(library, "D3DCompile")) : nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    if (!compile || FAILED(compile(uav_clear_source, sizeof uav_clear_source - 1, "uav_clear",
                                   nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
        return false;
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, 6};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC desc{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    using Serialize = HRESULT(WINAPI *)(const D3D12_ROOT_SIGNATURE_DESC *,
                                        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    static const auto serialize = host_d3d12<Serialize>("D3D12SerializeRootSignature");
    ID3DBlob *blob = nullptr;
    if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&uav_clearer.signature));
    if (blob)
        blob->Release();
    if (uav_clearer.signature) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
        state.pRootSignature = uav_clearer.signature;
        state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        device->CreateComputePipelineState(&state, IID_PPV_ARGS(&uav_clearer.pipeline));
    }
    code->Release();
    return uav_clearer.pipeline != nullptr;
}
bool clear_promoted_raw_uav(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle hcpu,
                            ID3D12Resource *resource, const UINT values[4], UINT rect_count) {
    if (!resource || rect_count)
        return false;
    UavBufferView view{};
    bool found_promoted = false;
    {
        std::uint64_t gpu_slot = 0;
        {
            const std::lock_guard slock(shadow_mutex);
            if (const auto *const heap = shadow_heap(gpu.ptr))
                gpu_slot = host_slot(*heap, gpu.ptr).ptr;
        }
        const std::lock_guard lock(memory_view_mutex);
        if (const auto it = uav_views.find(hcpu.ptr);
            it != uav_views.end() && it->second.promoted_from_raw) {
            view = it->second;
            found_promoted = true;
        } else if (gpu_slot) {
            if (const auto it2 = uav_views.find(gpu_slot);
                it2 != uav_views.end() && it2->second.promoted_from_raw) {
                view = it2->second;
                found_promoted = true;
            }
        }
    }
    if (!found_promoted)
        return false;
    auto *const dev = d3d12_device.load();
    if (!dev || !make_uav_clearer(dev))
        return false;
    const auto start = view.raw_desc.Buffer.FirstElement * 4ull;
    const auto dwords = view.raw_desc.Buffer.NumElements;
    if (!dwords)
        return true;
    auto *const list = static_cast<ListProxy *>(self);
    auto *const host = list->host;
    const UINT groups =
        static_cast<UINT>(std::min<std::uint64_t>((dwords + 63ull) / 64ull, 65535u));
    const UINT constants[6] = {dwords, values[0], values[1], values[2], values[3], groups * 64u};
    host->SetPipelineState(uav_clearer.pipeline);
    host->SetComputeRootSignature(uav_clearer.signature);
    host->SetComputeRoot32BitConstants(0, 6, constants, 0);
    host->SetComputeRootUnorderedAccessView(1, resource->GetGPUVirtualAddress() + start);
    host->Dispatch(groups, 1, 1);
    D3D12_RESOURCE_BARRIER uav{};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = resource;
    host->ResourceBarrier(1, &uav);
    if (list->drawn)
        host->SetPipelineState(list->drawn);
    if (list->compute_ours_bound)
        host->SetComputeRootSignature(heap_signature(dev));
    else if (list->compute_root)
        title_compute_back(list);
    prepare_dispatch(list);
    return true;
}
void STDMETHODCALLTYPE clear_uav_uint(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle cpu,
                                      ID3D12Resource *resource, const UINT *values, UINT count,
                                      const D3D12_RECT *rects) {
    bind_heap_of(self, gpu.ptr);
    const auto hcpu = host_view(cpu);
    if (values && clear_promoted_raw_uav(self, gpu, hcpu, resource, values, count))
        return;
    host_of(self)->ClearUnorderedAccessViewUint(host_gpu(static_cast<ListProxy *>(self), gpu),
                                                feedback_clear_view(host_of(self), hcpu, resource),
                                                resource, values, count, rects);
}
void STDMETHODCALLTYPE clear_uav_float(void *self, D3D12_GPU_DESCRIPTOR_HANDLE gpu, Handle cpu,
                                       ID3D12Resource *resource, const FLOAT *values, UINT count,
                                       const D3D12_RECT *rects) {
    bind_heap_of(self, gpu.ptr);
    const auto hcpu = host_view(cpu);
    if (values) {
        UINT raw_vals[4];
        std::memcpy(raw_vals, values, sizeof raw_vals);
        if (clear_promoted_raw_uav(self, gpu, hcpu, resource, raw_vals, count))
            return;
    }
    host_of(self)->ClearUnorderedAccessViewFloat(host_gpu(static_cast<ListProxy *>(self), gpu),
                                                 hcpu, resource, values, count, rects);
}
void STDMETHODCALLTYPE ignored_list_method(void *) {}
UINT STDMETHODCALLTYPE list_get_type(void *self) {
    return static_cast<ListProxy *>(self)->title_type;
}
template <std::size_t... Index>
std::array<Slot, list_slots> list_vtable_of(std::index_sequence<Index...>) {
    std::array<Slot, list_slots> vtable{reinterpret_cast<Slot>(&list_method<Index>)...};
    vtable[0] = reinterpret_cast<Slot>(&list_query);
    vtable[1] = reinterpret_cast<Slot>(&list_add_ref);
    vtable[2] = reinterpret_cast<Slot>(&list_release);
    vtable[8] = reinterpret_cast<Slot>(&list_get_type);
    vtable[9] = reinterpret_cast<Slot>(&close_list);
    vtable[10] = reinterpret_cast<Slot>(&reset_list);
    // the later layout's 139 (137 here, see list_by_layout): Reset with one argument more
    vtable[137] = reinterpret_cast<Slot>(&reset_list);
    vtable[21] = reinterpret_cast<Slot>(&set_viewports);
    vtable[25] = reinterpret_cast<Slot>(&set_pipeline_state);
    // XV_D3D_DRED: the title's own markers left out, so that the GPU's are only ours
    if (dred_marks())
        vtable[56] = reinterpret_cast<Slot>(&ignored_list_marker);
    vtable[22] = reinterpret_cast<Slot>(&set_scissors);
    vtable[26] = reinterpret_cast<Slot>(&resource_barrier);
    vtable[27] = reinterpret_cast<Slot>(&execute_bundle);
    vtable[20] = reinterpret_cast<Slot>(&set_topology);
    vtable[16] = reinterpret_cast<Slot>(&copy_texture_region);
    vtable[12] = reinterpret_cast<Slot>(&draw_instanced);
    vtable[13] = reinterpret_cast<Slot>(&draw_indexed_instanced);
    vtable[32] = reinterpret_cast<Slot>(&set_descriptor_heaps);
    vtable[33] = reinterpret_cast<Slot>(&set_compute_root_signature);
    vtable[34] = reinterpret_cast<Slot>(&set_graphics_root_signature);
    vtable[35] = reinterpret_cast<Slot>(&set_compute_root_table);
    vtable[36] = reinterpret_cast<Slot>(&set_graphics_root_table);
    vtable[37] = reinterpret_cast<Slot>(&set_compute_root_constant);
    vtable[38] = reinterpret_cast<Slot>(&set_graphics_root_constant);
    vtable[39] = reinterpret_cast<Slot>(&set_compute_root_constants);
    vtable[40] = reinterpret_cast<Slot>(&set_graphics_root_constants);
    vtable[14] = reinterpret_cast<Slot>(&dispatch);
    vtable[78] = reinterpret_cast<Slot>(&dispatch_x);
    vtable[41] = reinterpret_cast<Slot>(&set_compute_root_cbv);
    vtable[42] = reinterpret_cast<Slot>(&set_graphics_root_cbv);
    vtable[43] = reinterpret_cast<Slot>(&set_compute_root_srv);
    vtable[44] = reinterpret_cast<Slot>(&set_graphics_root_srv);
    vtable[45] = reinterpret_cast<Slot>(&set_compute_root_uav);
    vtable[46] = reinterpret_cast<Slot>(&set_graphics_root_uav);
    vtable[49] = reinterpret_cast<Slot>(&so_set_targets);
    vtable[47] = reinterpret_cast<Slot>(&set_index_buffer);
    vtable[48] = reinterpret_cast<Slot>(&set_vertex_buffers);
    vtable[50] = reinterpret_cast<Slot>(&om_set_render_targets);
    vtable[51] = reinterpret_cast<Slot>(&clear_depth_stencil);
    vtable[52] = reinterpret_cast<Slot>(&clear_render_target);
    vtable[53] = reinterpret_cast<Slot>(&clear_uav_uint);
    vtable[54] = reinterpret_cast<Slot>(&clear_uav_float);
    vtable[67] = reinterpret_cast<Slot>(&flush_pipeline_x);
    // OMSetDepthBoundsX: a depth bounds test no host pipeline here enables
    vtable[68] = reinterpret_cast<Slot>(&ignored_list_method);
    // what tunes the console's GPU and changes no picture: occlusion query and hierarchical
    // stencil controls, NopX, KickoffX, shader limits and compression state
    for (const std::size_t hint : {64, 65, 66, 73, 79, 82, 93, 95, 96, 97})
        vtable[hint] = reinterpret_cast<Slot>(&ignored_list_method);
    return vtable;
}
std::array<Slot, list_slots> list_vtable = list_vtable_of(std::make_index_sequence<list_slots>{});
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE list_by_layout(void *self, std::uint64_t a, std::uint64_t b,
                                               std::uint64_t c, std::uint64_t d, std::uint64_t e,
                                               std::uint64_t f, std::uint64_t g, std::uint64_t h,
                                               std::uint64_t i, std::uint64_t j) {
    if (later_queue && Index < 61)
        return 0;
    const auto result = reinterpret_cast<Raw>(list_vtable[later_queue ? Index - 2 : Index])(
        self, a, b, c, d, e, f, g, h, i, j);
    lost_check("list", later_queue ? Index - 2 : Index, _ReturnAddress(), self);
    return result;
}
template <std::size_t... Index>
std::array<Slot, list_slots> layout_list_vtable_of(std::index_sequence<Index...>) {
    std::array<Slot, list_slots> vtable{};
    ((vtable[59 + Index] = reinterpret_cast<Slot>(&list_by_layout<59 + Index>)), ...);
    return vtable;
}
std::array<Slot, list_slots> layout_list_vtable =
    layout_list_vtable_of(std::make_index_sequence<list_slots - 59>{});
void STDMETHODCALLTYPE begin_render_pass(void *self, UINT count,
                                         const D3D12_RENDER_PASS_RENDER_TARGET_DESC *targets,
                                         const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *depth,
                                         D3D12_RENDER_PASS_FLAGS flags) {
    ID3D12GraphicsCommandList4 *host = nullptr;
    if (FAILED(host_of(self)->QueryInterface(IID_PPV_ARGS(&host))))
        return;
    std::vector<D3D12_RENDER_PASS_RENDER_TARGET_DESC> host_targets(targets,
                                                                   targets + (targets ? count : 0));
    for (auto &target : host_targets)
        target.cpuDescriptor = host_view(target.cpuDescriptor);
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC host_depth{};
    if (depth) {
        host_depth = *depth;
        host_depth.cpuDescriptor = host_view(depth->cpuDescriptor);
    }
    // XV_CAPTURE: what the pass draws into, as for OMSetRenderTargets
    if (capturing()) {
        ID3D12Resource *first = nullptr;
        const std::lock_guard lock(target_mutex);
        for (const auto &target : host_targets)
            if (const auto found = target_of.find(target.cpuDescriptor.ptr);
                found != target_of.end()) {
                capture_bound(found->second, false);
                first = first ? first : found->second;
            }
        if (depth)
            if (const auto found = target_of.find(host_depth.cpuDescriptor.ptr);
                found != target_of.end())
                capture_bound(found->second, true);
        static_cast<ListProxy *>(self)->target = first;
    }
    host->BeginRenderPass(count, host_targets.data(), depth ? &host_depth : nullptr, flags);
    host->Release();
    bind_targets(static_cast<ListProxy *>(self), !host_targets.empty()
                                                     ? host_targets[0].cpuDescriptor.ptr
                                                 : depth ? host_depth.cpuDescriptor.ptr
                                                         : 0);
}
void STDMETHODCALLTYPE dispatch_mesh_x(void *self, UINT groups, UINT64 flags, UINT64 arguments,
                                       UINT64 payload) {
    if (static_cast<ListProxy *>(self)->no_pipeline || skipped_work('m'))
        return;
    ID3D12GraphicsCommandList6 *host = nullptr;
    if (flags || arguments || payload ||
        FAILED(host_of(self)->QueryInterface(IID_PPV_ARGS(&host)))) {
        if (static std::atomic<bool> shown{false}; !shown.exchange(true))
            std::fprintf(stderr,
                         "[Runtime] DispatchMeshX(%u, flags 0x%llx, arguments %llx, payload "
                         "%llx) has no host form\n",
                         groups, flags, arguments, payload);
        return;
    }
    count_draw(self);
    capture_call(self, "DispatchMeshX", groups, 1, 0, 0);
    prepare_draw(static_cast<ListProxy *>(self));
    host->DispatchMesh(groups, 1, 1);
    host->Release();
}
std::mutex clamper_mutex;
Clamper clamper;
bool make_clamper(ID3D12Device *device) {
    if (clamper.tried)
        return clamper.pipeline && clamper.rings[0] && clamper.rings[1];
    clamper.tried = true;
    using Compile =
        HRESULT(WINAPI *)(const void *, SIZE_T, const char *, const void *, void *, const char *,
                          const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
    const auto library =
        LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile =
        library ? reinterpret_cast<Compile>(GetProcAddress(library, "D3DCompile")) : nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    if (!compile || FAILED(compile(clamp_source, sizeof clamp_source - 1, "clamp", nullptr, nullptr,
                                   "main", "cs_5_0", 0, 0, &code, &errors))) {
        std::fprintf(stderr, "[Runtime] the bounds of indirect records do not compile: %s\n",
                     errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
        return false;
    }
    D3D12_ROOT_PARAMETER parameters[4]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, 5};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[1].Descriptor = {0, 0};
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[2].Descriptor = {1, 0};
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[3].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC desc{4, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    using Serialize = HRESULT(WINAPI *)(const D3D12_ROOT_SIGNATURE_DESC *,
                                        D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    static const auto serialize = host_d3d12<Serialize>("D3D12SerializeRootSignature");
    ID3DBlob *blob = nullptr;
    if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&clamper.signature));
    if (blob)
        blob->Release();
    if (clamper.signature) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
        state.pRootSignature = clamper.signature;
        state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        device->CreateComputePipelineState(&state, IID_PPV_ARGS(&clamper.pipeline));
    }
    code->Release();
    // the card's memory, in a heap the host's buffers of the title's are not moved out of
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC ring{};
    ring.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ring.Width = clamp_ring;
    ring.Height = ring.DepthOrArraySize = ring.MipLevels = 1;
    ring.SampleDesc.Count = 1;
    ring.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ring.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    using Create = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
    for (auto *&made : clamper.rings)
        original<Create>(device, 27)(device, &heap, D3D12_HEAP_FLAG_NONE, &ring,
                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&made));
    if (!clamper.pipeline || !clamper.rings[0] || !clamper.rings[1])
        std::fprintf(stderr, "[Runtime] indirect records are executed unbounded\n");
    return clamper.pipeline && clamper.rings[0] && clamper.rings[1];
}
void STDMETHODCALLTYPE execute_indirect(void *self, ID3D12CommandSignature *signature, UINT count,
                                        ID3D12Resource *arguments, UINT64 offset,
                                        ID3D12Resource *counts, UINT64 counts_offset) {
    auto *const list = static_cast<ListProxy *>(self);
    if (list->no_pipeline || skipped_work('i'))
        return;
    const auto kinds = argument_kinds(signature);
    if (kinds & 1u << D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)
        count_mesh_draw();
    if (capturing()) // XV_CAPTURE: as many records as at most, of the kinds in the signature
        std::fprintf(
            stderr, "[Capture] ExecuteIndirect %u records of kinds 0x%x, pipeline %p, target %p\n",
            count, kinds, static_cast<void *>(list->pipeline), static_cast<void *>(list->target));
    if (kinds & 1u << D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)
        prepare_dispatch(list);
    if (kinds &
        (1u << D3D12_INDIRECT_ARGUMENT_TYPE_DRAW | 1u << D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED |
         1u << D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
        count_draw(self);
        prepare_draw(list);
    }
    static const bool clamping = [] {
        const auto *const text = std::getenv("XV_D3D_INDIRECT_CLAMP");
        return !text || *text != '0';
    }();
    RecordLayout layout{};
    if (clamping && arguments && count && record_layout(signature, layout) && layout.stride &&
        layout.stride % 4 == 0 && layout.kind <= 10) {
        auto *const host = list->host;
        const int which = host->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : 0;
        const std::uint64_t bytes = (std::uint64_t{count} * layout.stride + 255) & ~255ull;
        ID3D12Resource *ring = nullptr;
        std::uint64_t at = 0;
        {
            const std::lock_guard lock(clamper_mutex);
            if (bytes <= clamp_ring && make_clamper(d3d12_device.load())) {
                if (clamper.next[which] + bytes > clamp_ring)
                    clamper.next[which] = 0;
                at = clamper.next[which];
                clamper.next[which] += bytes;
                ring = clamper.rings[which];
            }
        }
        if (ring) {
            // buffers decay to the common state after each submission: the ring is promoted
            // to unordered access at its first write in a list, and moved after that
            if (list->clamp_ring_used) {
                D3D12_RESOURCE_BARRIER back{};
                back.Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                host->ResourceBarrier(1, &back);
            }
            {
                D3D12_RESOURCE_BARRIER uav{};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                host->ResourceBarrier(1, &uav);
            }
            host->SetPipelineState(clamper.pipeline);
            host->SetComputeRootSignature(clamper.signature);
            const UINT constants[5] = {count, layout.stride, layout.at, layout.kind,
                                       counts ? 1u : 0u};
            host->SetComputeRoot32BitConstants(0, 5, constants, 0);
            host->SetComputeRootShaderResourceView(1, arguments->GetGPUVirtualAddress() + offset);
            host->SetComputeRootShaderResourceView(
                2, counts ? counts->GetGPUVirtualAddress() + counts_offset
                          : arguments->GetGPUVirtualAddress() + offset);
            host->SetComputeRootUnorderedAccessView(3, ring->GetGPUVirtualAddress() + at);
            host->Dispatch((count + 63) / 64, 1, 1);
            D3D12_RESOURCE_BARRIER ready{};
            ready.Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            host->ResourceBarrier(1, &ready);
            list->clamp_ring_used = true;
            // the title's compute state back, as it was before ours
            if (list->drawn)
                host->SetPipelineState(list->drawn);
            // ours is under the host's list's compute signature now: the one that was there
            // goes back, with what was set under it (prepare_dispatch fills ours again)
            if (list->compute_ours_bound)
                host->SetComputeRootSignature(heap_signature(d3d12_device.load()));
            else if (list->compute_root)
                title_compute_back(list);
            prepare_dispatch(list);
            if (kinds & (1u << D3D12_INDIRECT_ARGUMENT_TYPE_DRAW |
                         1u << D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED |
                         1u << D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH))
                prepare_draw(list);
            host->ExecuteIndirect(signature, count, ring, at, counts, counts_offset);
            return;
        }
    }
    host_of(self)->ExecuteIndirect(signature, count, arguments, offset, counts, counts_offset);
}
void STDMETHODCALLTYPE dispatch_mesh(void *self, UINT x, UINT y, UINT z) {
    if (static_cast<ListProxy *>(self)->no_pipeline || skipped_work('m'))
        return;
    ID3D12GraphicsCommandList6 *host = nullptr;
    if (FAILED(host_of(self)->QueryInterface(IID_PPV_ARGS(&host))))
        return;
    count_draw(self);
    count_mesh_draw();
    capture_call(self, "DispatchMesh", x * y * z, 1, 0, 0);
    prepare_draw(static_cast<ListProxy *>(self));
    host->DispatchMesh(x, y, z);
    host->Release();
}
std::mutex rt_as_mutex;
std::set<std::uint64_t> known_as_addresses;
std::map<ID3D12Device *, ID3D12Resource *> empty_tlas_by_device;
struct BuiltAccelerationStructure {
    ID3D12Device *device = nullptr;
    ID3D12Resource *as_buf = nullptr;
    UINT64 size_bytes = 0;
    bool is_tlas = false;
};
std::map<std::uint64_t, BuiltAccelerationStructure> built_as_by_guest_va;
struct RtScratchPool {
    ID3D12Device *device = nullptr;
    ID3D12Resource *ring = nullptr;
    UINT64 ring_size = 0;
    UINT64 next_offset = 0;
};
RtScratchPool rt_scratch_pool;

void note_acceleration_structure_address(std::uint64_t guest_va) {
    if (!guest_va)
        return;
    const std::lock_guard lock(rt_as_mutex);
    known_as_addresses.insert(guest_va);
}
bool is_known_acceleration_structure(std::uint64_t guest_va) {
    if (!guest_va)
        return false;
    const std::lock_guard lock(rt_as_mutex);
    return known_as_addresses.contains(guest_va) || built_as_by_guest_va.contains(guest_va);
}
std::uint64_t empty_tlas_gpu_va(ID3D12Device *device) {
    if (!device)
        device = d3d12_device.load();
    if (!device)
        return 0;
    const std::lock_guard lock(rt_as_mutex);
    if (const auto it = empty_tlas_by_device.find(device); it != empty_tlas_by_device.end())
        return it->second ? it->second->GetGPUVirtualAddress() : 0;

    using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
    using CreateQueueFn =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
    using CreateAllocFn =
        HRESULT(STDMETHODCALLTYPE *)(void *, D3D12_COMMAND_LIST_TYPE, REFIID, void **);
    using CreateListFn = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, D3D12_COMMAND_LIST_TYPE,
                                                      ID3D12CommandAllocator *,
                                                      ID3D12PipelineState *, REFIID, void **);
    using CreateFenceFn =
        HRESULT(STDMETHODCALLTYPE *)(void *, UINT64, D3D12_FENCE_FLAGS, REFIID, void **);

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    using CheckFn = HRESULT(STDMETHODCALLTYPE *)(void *, D3D12_FEATURE, void *, UINT);
    if (FAILED(original<CheckFn>(device, 13)(device, D3D12_FEATURE_D3D12_OPTIONS5, &opts5,
                                             sizeof opts5)) ||
        opts5.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED) {
        empty_tlas_by_device[device] = nullptr;
        return 0;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
    inputs.NumDescs = 0;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    constexpr UINT64 as_size = 256ull * 1024ull;
    constexpr UINT64 scratch_size = 256ull * 1024ull;
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC as_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                      0,
                                      as_size,
                                      1,
                                      1,
                                      1,
                                      DXGI_FORMAT_UNKNOWN,
                                      {1, 0},
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_RESOURCE_DESC scr_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                       0,
                                       scratch_size,
                                       1,
                                       1,
                                       1,
                                       DXGI_FORMAT_UNKNOWN,
                                       {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ID3D12Resource *as_buf = nullptr;
    ID3D12Resource *scr_buf = nullptr;
    ID3D12CommandQueue *q = nullptr;
    ID3D12CommandAllocator *alloc = nullptr;
    ID3D12GraphicsCommandList4 *list4 = nullptr;
    ID3D12Fence *fence = nullptr;
    const D3D12_COMMAND_QUEUE_DESC qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0,
                                         D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    if (SUCCEEDED(original<CreateCommittedFn>(device, 27)(
            device, &default_heap, D3D12_HEAP_FLAG_NONE, &as_desc,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr,
            IID_PPV_ARGS(&as_buf))) &&
        SUCCEEDED(original<CreateCommittedFn>(device, 27)(
            device, &default_heap, D3D12_HEAP_FLAG_NONE, &scr_desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&scr_buf))) &&
        SUCCEEDED(original<CreateQueueFn>(device, 8)(device, &qdesc, IID_PPV_ARGS(&q))) &&
        SUCCEEDED(original<CreateAllocFn>(device, 9)(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(original<CreateListFn>(device, 12)(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     alloc, nullptr, IID_PPV_ARGS(&list4))) &&
        SUCCEEDED(original<CreateFenceFn>(device, 36)(device, 0, D3D12_FENCE_FLAG_NONE,
                                                      IID_PPV_ARGS(&fence)))) {
        D3D12_RESOURCE_BARRIER scr_b{};
        scr_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        scr_b.Transition = {scr_buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list4->ResourceBarrier(1, &scr_b);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.DestAccelerationStructureData = as_buf->GetGPUVirtualAddress();
        build.Inputs = inputs;
        build.ScratchAccelerationStructureData = scr_buf->GetGPUVirtualAddress();
        list4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        D3D12_RESOURCE_BARRIER uav_b{};
        uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_b.UAV.pResource = as_buf;
        list4->ResourceBarrier(1, &uav_b);
        if (SUCCEEDED(list4->Close())) {
            ID3D12CommandList *const cl = list4;
            q->ExecuteCommandLists(1, &cl);
            q->Signal(fence, 1);
            if (HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
                if (SUCCEEDED(fence->SetEventOnCompletion(1, ev)))
                    WaitForSingleObject(ev, 2000);
                CloseHandle(ev);
            }
        }
    } else if (as_buf) {
        as_buf->Release();
        as_buf = nullptr;
    }
    if (fence)
        fence->Release();
    if (list4)
        list4->Release();
    if (alloc)
        alloc->Release();
    if (q)
        q->Release();
    if (scr_buf)
        scr_buf->Release();
    empty_tlas_by_device[device] = as_buf;
    return as_buf ? as_buf->GetGPUVirtualAddress() : 0;
}

namespace {
bool device_supports_raytracing(ID3D12Device *device) {
    if (!device)
        return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    using CheckFn = HRESULT(STDMETHODCALLTYPE *)(void *, D3D12_FEATURE, void *, UINT);
    return SUCCEEDED(original<CheckFn>(device, 13)(device, D3D12_FEATURE_D3D12_OPTIONS5, &opts5,
                                                   sizeof opts5)) &&
           opts5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
}

std::uint64_t lookup_built_as_locked(std::uint64_t guest_va, bool want_tlas) {
    if (!guest_va)
        return 0;
    const std::uint64_t cands[3] = {guest_va, guest_va & ~255ull,
                                    (guest_va << 8) & 0xffff'ffff'ff00ull};
    for (const auto c : cands) {
        if (!c)
            continue;
        if (const auto it = built_as_by_guest_va.find(c); it != built_as_by_guest_va.end() &&
                                                          it->second.as_buf &&
                                                          it->second.is_tlas == want_tlas)
            return it->second.as_buf->GetGPUVirtualAddress();
    }
    return 0;
}

std::uint64_t resolve_rt_buffer_va(std::uint64_t guest_va, std::uint64_t byte_len) {
    if (!guest_va)
        return 0;
    ID3D12Resource *res = nullptr;
    std::uint64_t off = 0, room = 0, tgpu = 0;
    if (buffer_at(guest_va, res, off, room) && res) {
        using Fn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE *)(void *);
        const auto *const vtbl = *reinterpret_cast<const void *const *>(res);
        const auto base_gpu =
            console_vtable_at(vtbl) ? original<Fn>(res, 11)(res) : res->GetGPUVirtualAddress();
        return base_gpu + off;
    }
    if (title_memory_buffer(guest_va, res, off, room, tgpu) && tgpu)
        return tgpu;
    if (byte_len) {
        if (const auto avail = readable_bytes(reinterpret_cast<const void *>(guest_va), byte_len))
            if (const auto copy = ring_copy(reinterpret_cast<const void *>(guest_va), avail))
                return copy;
    }
    return 0;
}

D3D12_GPU_VIRTUAL_ADDRESS
allocate_rt_scratch_locked(ID3D12Device *device, ID3D12GraphicsCommandList4 *list4, UINT64 needed) {
    needed = (std::max<UINT64>(needed, 4096) + 255ull) & ~255ull;
    constexpr UINT64 min_pool = 16ull << 20;
    if (rt_scratch_pool.device != device || !rt_scratch_pool.ring ||
        needed > rt_scratch_pool.ring_size) {
        if (rt_scratch_pool.ring)
            rt_scratch_pool.ring->Release();
        rt_scratch_pool = {device, nullptr, std::max(std::bit_ceil(needed), min_pool), 0};
        const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                       0,
                                       rt_scratch_pool.ring_size,
                                       1,
                                       1,
                                       1,
                                       DXGI_FORMAT_UNKNOWN,
                                       {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE *)(
            void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
            D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
        if (FAILED(original<CreateCommittedFn>(device, 27)(
                device, &default_heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&rt_scratch_pool.ring))) ||
            !rt_scratch_pool.ring) {
            rt_scratch_pool.ring = nullptr;
            return 0;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {rt_scratch_pool.ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list4->ResourceBarrier(1, &b);
    }
    if (rt_scratch_pool.next_offset + needed > rt_scratch_pool.ring_size) {
        D3D12_RESOURCE_BARRIER uav_b{};
        uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_b.UAV.pResource = rt_scratch_pool.ring;
        list4->ResourceBarrier(1, &uav_b);
        rt_scratch_pool.next_offset = 0;
    }
    const auto va = rt_scratch_pool.ring->GetGPUVirtualAddress() + rt_scratch_pool.next_offset;
    rt_scratch_pool.next_offset += needed;
    return va;
}

ID3D12Resource *ensure_built_as_locked(ID3D12Device *device, std::uint64_t guest_va,
                                       UINT64 min_bytes, bool is_tlas) {
    min_bytes = (std::max<UINT64>(min_bytes, 4096) + 255ull) & ~255ull;
    auto &slot = built_as_by_guest_va[guest_va];
    if (slot.device == device && slot.as_buf && slot.size_bytes >= min_bytes) {
        slot.is_tlas = is_tlas;
        return slot.as_buf;
    }
    if (slot.as_buf)
        slot.as_buf->Release();
    slot = {device, nullptr, min_bytes, is_tlas};
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC as_desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                      0,
                                      min_bytes,
                                      1,
                                      1,
                                      1,
                                      DXGI_FORMAT_UNKNOWN,
                                      {1, 0},
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
    if (FAILED(original<CreateCommittedFn>(device, 27)(
            device, &default_heap, D3D12_HEAP_FLAG_NONE, &as_desc,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr,
            IID_PPV_ARGS(&slot.as_buf))))
        slot.as_buf = nullptr;
    return slot.as_buf;
}
} // namespace

std::uint64_t resolve_acceleration_structure_gpu_va(ID3D12Device *device, std::uint64_t guest_va) {
    if (guest_va) {
        const std::lock_guard lock(rt_as_mutex);
        if (const auto built = lookup_built_as_locked(guest_va, true))
            return built;
    }
    return empty_tlas_gpu_va(device);
}

void STDMETHODCALLTYPE ray_tracing_method(void *) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr, "[Runtime] an unsupported ray-tracing call is ignored\n");
        std::fflush(stderr);
    }
}
void STDMETHODCALLTYPE emit_raytracing_postbuild_x(
    void *self, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *desc, UINT count,
    const D3D12_GPU_VIRTUAL_ADDRESS *srcs) {
    if (srcs)
        for (UINT i = 0; i < count; ++i)
            note_acceleration_structure_address(srcs[i]);
    if (desc && desc->DestBuffer && count) {
        const auto dst = desc->DestBuffer;
        std::vector<std::uint64_t> sizes(count, 65536);
        if (srcs) {
            const std::lock_guard lock(rt_as_mutex);
            for (UINT i = 0; i < count; ++i)
                if (const auto it = built_as_by_guest_va.find(srcs[i]);
                    it != built_as_by_guest_va.end() && it->second.size_bytes)
                    sizes[i] = it->second.size_bytes;
        }
        when_run(self, [dst, sizes = std::move(sizes)] {
            for (std::size_t i = 0; i < sizes.size(); ++i) {
                const auto val = sizes[i];
                if (title_memory(dst + i * 8, sizeof val, true))
                    std::memcpy(reinterpret_cast<void *>(dst + i * 8), &val, sizeof val);
            }
        });
    }
}
void STDMETHODCALLTYPE build_raytracing_as_x(
    void *self, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT post_count,
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post) {
    if (!desc || !desc->DestAccelerationStructureData)
        return;
    const auto dest_guest_va = desc->DestAccelerationStructureData;
    note_acceleration_structure_address(dest_guest_va);

    auto *const device = d3d12_device.load();
    UINT64 built_bytes = 65536;
    ID3D12GraphicsCommandList4 *list4 = nullptr;
    if (device && device_supports_raytracing(device) &&
        SUCCEEDED(host_of(self)->QueryInterface(IID_PPV_ARGS(&list4))) && list4) {
        const CopyingFor copying(self);
        auto host_inputs = desc->Inputs;
        host_inputs.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> host_geoms;
        bool valid_inputs = true;
        const bool is_tlas =
            host_inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;

        if (!is_tlas) {
            host_geoms.reserve(host_inputs.NumDescs);
            for (UINT i = 0; i < host_inputs.NumDescs; ++i) {
                const auto *const src_g =
                    host_inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS
                        ? (host_inputs.ppGeometryDescs ? host_inputs.ppGeometryDescs[i] : nullptr)
                        : (host_inputs.pGeometryDescs ? &host_inputs.pGeometryDescs[i] : nullptr);
                if (!src_g) {
                    valid_inputs = false;
                    break;
                }
                auto g = *src_g;
                if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
                    if (g.Triangles.Transform3x4) {
                        g.Triangles.Transform3x4 =
                            resolve_rt_buffer_va(g.Triangles.Transform3x4, 48);
                        if (!g.Triangles.Transform3x4 || (g.Triangles.Transform3x4 & 15ull)) {
                            valid_inputs = false;
                            break;
                        }
                    }
                    if (g.Triangles.IndexFormat != DXGI_FORMAT_UNKNOWN && g.Triangles.IndexCount) {
                        const UINT64 ib_bytes =
                            UINT64{g.Triangles.IndexCount} *
                            (g.Triangles.IndexFormat == DXGI_FORMAT_R16_UINT ? 2ull : 4ull);
                        g.Triangles.IndexBuffer =
                            resolve_rt_buffer_va(g.Triangles.IndexBuffer, ib_bytes);
                        if (!g.Triangles.IndexBuffer) {
                            valid_inputs = false;
                            break;
                        }
                    } else {
                        g.Triangles.IndexBuffer = 0;
                        g.Triangles.IndexCount = 0;
                        g.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
                    }
                    if (g.Triangles.VertexCount) {
                        const UINT64 stride =
                            std::max<UINT64>(g.Triangles.VertexBuffer.StrideInBytes, 4ull);
                        g.Triangles.VertexBuffer.StartAddress =
                            resolve_rt_buffer_va(g.Triangles.VertexBuffer.StartAddress,
                                                 UINT64{g.Triangles.VertexCount} * stride);
                        if (!g.Triangles.VertexBuffer.StartAddress) {
                            valid_inputs = false;
                            break;
                        }
                    }
                } else if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
                    if (g.AABBs.AABBCount) {
                        const UINT64 stride = std::max<UINT64>(g.AABBs.AABBs.StrideInBytes, 24ull);
                        g.AABBs.AABBs.StartAddress = resolve_rt_buffer_va(
                            g.AABBs.AABBs.StartAddress, UINT64{g.AABBs.AABBCount} * stride);
                        if (!g.AABBs.AABBs.StartAddress) {
                            valid_inputs = false;
                            break;
                        }
                    }
                }
                host_geoms.push_back(g);
            }
            host_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            host_inputs.pGeometryDescs = host_geoms.data();
        } else if (host_inputs.NumDescs > 0) {
            if (!host_inputs.InstanceDescs ||
                host_inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS) {
                host_inputs.NumDescs = 0;
                host_inputs.InstanceDescs = 0;
            } else {
                const UINT64 inst_bytes =
                    UINT64{host_inputs.NumDescs} * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
                if (readable_bytes(reinterpret_cast<const void *>(host_inputs.InstanceDescs),
                                   inst_bytes) >= inst_bytes) {
                    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> insts(host_inputs.NumDescs);
                    std::memcpy(insts.data(),
                                reinterpret_cast<const void *>(host_inputs.InstanceDescs),
                                static_cast<std::size_t>(inst_bytes));
                    {
                        const std::lock_guard lock(rt_as_mutex);
                        for (auto &inst : insts)
                            inst.AccelerationStructure =
                                lookup_built_as_locked(inst.AccelerationStructure, false);
                    }
                    const auto copied_va = ring_copy(insts.data(), inst_bytes);
                    if (copied_va) {
                        host_inputs.InstanceDescs = copied_va;
                    } else {
                        host_inputs.NumDescs = 0;
                        host_inputs.InstanceDescs = 0;
                    }
                } else {
                    host_inputs.NumDescs = 0;
                    host_inputs.InstanceDescs = 0;
                }
            }
        } else {
            host_inputs.InstanceDescs = 0;
        }

        if (valid_inputs) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
            using PrebuildFn = void(STDMETHODCALLTYPE *)(
                void *, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *);
            original<PrebuildFn>(device, 63)(device, &host_inputs, &prebuild);
            if (prebuild.ResultDataMaxSizeInBytes) {
                const std::lock_guard lock(rt_as_mutex);
                auto *const as_buf = ensure_built_as_locked(
                    device, dest_guest_va, prebuild.ResultDataMaxSizeInBytes, is_tlas);
                const auto scratch_va =
                    allocate_rt_scratch_locked(device, list4, prebuild.ScratchDataSizeInBytes);
                if (as_buf && scratch_va) {
                    built_bytes = prebuild.ResultDataMaxSizeInBytes;
                    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
                    build.DestAccelerationStructureData = as_buf->GetGPUVirtualAddress();
                    build.Inputs = host_inputs;
                    build.ScratchAccelerationStructureData = scratch_va;
                    list4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
                    D3D12_RESOURCE_BARRIER uav_b{};
                    uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav_b.UAV.pResource = as_buf;
                    list4->ResourceBarrier(1, &uav_b);
                }
            }
        }
        list4->Release();
    }

    if (post && post_count) {
        for (UINT i = 0; i < post_count; ++i) {
            if (const auto dst = post[i].DestBuffer) {
                when_run(self, [dst, built_bytes] {
                    if (title_memory(dst, sizeof built_bytes, true))
                        std::memcpy(reinterpret_cast<void *>(dst), &built_bytes,
                                    sizeof built_bytes);
                });
            }
        }
    }
}
void STDMETHODCALLTYPE copy_raytracing_as_x(void *self, D3D12_GPU_VIRTUAL_ADDRESS dest,
                                            D3D12_GPU_VIRTUAL_ADDRESS src, UINT) {
    note_acceleration_structure_address(dest);
    note_acceleration_structure_address(src);
    auto *const device = d3d12_device.load();
    ID3D12GraphicsCommandList4 *list4 = nullptr;
    if (!device || !dest || !src || FAILED(host_of(self)->QueryInterface(IID_PPV_ARGS(&list4))) ||
        !list4)
        return;
    {
        const std::lock_guard lock(rt_as_mutex);
        const auto sit = built_as_by_guest_va.find(src);
        if (sit != built_as_by_guest_va.end() && sit->second.as_buf) {
            const UINT64 sz = sit->second.size_bytes;
            const bool is_tlas = sit->second.is_tlas;
            auto *const src_buf = sit->second.as_buf;
            if (auto *const dst_buf = ensure_built_as_locked(device, dest, sz, is_tlas)) {
                list4->CopyRaytracingAccelerationStructure(
                    dst_buf->GetGPUVirtualAddress(), src_buf->GetGPUVirtualAddress(),
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
                D3D12_RESOURCE_BARRIER uav_b{};
                uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav_b.UAV.pResource = dst_buf;
                list4->ResourceBarrier(1, &uav_b);
            }
        }
    }
    list4->Release();
}
void when_run(void *self, std::function<void()> work) {
    {
        const std::lock_guard lock(proxy_mutex);
        if (!list_proxies.contains(self)) {
            work();
            return;
        }
    }
    static_cast<ListProxy *>(self)->on_memory.push_back(std::move(work));
}
template <class Value> void write_value(std::uint64_t destination, Value value) {
    if (title_memory(destination, sizeof value, true))
        std::memcpy(reinterpret_cast<void *>(destination), &value, sizeof value);
}
std::uint64_t host_clock() {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}
void record_memory_write(void *self, std::uint64_t destination) {
    if (!destination)
        return;
    const std::lock_guard lock(proxy_mutex);
    if (list_proxies.contains(self))
        static_cast<ListProxy *>(self)->memory_writes.push_back(destination & ~7ull);
}
void STDMETHODCALLTYPE write_64_bottom_of_pipe(void *self, std::uint64_t destination,
                                               std::uint64_t value, UINT, UINT flags) {
    record_memory_write(self, destination);
    when_run(self, [=] { write_value(destination, flags & 3 ? host_clock() : value); });
}
void STDMETHODCALLTYPE write_64_bottom_of_pipe_2x(void *self, std::uint64_t destination,
                                                  std::uint64_t value, UINT, UINT, UINT flags) {
    record_memory_write(self, destination);
    when_run(self, [=] { write_value(destination, flags & 3 ? host_clock() : value); });
}
void STDMETHODCALLTYPE write_32_bottom_of_pipe(void *self, std::uint64_t destination, UINT value,
                                               UINT, UINT) {
    record_memory_write(self, destination);
    when_run(self, [=] { write_value(destination, value); });
}
void STDMETHODCALLTYPE write_64_top_of_pipe(void *self, std::uint64_t destination,
                                            std::uint64_t value, UINT flags) {
    record_memory_write(self, destination);
    when_run(self, [=] { write_value(destination, flags & 12 ? host_clock() : value); });
}
void STDMETHODCALLTYPE write_32(void *self, std::uint64_t destination, UINT value, UINT) {
    record_memory_write(self, destination);
    when_run(self, [=] { write_value(destination, value); });
}
void STDMETHODCALLTYPE copy_memory(void *self, std::uint64_t destination, std::uint64_t source,
                                   std::uint64_t size, UINT) {
    when_run(self, [=] {
        if (title_memory(destination, size, true) && title_memory(source, size, false))
            std::memmove(reinterpret_cast<void *>(destination),
                         reinterpret_cast<const void *>(source), static_cast<std::size_t>(size));
    });
}
void fill_memory(std::uint64_t destination, std::uint64_t size, const void *value,
                 std::size_t width) {
    if (!title_memory(destination, size, true))
        return;
    auto *const bytes = reinterpret_cast<std::uint8_t *>(destination);
    for (std::uint64_t at = 0; at + width <= size; at += width)
        std::memcpy(bytes + at, value, width);
}
void STDMETHODCALLTYPE fill_memory_32(void *self, std::uint64_t destination, std::uint64_t size,
                                      UINT value, UINT) {
    when_run(self, [=] { fill_memory(destination, size, &value, sizeof value); });
}
void STDMETHODCALLTYPE fill_memory_64(void *self, std::uint64_t destination, std::uint64_t size,
                                      std::uint64_t value, UINT) {
    when_run(self, [=] { fill_memory(destination, size, &value, sizeof value); });
}
void STDMETHODCALLTYPE fill_memory_128(void *self, std::uint64_t destination, std::uint64_t size,
                                       const UINT *value, UINT) {
    if (!value)
        return;
    const std::array<UINT, 4> words{value[0], value[1], value[2], value[3]};
    when_run(self, [=] { fill_memory(destination, size, words.data(), sizeof words); });
}
void STDMETHODCALLTYPE write_buffer_immediate(
    void *self, UINT count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameters,
    const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes) {
    std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> host;
    std::vector<D3D12_WRITEBUFFERIMMEDIATE_MODE> host_modes;
    for (UINT i = 0; parameters && i < count; ++i) {
        std::uint64_t explicit_gpu = 0;
        {
            const std::lock_guard lock(buffer_mutex);
            if (const auto found = mapped_at.upper_bound(parameters[i].Dest);
                found != mapped_at.begin() && parameters[i].Dest < std::prev(found)->second.end)
                explicit_gpu =
                    std::prev(found)->second.gpu + (parameters[i].Dest - std::prev(found)->first);
            else if (const auto found = buffers_at.upper_bound(parameters[i].Dest);
                     found != buffers_at.begin() &&
                     parameters[i].Dest < std::prev(found)->second.end)
                explicit_gpu = parameters[i].Dest;
        }
        if (explicit_gpu) {
            host.push_back({explicit_gpu, parameters[i].Value});
            if (modes)
                host_modes.push_back(modes[i]);
        }
        if (!explicit_gpu || explicit_gpu != parameters[i].Dest) {
            record_memory_write(self, parameters[i].Dest);
            when_run(self, [destination = parameters[i].Dest, value = parameters[i].Value] {
                write_value(destination, value);
            });
        }
    }
    ID3D12GraphicsCommandList2 *list = nullptr;
    if (host.empty() || FAILED(host_of(self)->QueryInterface(IID_PPV_ARGS(&list))))
        return;
    list->WriteBufferImmediate(static_cast<UINT>(host.size()), host.data(),
                               modes ? host_modes.data() : nullptr);
    list->Release();
}
void STDMETHODCALLTYPE flush_pipeline_x(void *self, UINT, std::uint64_t, std::uint64_t) {
    constexpr auto written = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                             D3D12_BARRIER_ACCESS_STREAM_OUTPUT | D3D12_BARRIER_ACCESS_COPY_DEST;
    constexpr auto read = written | D3D12_BARRIER_ACCESS_VERTEX_BUFFER |
                          D3D12_BARRIER_ACCESS_CONSTANT_BUFFER | D3D12_BARRIER_ACCESS_INDEX_BUFFER |
                          D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
                          D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT | D3D12_BARRIER_ACCESS_COPY_SOURCE;
    const D3D12_GLOBAL_BARRIER all{D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, written, read};
    D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_GLOBAL, 1};
    group.pGlobalBarriers = &all;
    enhanced_barriers(self, 1, &group);
}
bool barrier_groups(std::uint64_t count, std::uint64_t address) {
    if (!count || count > 256 || !address)
        return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) ||
        info.State != MEM_COMMIT || info.Protect & (PAGE_NOACCESS | PAGE_GUARD) ||
        address + count * sizeof(D3D12_BARRIER_GROUP) >
            reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize)
        return false;
    const auto *const groups = reinterpret_cast<const D3D12_BARRIER_GROUP *>(address);
    return std::all_of(groups, groups + count, [](const D3D12_BARRIER_GROUP &group) {
        return group.Type <= D3D12_BARRIER_TYPE_BUFFER && group.NumBarriers <= 4096 &&
               (!group.NumBarriers || group.pGlobalBarriers);
    });
}
void *list_memory(std::uint64_t size, std::uint64_t alignment) {
    constexpr std::uint64_t ring_size = 256ull << 20;
    static auto *const ring =
        static_cast<std::uint8_t *>(modules::allocate_aligned(ring_size, 1 << 16, nullptr));
    static std::mutex ring_mutex;
    static std::uint64_t at = 0;
    if (!ring || !size || size > ring_size / 4 || alignment > (1 << 16) ||
        alignment & (alignment - 1))
        return nullptr;
    const std::lock_guard lock(ring_mutex);
    at = (at + std::max<std::uint64_t>(alignment, 1) - 1) &
         ~(std::max<std::uint64_t>(alignment, 1) - 1);
    if (at + size > ring_size)
        at = 0;
    auto *const memory = ring + at;
    at += size;
    return memory;
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE barrier_by_layout(void *self, std::uint64_t count,
                                                  std::uint64_t groups) {
    if (barrier_groups(count, groups)) {
        enhanced_barriers(self, static_cast<UINT32>(count),
                          reinterpret_cast<const D3D12_BARRIER_GROUP *>(groups));
        return 0;
    }
    // memory among the commands
    if (groups && groups <= (1 << 16) && !(groups & (groups - 1)))
        return reinterpret_cast<std::uint64_t>(list_memory(count, groups));
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(
            stderr,
            "[Runtime] unimplemented Direct3D 12 call: command list slot %zu (%llx, %llx), "
            "which is no barrier\n",
            Index, static_cast<unsigned long long>(count), static_cast<unsigned long long>(groups));
        std::fflush(stderr);
    }
    return 0;
}
void STDMETHODCALLTYPE wait_32(void *self, std::uint64_t address, UINT, UINT value) {
    auto *const list = static_cast<ListProxy *>(self);
    list->waits_memory = true;
    list->memory_waits.push_back({address, value});
}
void STDMETHODCALLTYPE wait_64(void *self, std::uint64_t address, UINT, std::uint64_t value) {
    auto *const list = static_cast<ListProxy *>(self);
    list->waits_memory = true;
    list->memory_waits.push_back({address, value});
}
HRESULT STDMETHODCALLTYPE reset_list_x(void *self, ID3D12CommandAllocator *allocator,
                                       ID3D12PipelineState *state, UINT) {
    return reset_list(self, allocator, state);
}
void STDMETHODCALLTYPE resource_barrier_x(void *self, UINT count,
                                          const D3D12_RESOURCE_BARRIER *barriers, UINT,
                                          std::uint64_t *actions) {
    if (actions)
        *actions = 0;
    resource_barrier(self, count, barriers);
}
void STDMETHODCALLTYPE set_front_back_stencil_ref(void *self, UINT front, UINT back) {
    ID3D12GraphicsCommandList8 *list8 = nullptr;
    if (SUCCEEDED(host_of(self)->QueryInterface(IID_PPV_ARGS(&list8)))) {
        list8->OMSetFrontAndBackStencilRef(front, back);
        list8->Release();
        return;
    }
    host_of(self)->OMSetStencilRef(front);
}
void *STDMETHODCALLTYPE allocate_from_command_allocator_x(void *, UINT size, UINT alignment) {
    return list_memory(size, alignment ? alignment : 16u);
}
HRESULT STDMETHODCALLTYPE list_ok_x(void *) { return S_OK; }
void configure_lists() {
    map_list_slots();
    list_vtable[60] = reinterpret_cast<Slot>(&copy_memory);
    list_vtable[61] = reinterpret_cast<Slot>(&fill_memory_32);
    list_vtable[62] = reinterpret_cast<Slot>(&fill_memory_64);
    list_vtable[63] = reinterpret_cast<Slot>(&fill_memory_128);
    list_vtable[69] = reinterpret_cast<Slot>(&write_32_bottom_of_pipe);
    list_vtable[70] = reinterpret_cast<Slot>(&write_64_bottom_of_pipe);
    list_vtable[71] = reinterpret_cast<Slot>(&wait_32);
    list_vtable[72] = reinterpret_cast<Slot>(&wait_64);
    list_vtable[88] = list_vtable[90] = reinterpret_cast<Slot>(&write_32);
    list_vtable[89] = reinterpret_cast<Slot>(&write_64_top_of_pipe);
    const auto ignore = [](std::initializer_list<std::size_t> slots) {
        for (const auto slot : slots)
            list_vtable[slot] = reinterpret_cast<Slot>(&ignored_list_method);
    };
    list_vtable[console == Target::durango ? 110 : 111] =
        reinterpret_cast<Slot>(&write_buffer_immediate);
    list_vtable[83] = reinterpret_cast<Slot>(&copy_texture_region_x);
    list_vtable[59] = reinterpret_cast<Slot>(&execute_indirect);
    // SetPredicationBufferX: nothing is drawn by a predicate here
    ignore({85});
    // ID3D12GraphicsCommandList7::Barrier, in the lists of a title built with a later kit
    list_vtable[144] = reinterpret_cast<Slot>(&barrier_by_layout<144>);
    list_vtable[146] = reinterpret_cast<Slot>(&barrier_by_layout<146>);
    if (std::getenv("XV_D3D_NO_QUERIES"))
        ignore({28, 29, 30});
    if (console == Target::durango) {
        // PrefetchMemoryX and PrefetchPipelineStateX
        ignore({98, 99});
        list_vtable[74] = reinterpret_cast<Slot>(&execute_indirect_bundle);
        list_vtable[91] = reinterpret_cast<Slot>(&indirect_bundle_size);
        list_vtable[92] = reinterpret_cast<Slot>(&store_indirect_bundle);
        return;
    }
    list_vtable[98] = reinterpret_cast<Slot>(&dispatch_mesh_x);
    list_vtable[127] = reinterpret_cast<Slot>(&dispatch_mesh);
    list_vtable[117] = reinterpret_cast<Slot>(&emit_raytracing_postbuild_x);
    list_vtable[118] = reinterpret_cast<Slot>(&build_raytracing_as_x);
    list_vtable[119] = reinterpret_cast<Slot>(&copy_raytracing_as_x);
    for (std::size_t slot = 120; slot <= 121; ++slot)
        list_vtable[slot] = reinterpret_cast<Slot>(&ray_tracing_method);
    list_vtable[128] = reinterpret_cast<Slot>(&ray_tracing_method);
    ignore({131, 132});
    list_vtable[130] = reinterpret_cast<Slot>(&flush_pipeline_x);
    list_vtable[135] = reinterpret_cast<Slot>(&write_32_bottom_of_pipe);
    list_vtable[136] = reinterpret_cast<Slot>(&write_64_bottom_of_pipe_2x);
    list_vtable[137] = reinterpret_cast<Slot>(&reset_list_x);
    list_vtable[138] = reinterpret_cast<Slot>(&resource_barrier_x);
    list_vtable[142] = list_vtable[147] = reinterpret_cast<Slot>(&list_ok_x);
    list_vtable[145] = reinterpret_cast<Slot>(&set_front_back_stencil_ref);
    list_vtable[146] = reinterpret_cast<Slot>(&barrier_by_layout<146>);
    list_vtable[148] = reinterpret_cast<Slot>(&allocate_from_command_allocator_x);
    list_vtable[149] = reinterpret_cast<Slot>(&list_ok_x);
    // DriverHintX, the counters, and the binning of primitive batches
    ignore({99, 100, 101, 102, 103, 104, 129, 133, 134, 139, 140, 141, 143});
    list_vtable[113] = reinterpret_cast<Slot>(&begin_render_pass);
}
template <std::size_t Index>
std::uint64_t STDMETHODCALLTYPE checked_list_method(void *self, std::uint64_t a, std::uint64_t b,
                                                    std::uint64_t c, std::uint64_t d,
                                                    std::uint64_t e, std::uint64_t f,
                                                    std::uint64_t g, std::uint64_t h,
                                                    std::uint64_t i, std::uint64_t j) {
    // XV_D3D_SKIP=<slot>[,<slot>...]: those methods of a list do nothing, to tell which of
    // them the host drops the device for
    static const bool skipped = [] {
        const char *text = std::getenv("XV_D3D_SKIP");
        for (char *end = nullptr; text && *text; text = *end ? end + 1 : end) {
            const auto slot = std::strtoull(text, &end, 10);
            if (end == text)
                break;
            if (slot == Index)
                return true;
        }
        return false;
    }();
    if (skipped)
        return 0;
    const auto result =
        reinterpret_cast<Raw>(layout_list_vtable[Index])(self, a, b, c, d, e, f, g, h, i, j);
    lost_check("list method", Index, _ReturnAddress(), self);
    return result;
}
template <std::size_t... Index>
std::array<Slot, list_slots> checked_list_vtable_of(std::index_sequence<Index...>) {
    return {reinterpret_cast<Slot>(&checked_list_method<Index>)...};
}
std::array<Slot, list_slots> checked_list_vtable =
    checked_list_vtable_of(std::make_index_sequence<list_slots>{});
void *make_list_proxy(List *host, UINT title_type) {
    auto *const proxy = new ListProxy{};
    // the slots both layouts share, as they are now
    static const bool filled = [] {
        std::copy_n(list_vtable.begin(), 59, layout_list_vtable.begin());
        return true;
    }();
    static_cast<void>(filled);
    proxy->vtable = layout_list_vtable.data();
    if (std::getenv("XV_D3D_LOST")) {
        for (std::size_t slot = 0; slot < 3; ++slot)
            checked_list_vtable[slot] = layout_list_vtable[slot];
        proxy->vtable = checked_list_vtable.data();
    }
    proxy->host = host;
    proxy->references = 1;
    proxy->title_type = title_type == UINT_MAX ? static_cast<UINT>(host->GetType()) : title_type;
    // an Xbox One title's bundle may be one it keeps in its memory (indirect_bundle.cpp)
    if (console == Target::durango && proxy->title_type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
        proxy->vtable = recorded_list_vtable.data();
    const std::lock_guard lock(proxy_mutex);
    list_proxies.insert(proxy);
    return proxy;
}
bool title_memory(std::uint64_t address, std::uint64_t size, bool write) {
    if (address && size)
        modules::materialize_title_memory(
            static_cast<std::uintptr_t>(address),
            static_cast<std::size_t>(std::min<std::uint64_t>(size, 64ull << 20)));
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) ||
        info.State != MEM_COMMIT)
        return false;
    const auto end = reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
    const DWORD writable = PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY;
    const DWORD readable = writable | PAGE_READONLY | PAGE_EXECUTE_READ;
    return address + size <= end && (info.Protect & (write ? writable : readable));
}
// All of a range of the title's memory is there. A page that follows what the title writes
// (track_placement) may be read-only for now, and is still written to like any other.
bool committed_memory(std::uint64_t address, std::uint64_t size) {
    for (const auto end = address + size; address && address < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) ||
            info.State != MEM_COMMIT || info.Protect & (PAGE_NOACCESS | PAGE_GUARD))
            return false;
        address = reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
    }
    return address != 0;
}
template <std::size_t Index>
HRESULT STDMETHODCALLTYPE unknown_dma_method(void *, std::uint64_t a, std::uint64_t b) {
    if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] unimplemented Direct3D 12 call: DMA list slot %zu (%llx, %llx) "
                     "from %s\n",
                     Index, a, b, detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    return E_NOTIMPL;
}
HRESULT STDMETHODCALLTYPE dma_ok(void *) { return S_OK; }
UINT STDMETHODCALLTYPE dma_type(void *) { return dma_list_type; }
HRESULT STDMETHODCALLTYPE dma_device(void *self, REFIID iid, void **device) {
    return host_of(self)->GetDevice(iid, device);
}
HRESULT STDMETHODCALLTYPE dma_reset(void *self, ID3D12CommandAllocator *, ID3D12PipelineState *) {
    auto *const list = static_cast<DmaProxy *>(self);
    list->on_memory.clear();
    list->broken = false;
    const bool still_inflight =
        list->inflight_fence && list->inflight_fence->GetCompletedValue() < list->inflight_value;
    if (!still_inflight) {
        if (list->allocator)
            list->allocator->Reset();
        return list->host->Reset(list->allocator, nullptr);
    }
    ID3D12Device *device = nullptr;
    if (FAILED(list->host->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return E_FAIL;
    ID3D12GraphicsCommandList *reused_host = nullptr;
    ID3D12CommandAllocator *reused_alloc = nullptr;
    {
        const std::lock_guard lock(retired_list_mutex);
        for (auto it = retired_host_lists.begin(); it != retired_host_lists.end(); ++it) {
            if (it->device == device && it->allocator &&
                (!it->fence || it->fence->GetCompletedValue() >= it->value)) {
                reused_host = it->host;
                reused_alloc = it->allocator;
                if (it->fence)
                    it->fence->Release();
                retired_host_lists.erase(it);
                break;
            }
        }
        retired_host_lists.push_back({device, D3D12_COMMAND_LIST_TYPE_DIRECT, list->host,
                                      list->allocator, list->inflight_fence, list->inflight_value});
        list->inflight_fence = nullptr;
        list->inflight_value = 0;
    }
    if (reused_host && reused_alloc) {
        reused_alloc->Reset();
        if (SUCCEEDED(reused_host->Reset(reused_alloc, nullptr))) {
            list->host = reused_host;
            list->allocator = reused_alloc;
            device->Release();
            return S_OK;
        }
        reused_host->Release();
        reused_alloc->Release();
    }
    ID3D12CommandAllocator *new_alloc = nullptr;
    ID3D12GraphicsCommandList *new_host = nullptr;
    HRESULT hr =
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&new_alloc));
    if (SUCCEEDED(hr))
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, new_alloc, nullptr,
                                       IID_PPV_ARGS(&new_host));
    device->Release();
    if (SUCCEEDED(hr) && new_alloc && new_host) {
        list->allocator = new_alloc;
        list->host = new_host;
        return S_OK;
    }
    if (new_host)
        new_host->Release();
    if (new_alloc)
        new_alloc->Release();
    list->broken = true;
    return hr;
}
void STDMETHODCALLTYPE dma_copy_buffer(void *self, ID3D12Resource *target, UINT64 target_offset,
                                       ID3D12Resource *source, UINT64 source_offset, UINT64 bytes) {
    host_of(self)->CopyBufferRegion(target, target_offset, source, source_offset, bytes);
}
void STDMETHODCALLTYPE dma_copy_texture(void *self, const D3D12_TEXTURE_COPY_LOCATION *target,
                                        UINT x, UINT y, UINT z,
                                        const D3D12_TEXTURE_COPY_LOCATION *source,
                                        const D3D12_BOX *box) {
    // as copy_texture_region, for a texture without its first levels
    D3D12_TEXTURE_COPY_LOCATION ends[2];
    for (auto *const end : {&target, &source})
        if (*end && (*end)->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
            dropped_of((*end)->pResource).levels) {
            auto &copy = ends[end == &target ? 0 : 1];
            copy = **end;
            copy.SubresourceIndex = host_subresource(copy.pResource, copy.SubresourceIndex);
            if (copy.SubresourceIndex == no_subresource)
                return;
            *end = &copy;
        }
    host_of(self)->CopyTextureRegion(target, x, y, z, source, box);
}
void STDMETHODCALLTYPE dma_copy_resource(void *self, ID3D12Resource *target,
                                         ID3D12Resource *source) {
    // the host copies only between textures of one size
    if (dropped_of(target).levels != dropped_of(source).levels)
        return;
    host_of(self)->CopyResource(target, source);
}
void STDMETHODCALLTYPE dma_last_error(void *self, std::uint64_t target) {
    write_32(self, target, 0, 0);
}
// Slot 27, as Forza Horizon 4 calls it for the files it unpacks (image+0x2bae0b0): a place
// for the result, a zlib stream (RFC 1950, with a window of 4 KB in every one seen) and the
// stream's length. The title reads the result once the list has run, after it has asked
// for the last error (slot 26).
void STDMETHODCALLTYPE dma_inflate(void *self, std::uint64_t destination, std::uint64_t source,
                                   std::uint64_t bytes) {
    when_run(self, [=] {
        std::vector<std::uint8_t> plain;
        const bool readable = committed_memory(source, bytes);
        const bool inflated =
            readable && modules::inflate_zlib({reinterpret_cast<const std::uint8_t *>(source),
                                               static_cast<std::size_t>(bytes)},
                                              plain, std::size_t{64} << 20);
        if (!inflated || !committed_memory(destination, plain.size())) {
            if (static std::atomic<int> shown{0}; shown++ < 8) {
                std::uint32_t start[2]{};
                if (readable)
                    std::memcpy(start, reinterpret_cast<const void *>(source),
                                static_cast<std::size_t>(std::min<std::uint64_t>(bytes, 8)));
                std::fprintf(stderr,
                             "[Runtime] a DMA list could not inflate %llu bytes at %llx (%s, "
                             "%08x %08x) to %llx: %zu bytes came out%s\n",
                             bytes, source, readable ? "readable" : "not readable", start[0],
                             start[1], destination, plain.size(),
                             inflated ? ", which have no room there" : "");
                std::fflush(stderr);
            }
            return;
        }
        std::memcpy(reinterpret_cast<void *>(destination), plain.data(), plain.size());
    });
}
void STDMETHODCALLTYPE dma_nothing(void *) {}
const std::array<Slot, dma_slots> dma_vtable = [] {
    std::array<Slot, dma_slots> vtable{};
    const auto fill = [&]<std::size_t... Index>(std::index_sequence<Index...>) {
        ((vtable[Index] = reinterpret_cast<Slot>(&unknown_dma_method<Index>)), ...);
    };
    fill(std::make_index_sequence<dma_slots>{});
    const auto set = [&](std::size_t slot, auto *function) {
        vtable[slot] = reinterpret_cast<Slot>(function);
    };
    set(0, &list_query);
    set(1, &list_add_ref);
    set(2, &list_release);
    for (const std::size_t named : {3, 4, 5, 6}) // private data and the name
        set(named, &dma_ok);
    set(7, &dma_device);
    set(8, &dma_type);
    set(9, &close_list);
    set(10, &dma_reset);
    set(11, &dma_copy_buffer);
    set(12, &copy_texture_region);
    set(13, &dma_copy_resource);
    set(15, &resource_barrier);
    // queries and markers count nothing here; a wait is over when the list is run, as the
    // value it waits for was written by then (when_run); packets for the hardware and the
    // kickoff have nothing to go to
    for (const std::size_t ignored : {16, 17, 18, 19, 20, 21, 25, 30, 31})
        set(ignored, &dma_nothing);
    set(22, &copy_memory);
    set(23, &fill_memory_32);
    set(24, &write_64_bottom_of_pipe);
    set(26, &dma_last_error);
    set(27, &dma_inflate);
    return vtable;
}();
HRESULT make_dma_list(ID3D12Device *device, void **list) {
    auto *const proxy = new DmaProxy{};
    auto result = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&proxy->allocator));
    if (SUCCEEDED(result))
        result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, proxy->allocator,
                                           nullptr, IID_PPV_ARGS(&proxy->host));
    if (FAILED(result)) {
        delete proxy;
        return result;
    }
    proxy->vtable = const_cast<Slot *>(dma_vtable.data());
    proxy->references = 1;
    proxy->is_dma = true;
    const std::lock_guard lock(proxy_mutex);
    list_proxies.insert(proxy);
    *list = proxy;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE create_command_list(ID3D12Device *self, const UINT *desc,
                                              ID3D12CommandAllocator *allocator,
                                              ID3D12PipelineState *state, REFIID, void **list) {
    if (!desc || !list)
        return E_INVALIDARG;
    if (desc[0] == dma_list_type) {
        const auto result = make_dma_list(self, list);
        if (std::getenv("XV_D3D_TRACE"))
            std::fprintf(stderr, "[Runtime] CreateCommandListX DMA (%u, 0x%x, 0x%x) -> %p\n",
                         desc[0], desc[1], desc[2], SUCCEEDED(result) ? *list : nullptr);
        return result;
    }
    List *host = nullptr;
    HRESULT result;
    {
        const AsHostObject host_allocator(allocator);
        result = self->CreateCommandList(desc[2], host_list_type(desc[0]), allocator,
                                         host_pipeline(state), IID_PPV_ARGS(&host));
    }
    *list = SUCCEEDED(result) ? make_list_proxy(host, desc[0]) : nullptr;
    if (std::getenv("XV_D3D_TRACE"))
        std::fprintf(stderr,
                     "[Runtime] CreateCommandListX type %u flags 0x%x nodes 0x%x allocator %p -> "
                     "%p (host %p): 0x%08lx\n",
                     desc[0], desc[1], desc[2], static_cast<void *>(allocator),
                     SUCCEEDED(result) ? *list : nullptr, static_cast<void *>(host),
                     static_cast<unsigned long>(result));
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Runtime] CreateCommandListX type %u flags 0x%x nodes 0x%x allocator %p: "
                     "0x%08lx\n",
                     desc[0], desc[1], desc[2], static_cast<void *>(allocator),
                     static_cast<unsigned long>(result));
        report_messages();
    }
    return result;
}
float small_float(std::uint32_t bits, int mantissa, int bias) {
    // no sign, no infinity and no NaN; an exponent of 0 is a denormal
    const auto fraction =
        static_cast<float>(bits & ((1u << mantissa) - 1)) / static_cast<float>(1u << mantissa);
    const auto exponent = static_cast<int>(bits >> mantissa);
    return exponent ? std::ldexp(1.0f + fraction, exponent - bias) : std::ldexp(fraction, 1 - bias);
}
std::uint16_t half(float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const std::uint32_t sign = bits >> 16 & 0x8000;
    const int exponent = static_cast<int>(bits >> 23 & 0xff) - 112;
    // nothing these formats hold is below the smallest normal half but 0
    if (exponent <= 0)
        return static_cast<std::uint16_t>(sign);
    const std::uint32_t rounded =
        (static_cast<std::uint32_t>(exponent) << 10 | (bits >> 13 & 0x3ff)) + (bits >> 12 & 1);
    return static_cast<std::uint16_t>(sign | std::min<std::uint32_t>(rounded, 0x7bff));
}
bool convert_row(DXGI_FORMAT format, const std::uint8_t *source, std::uint8_t *target, UINT width) {
    std::uint32_t texel = 0;
    switch (static_cast<int>(format)) {
    case XBOX_DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT:
    case XBOX_DXGI_FORMAT_R10G10B10_6E4_A2_FLOAT: {
        // 7 bits of mantissa and 3 of exponent, or 6 and 4
        const int mantissa = format == XBOX_DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT ? 7 : 6;
        const int bias = format == XBOX_DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT ? 3 : 7;
        for (UINT x = 0; x < width; ++x) {
            std::memcpy(&texel, source + x * 4, 4);
            const std::uint16_t texels[]{half(small_float(texel & 0x3ff, mantissa, bias)),
                                         half(small_float(texel >> 10 & 0x3ff, mantissa, bias)),
                                         half(small_float(texel >> 20 & 0x3ff, mantissa, bias)),
                                         half(static_cast<float>(texel >> 30) / 3)};
            std::memcpy(target + x * 8, texels, 8);
        }
        return true;
    }
    case XBOX_DXGI_FORMAT_R10G10B10_SNORM_A2_UNORM:
        for (UINT x = 0; x < width; ++x) {
            std::memcpy(&texel, source + x * 4, 4);
            const auto channel = [&](int shift) {
                const auto value = static_cast<std::int32_t>(texel << (22 - shift)) >> 22;
                return static_cast<std::int16_t>(
                    std::lround(std::max(static_cast<float>(value) / 511, -1.0f) * 32767));
            };
            const std::int16_t texels[]{channel(0), channel(10), channel(20),
                                        static_cast<std::int16_t>(std::lround(
                                            static_cast<float>(texel >> 30) / 3 * 32767))};
            std::memcpy(target + x * 8, texels, 8);
        }
        return true;
    case XBOX_DXGI_FORMAT_R4G4_UNORM:
        for (UINT x = 0; x < width; ++x) {
            target[x * 2] = static_cast<std::uint8_t>((source[x] & 15) * 17);
            target[x * 2 + 1] = static_cast<std::uint8_t>((source[x] >> 4) * 17);
        }
        return true;
    default:
        return false;
    }
}
} // namespace impl

std::size_t built_acceleration_structure_count() {
    const std::lock_guard lock(impl::rt_as_mutex);
    return impl::built_as_by_guest_va.size();
}
} // namespace xv::runtime::modules::d3d12x
