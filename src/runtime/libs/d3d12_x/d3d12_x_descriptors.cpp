#include "runtime/libs/d3d12_x/d3d12_x_detail.hpp"
#include "shader/console_opcodes.hpp"

namespace xv::runtime::modules::d3d12x {
namespace impl {
std::mutex dropped_mutex;
std::map<const void *, DroppedLevels> dropped_textures;
UINT texture_lod() {
    static const UINT levels = [] {
        const auto *const text = std::getenv("XV_TEXTURE_LOD");
        return text ? std::min<UINT>(static_cast<UINT>(std::atoi(text)), 3u) : 0u;
    }();
    return levels;
}
UINT drop_levels(D3D12_RESOURCE_DESC &host) {
    const auto levels = texture_lod();
    if (!levels || console == Target::durango ||
        host.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || host.SampleDesc.Count > 1 ||
        host.Width < 256 || host.Height < 256 || host.Width % (4u << levels) ||
        host.Height % (4u << levels))
        return 0;
    UINT mips = host.MipLevels;
    if (!mips)
        mips = std::bit_width(std::max<UINT64>(host.Width, host.Height));
    if (mips <= levels)
        return 0;
    host.Width >>= levels;
    host.Height >>= levels;
    host.MipLevels = static_cast<UINT16>(mips - levels);
    return levels;
}
void note_dropped(void *resource, UINT levels, UINT title_mips) {
    if (!levels)
        return;
    if (ID3DDestructionNotifier *notifier = nullptr;
        SUCCEEDED(static_cast<IUnknown *>(resource)->QueryInterface(IID_PPV_ARGS(&notifier)))) {
        UINT id = 0;
        notifier->RegisterDestructionCallback(
            [](void *gone) {
                const std::lock_guard lock(dropped_mutex);
                dropped_textures.erase(gone);
            },
            resource, &id);
        notifier->Release();
    }
    const std::lock_guard lock(dropped_mutex);
    dropped_textures[resource] = {levels, title_mips};
    if (static std::atomic<bool> told{false}; !told.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] textures the title streams in are kept without their first %u "
                     "levels (the texture quality setting)\n",
                     levels);
        std::fflush(stderr);
    }
}
DroppedLevels dropped_of(const void *resource) {
    const std::lock_guard lock(dropped_mutex);
    const auto found = dropped_textures.find(resource);
    return found == dropped_textures.end() ? DroppedLevels{} : found->second;
}
thread_local bool placed_for_reading = false;
UINT host_subresource(const void *resource, UINT index) {
    const auto dropped = dropped_of(resource);
    if (!dropped.levels || index == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
        return index;
    const UINT mip = index % dropped.title_mips, rest = index / dropped.title_mips;
    return mip < dropped.levels
               ? no_subresource
               : rest * (dropped.title_mips - dropped.levels) + mip - dropped.levels;
}
void STDMETHODCALLTYPE create_srv(ID3D12Device *self, ID3D12Resource *resource, const void *desc,
                                  Handle handle) {
    if (resource && !is_live_resource(resource))
        resource = nullptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    const auto of = resource ? resource->GetDesc() : D3D12_RESOURCE_DESC{};
    std::uint64_t copied = 0; // the title's address of a raw view copied (copy_raw_view)
    if (desc) {
        std::memcpy(&view, desc, sizeof view);
        if (view.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            const auto guest_loc = view.RaytracingAccelerationStructure.Location;
            if (guest_loc)
                note_acceleration_structure_address(guest_loc);
            if (const auto tlas_va = resolve_acceleration_structure_gpu_va(self, guest_loc)) {
                view.Format = DXGI_FORMAT_UNKNOWN;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.RaytracingAccelerationStructure.Location = tlas_va;
                original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, Handle)>(self, 18)(
                    self, nullptr, &view, host_handle(handle));
                mark_host(handle);
                return;
            }
            resource = nullptr;
            desc = null_view(view, nullptr);
        }
        if (resource && view.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN &&
            of.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            view = whole_shader_view(
                of, view.Format != DXGI_FORMAT_UNKNOWN ? view.Format : typed_format(of.Format));
            desc = &view;
        }
        // the console's own formats as the host has them (see host_format): the stencil of its
        // depth is the second plane of the host's
        if (const auto format = host_format(self, view.Format, FormatUse::shader_view);
            format != view.Format) {
            const UINT plane = format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ? 1 : 0;
            if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D)
                view.Texture2D.PlaneSlice = plane;
            else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
                view.Texture2DArray.PlaneSlice = plane;
            view.Format = format;
            desc = &view;
        }
        // a 16-bit colour of a resource 8 bits a channel stand for: B5G6R5 has no alpha to
        // read, which is 1
        if (resource && small_colour(view.Format) && of.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
            if (view.Format == DXGI_FORMAT_B5G6R5_UNORM) {
                const auto mapping = view.Shader4ComponentMapping;
                const auto channel = [&](UINT component) {
                    const auto from = D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(component, mapping);
                    return from == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3
                               ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1
                               : from;
                };
                view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                    channel(0), channel(1), channel(2), channel(3));
            }
            view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc = &view;
        }
        // a shared exponent colour of a target 16-bit floats stand for (see target_format)
        if (resource && view.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
            of.Format == target_format(view.Format)) {
            view.Format = of.Format;
            desc = &view;
        }
    } else if (resource && of.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
               typed_format(of.Format) != of.Format) {
        view = whole_shader_view(of, typed_format(of.Format));
        desc = &view;
    }
    // a texture without its first levels (texture_lod): the view from the first there is
    if (const auto dropped = resource && desc ? dropped_of(resource) : DroppedLevels{};
        dropped.levels) {
        if (desc != &view)
            std::memcpy(&view, desc, sizeof view);
        const auto fit = [&](UINT &first, UINT &count, FLOAT &clamp) {
            const UINT skipped = first < dropped.levels ? dropped.levels - first : 0;
            first = first > dropped.levels ? first - dropped.levels : 0;
            if (count != ~0u)
                count = count > skipped ? count - skipped : 1;
            clamp = std::max(0.f, clamp - static_cast<FLOAT>(dropped.levels));
        };
        if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D)
            fit(view.Texture2D.MostDetailedMip, view.Texture2D.MipLevels,
                view.Texture2D.ResourceMinLODClamp);
        else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
            fit(view.Texture2DArray.MostDetailedMip, view.Texture2DArray.MipLevels,
                view.Texture2DArray.ResourceMinLODClamp);
        else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE)
            fit(view.TextureCube.MostDetailedMip, view.TextureCube.MipLevels,
                view.TextureCube.ResourceMinLODClamp);
        else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)
            fit(view.TextureCubeArray.MostDetailedMip, view.TextureCubeArray.MipLevels,
                view.TextureCubeArray.ResourceMinLODClamp);
        desc = &view;
    }
    // The console views a multisampled texture as a plain one and a typeless one without a
    // format; the host removes the device over either
    if (resource && desc) {
        if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
            (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ||
             view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)) {
            const auto mip = view.Texture2D.MostDetailedMip;
            const auto levels = view.Texture2D.MipLevels;
            const auto clamp = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                                   ? view.Texture2DArray.ResourceMinLODClamp
                                   : view.Texture2D.ResourceMinLODClamp;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            view.Texture3D = {mip, levels, clamp};
            desc = &view;
        } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                   (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D ||
                    view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)) {
            if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY) {
                const auto a = view.Texture1DArray;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                view.Texture2DArray = {a.MostDetailedMip, a.MipLevels, a.FirstArraySlice,
                                       a.ArraySize,       0,           a.ResourceMinLODClamp};
            } else {
                const auto a = view.Texture1D;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D = {a.MostDetailedMip, a.MipLevels, 0, a.ResourceMinLODClamp};
            }
            desc = &view;
        } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
                   (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ||
                    view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)) {
            if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                const auto a = view.Texture2DArray;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                view.Texture1DArray = {a.MostDetailedMip, a.MipLevels, a.FirstArraySlice,
                                       a.ArraySize, a.ResourceMinLODClamp};
            } else {
                const auto a = view.Texture2D;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                view.Texture1D = {a.MostDetailedMip, a.MipLevels, a.ResourceMinLODClamp};
            }
            desc = &view;
        } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                   view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D) {
            const auto a = view.Texture3D;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D = {a.MostDetailedMip, a.MipLevels, 0, a.ResourceMinLODClamp};
            desc = &view;
        } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && of.DepthOrArraySize < 6 &&
                   (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                    view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)) {
            const auto mip = view.TextureCube.MostDetailedMip;
            const auto levels = view.TextureCube.MipLevels;
            const auto clamp = view.TextureCube.ResourceMinLODClamp;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray = {mip, levels, 0, of.DepthOrArraySize, 0, clamp};
            desc = &view;
        }
        if (of.SampleDesc.Count > 1 && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            desc = &view;
        } else if (of.SampleDesc.Count > 1 &&
                   view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
            const auto slices = view.Texture2DArray;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            view.Texture2DMSArray = {slices.FirstArraySlice, slices.ArraySize};
            desc = &view;
        }
        if (view.Format == DXGI_FORMAT_UNKNOWN && of.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            typed_format(of.Format) != of.Format) {
            view.Format = typed_format(of.Format);
            desc = &view;
        }
        if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            if (view.Buffer.StructureByteStride)
                view.Format = DXGI_FORMAT_UNKNOWN;
            else if (console == Target::scarlett && !view.Buffer.StructureByteStride &&
                     !(view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)) {
                switch (view.Format) {
                case DXGI_FORMAT_R32G32B32A32_UINT:
                case DXGI_FORMAT_R32G32B32A32_SINT:
                    view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    break;
                case DXGI_FORMAT_R32G32B32_UINT:
                case DXGI_FORMAT_R32G32B32_SINT:
                    view.Format = DXGI_FORMAT_R32G32B32_FLOAT;
                    break;
                case DXGI_FORMAT_R32G32_UINT:
                case DXGI_FORMAT_R32G32_SINT:
                    view.Format = DXGI_FORMAT_R32G32_FLOAT;
                    break;
                case DXGI_FORMAT_R32_UINT:
                case DXGI_FORMAT_R32_SINT:
                    view.Format = DXGI_FORMAT_R32_FLOAT;
                    break;
                default:
                    break;
                }
            }
            desc = &view;
            if (!fit_buffer_view(resource, view) ||
                (raw_off_16(view) && !copy_raw_view(resource, view, copied))) {
                resource = nullptr;
                desc = null_view(view, nullptr);
            } else if (console == Target::scarlett &&
                       console_heap_shaders_active.load(std::memory_order_acquire) &&
                       ((view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ||
                        view.Buffer.StructureByteStride == 4 ||
                        view.Buffer.StructureByteStride == 8)) {
                const std::uint64_t elem =
                    view.Buffer.StructureByteStride ? view.Buffer.StructureByteStride : 4;
                const auto start = view.Buffer.FirstElement * elem;
                const auto bytes = view.Buffer.NumElements * elem;
                if (start % 16 == 0 && bytes) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC s16 = view;
                    s16.Format = DXGI_FORMAT_UNKNOWN;
                    s16.Buffer.FirstElement = start / 16;
                    s16.Buffer.NumElements =
                        static_cast<UINT>(std::max<std::uint64_t>(1, (bytes + 15) / 16));
                    s16.Buffer.StructureByteStride = 16;
                    s16.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                    if (fit_buffer_view(resource, s16))
                        view = s16;
                }
            }
        }
    }
    if (!resource) {
        if (!desc) {
            view = {};
            view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1;
            desc = &view;
        } else {
            if (view.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN) {
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
            }
            if (!view.Shader4ComponentMapping)
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                if (view.Buffer.StructureByteStride)
                    view.Format = DXGI_FORMAT_UNKNOWN;
                else if (view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                else if (view.Format == DXGI_FORMAT_UNKNOWN)
                    view.Format = DXGI_FORMAT_R32_UINT;
            } else if (view.Format == DXGI_FORMAT_UNKNOWN) {
                view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
            desc = &view;
        }
    }
    original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, Handle)>(self, 18)(
        self, resource, desc, host_handle(handle));
    mark_host(handle);
    if (copied)
        keep_raw_copy(handle, view, copied);
    if (resource && desc && console == Target::scarlett) {
        D3D12_SHADER_RESOURCE_VIEW_DESC made;
        std::memcpy(&made, desc, sizeof made);
        if (made.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            const auto slot = host_handle(handle).ptr;
            const std::lock_guard lock(memory_view_mutex);
            buffer_views[slot] = {resource, made};
        }
    }
    if (static const bool checking = std::getenv("XV_D3D_LOST") != nullptr;
        checking && resource && desc) {
        D3D12_SHADER_RESOURCE_VIEW_DESC made;
        std::memcpy(&made, desc, sizeof made);
        const auto of = resource->GetDesc();
        char text[200];
        std::snprintf(text, sizeof text,
                      "a view (dimension %d format %d, first %llu, %u of %u bytes) of resource %p "
                      "dimension %d %llux%u at %llx",
                      made.ViewDimension, made.Format,
                      static_cast<unsigned long long>(made.Buffer.FirstElement),
                      made.Buffer.NumElements, made.Buffer.StructureByteStride,
                      static_cast<void *>(resource), of.Dimension, of.Width, of.Height,
                      of.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                          ? static_cast<unsigned long long>(resource->GetGPUVirtualAddress())
                          : 0ull);
        const auto slot = host_handle(handle).ptr;
        const std::lock_guard lock(memory_view_mutex);
        if (lost_views.size() > 400'000)
            lost_views.clear();
        lost_views[slot] = text;
    }
}
thread_local char lost_last[640];
void STDMETHODCALLTYPE create_uav(ID3D12Device *self, ID3D12Resource *resource,
                                  ID3D12Resource *counter, const void *desc, Handle handle) {
    if (resource && !is_live_resource(resource))
        resource = nullptr;
    if (counter && !is_live_resource(counter))
        counter = nullptr;
    // A resource the host could not make writable this way (a depth buffer that is one on
    // the console, see host_rules): the host drops the device over a view of it. The
    // descriptor is one of nothing, which reads zeros and takes writes.
    if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        if (static std::atomic<bool> shown{false}; !shown.exchange(true)) {
            std::fprintf(stderr, "[Runtime] an unordered access view of a resource the host "
                                 "does not write that way is a view of nothing\n");
            std::fflush(stderr);
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC nothing{};
        if (desc)
            std::memcpy(&nothing, desc, sizeof nothing);
        const auto of = resource->GetDesc();
        if (!desc || nothing.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN)
            nothing.ViewDimension =
                of.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER      ? D3D12_UAV_DIMENSION_BUFFER
                : of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? D3D12_UAV_DIMENSION_TEXTURE3D
                : of.DepthOrArraySize > 1 ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                                          : D3D12_UAV_DIMENSION_TEXTURE2D;
        nothing.Format = DXGI_FORMAT_R32_FLOAT;
        // the plane a view of the stencil names is none of this format's
        if (nothing.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
            nothing.Texture2D.PlaneSlice = 0;
        else if (nothing.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
            nothing.Texture2DArray.PlaneSlice = 0;
        if (static const bool checking = std::getenv("XV_D3D_LOST") != nullptr; checking) {
            std::uint32_t words[10]{};
            if (desc)
                std::memcpy(words, desc, sizeof words);
            std::snprintf(lost_last, sizeof lost_last,
                          "[Lost] thread %lu a view of nothing for a resource of format %d "
                          "flags 0x%x %llux%ux%u; the title's view%s: %u %u %x %x %x %x%c",
                          GetCurrentThreadId(), of.Format, of.Flags, of.Width, of.Height,
                          of.DepthOrArraySize, desc ? "" : " (none)", words[0], words[1], words[2],
                          words[3], words[4], words[5], 10);
        }
        original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *, Handle)>(self, 19)(
            self, nullptr, nullptr, &nothing, host_handle(handle));
        mark_host(handle);
        return;
    }
    // the console's own formats as the host has them (see host_format)
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw_uav_orig{};
    bool uav_promoted_from_raw = false;
    if (desc) {
        std::memcpy(&view, desc, sizeof view);
        if (const auto format =
                view_format(resource, host_format(self, view.Format, FormatUse::target_view));
            format != view.Format) {
            view.Format = format;
            desc = &view;
        }
        if (resource) {
            const auto of = resource->GetDesc();
            if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
                (view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D ||
                 view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)) {
                const auto mip = view.Texture2D.MipSlice;
                const auto first = view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                                       ? view.Texture2DArray.FirstArraySlice
                                       : 0u;
                const auto size = view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                                      ? view.Texture2DArray.ArraySize
                                      : ~0u;
                view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                view.Texture3D = {mip, first, size};
                desc = &view;
            } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                       (view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1D ||
                        view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY)) {
                if (view.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) {
                    const auto a = view.Texture1DArray;
                    view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                    view.Texture2DArray = {a.MipSlice, a.FirstArraySlice, a.ArraySize, 0};
                } else {
                    const auto mip = view.Texture1D.MipSlice;
                    view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    view.Texture2D = {mip, 0};
                }
                desc = &view;
            }
        }
    }
    if (resource && desc && view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        if (view.Buffer.StructureByteStride)
            view.Format = DXGI_FORMAT_UNKNOWN;
        else if (console == Target::scarlett && !view.Buffer.StructureByteStride &&
                 !(view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)) {
            switch (view.Format) {
            case DXGI_FORMAT_R32G32B32A32_UINT:
            case DXGI_FORMAT_R32G32B32A32_SINT:
                view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                break;
            case DXGI_FORMAT_R32G32B32_UINT:
            case DXGI_FORMAT_R32G32B32_SINT:
                view.Format = DXGI_FORMAT_R32G32B32_FLOAT;
                break;
            case DXGI_FORMAT_R32G32_UINT:
            case DXGI_FORMAT_R32G32_SINT:
                view.Format = DXGI_FORMAT_R32G32_FLOAT;
                break;
            case DXGI_FORMAT_R32_UINT:
            case DXGI_FORMAT_R32_SINT:
                view.Format = DXGI_FORMAT_R32_FLOAT;
                break;
            default:
                break;
            }
        }
        desc = &view;
        // a raw view not on 16 bytes (see raw_off_16) is of nothing: a copy would lose what
        // the GPU writes
        if (!fit_buffer_view(resource, view) || raw_off_16(view)) {
            resource = counter = nullptr;
            desc = null_view(view, nullptr);
        } else if (console == Target::scarlett && !counter &&
                   console_heap_shaders_active.load(std::memory_order_acquire) &&
                   ((view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ||
                    view.Buffer.StructureByteStride == 4 || view.Buffer.StructureByteStride == 8)) {
            const std::uint64_t elem =
                view.Buffer.StructureByteStride ? view.Buffer.StructureByteStride : 4;
            const auto start = view.Buffer.FirstElement * elem;
            const auto bytes = view.Buffer.NumElements * elem;
            if (start % 16 == 0 && bytes) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC s16 = view;
                s16.Format = DXGI_FORMAT_UNKNOWN;
                s16.Buffer.FirstElement = start / 16;
                s16.Buffer.NumElements =
                    static_cast<UINT>(std::max<std::uint64_t>(1, (bytes + 15) / 16));
                s16.Buffer.StructureByteStride = 16;
                s16.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                if (fit_buffer_view(resource, s16)) {
                    if (view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) {
                        raw_uav_orig = view;
                        uav_promoted_from_raw = true;
                    }
                    view = s16;
                }
            }
        }
    }
    if (static const bool checking = std::getenv("XV_D3D_LOST") != nullptr; checking) {
        D3D12_RESOURCE_DESC of{};
        if (resource)
            of = resource->GetDesc();
        std::uint32_t words[10]{};
        if (desc)
            std::memcpy(words, desc, sizeof words);
        std::snprintf(lost_last, sizeof lost_last,
                      "[Lost] thread %lu CreateUnorderedAccessView: resource %p (dimension %d "
                      "%llux%ux%u mips %u format %d samples %u flags 0x%x), counter %p, view%s "
                      "format %u dimension %u: %x %x %x %x %x %x %x %x%c",
                      GetCurrentThreadId(), static_cast<void *>(resource), of.Dimension, of.Width,
                      of.Height, of.DepthOrArraySize, of.MipLevels, of.Format, of.SampleDesc.Count,
                      of.Flags, static_cast<void *>(counter), desc ? "" : " (none)", words[0],
                      words[1], words[2], words[3], words[4], words[5], words[6], words[7],
                      words[8], words[9], 10);
        if (resource) {
            resource->AddRef();
            const auto references = resource->Release();
            const auto so_far = std::strlen(lost_last);
            std::snprintf(lost_last + so_far, sizeof lost_last - so_far,
                          "[Lost]   the resource has %lu references, vtable %p%c", references,
                          *reinterpret_cast<void **>(resource), 10);
        }
        const std::lock_guard lock(shadow_mutex);
        const auto *const heap = shadow_heap(handle.ptr);
        const auto length = std::strlen(lost_last);
        std::snprintf(
            lost_last + length, sizeof lost_last - length,
            "[Lost]   handle %llx: %s, type %d, descriptor %llu of %llu (the host has "
            "%u), host handle %llx%c",
            static_cast<unsigned long long>(handle.ptr),
            heap ? "in a heap of the title's" : "in NO heap known here",
            heap ? static_cast<int>(heap->type) : -1,
            heap ? static_cast<unsigned long long>((handle.ptr - heap->base) / heap->stride) : 0ull,
            heap ? static_cast<unsigned long long>((heap->end - heap->base) / heap->stride) : 0ull,
            heap ? heap->host_count : 0u,
            heap ? static_cast<unsigned long long>(host_slot(*heap, handle.ptr).ptr) : 0ull, 10);
    }
    if (!resource) {
        if (!desc) {
            view = {};
            view.Format = DXGI_FORMAT_R32_UINT;
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            desc = &view;
        } else {
            if (view.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN)
                view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            if (view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                if (view.Buffer.StructureByteStride)
                    view.Format = DXGI_FORMAT_UNKNOWN;
                else if (view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                else if (view.Format == DXGI_FORMAT_UNKNOWN)
                    view.Format = DXGI_FORMAT_R32_UINT;
            } else if (view.Format == DXGI_FORMAT_UNKNOWN) {
                view.Format = DXGI_FORMAT_R32_UINT;
            }
            desc = &view;
        }
    }
    original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *, Handle)>(self, 19)(
        self, resource, counter, desc, host_handle(handle));
    mark_host(handle);
    if (resource && !counter && desc && console == Target::scarlett) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC made;
        std::memcpy(&made, desc, sizeof made);
        if (made.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            const auto slot = host_handle(handle).ptr;
            const std::lock_guard lock(memory_view_mutex);
            uav_views[slot] = {resource, made, raw_uav_orig, uav_promoted_from_raw};
        }
    }
}
void STDMETHODCALLTYPE create_placed_srv(ID3D12Device *self, ID3D12Resource *resource,
                                         const void *desc, Handle handle) {
    if (resource && !is_live_resource(resource))
        resource = nullptr;
    if (!resource) {
        create_srv(self, nullptr, desc, handle);
        return;
    }
    // the number format after the host's fields and the memory's address: 9 is sRGB
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    if (desc) {
        std::memcpy(&view, desc, sizeof view);
        std::uint32_t number = 0;
        std::memcpy(&number, static_cast<const std::uint8_t *>(desc) + sizeof view + 12,
                    sizeof number);
        const auto of = resource->GetDesc();
        if (view.Format == DXGI_FORMAT_UNKNOWN && of.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            view.Format = typed_format(of.Format, number == 9);
    }
    create_srv(self, resource, desc ? &view : nullptr, handle);
}
void STDMETHODCALLTYPE create_placed_uav(ID3D12Device *self, ID3D12Resource *resource,
                                         const void *desc, Handle handle) {
    if (resource)
        create_uav(self, resource, nullptr, desc, handle);
}
HRESULT STDMETHODCALLTYPE default_msaa_parameters(void *, const DXGI_SAMPLE_DESC *samples,
                                                  std::int8_t (*locations)[16][2],
                                                  std::uint8_t *priorities,
                                                  std::uint32_t *parameters) {
    if (!samples || !std::has_single_bit(samples->Count) || samples->Count > 16)
        return E_INVALIDARG;
    static constexpr std::int8_t one[][2]{{0, 0}};
    static constexpr std::int8_t two[][2]{{4, 4}, {-4, -4}};
    static constexpr std::int8_t four[][2]{{-2, -6}, {6, -2}, {-6, 2}, {2, 6}};
    static constexpr std::int8_t eight[][2]{{1, -3}, {-1, 3},  {5, 1}, {-3, -5},
                                            {-5, 5}, {-7, -1}, {3, 7}, {7, -7}};
    static constexpr std::int8_t sixteen[][2]{
        {1, 1},  {-1, -3}, {-3, 2},  {4, -1}, {-5, -2}, {2, 5},  {5, 3}, {3, -5},
        {-2, 6}, {0, -7},  {-4, -6}, {-6, 4}, {-8, 0},  {7, -4}, {6, 7}, {-7, -8}};
    const std::int8_t(*const pattern)[2] = samples->Count == 1   ? one
                                           : samples->Count == 2 ? two
                                           : samples->Count == 4 ? four
                                           : samples->Count == 8 ? eight
                                                                 : sixteen;
    if (locations)
        for (int pixel = 0; pixel < 4; ++pixel) {
            std::memset(locations[pixel], 0, sizeof locations[pixel]);
            std::memcpy(locations[pixel], pattern, samples->Count * 2);
        }
    if (priorities)
        for (std::uint8_t i = 0; i < 16; ++i)
            priorities[i] = static_cast<std::uint8_t>(i % samples->Count);
    if (parameters) {
        // every sample is a colour sample the pixel shader sees
        const auto log2 = static_cast<std::uint32_t>(std::countr_zero(samples->Count));
        parameters[0] = log2 | 8u << 3 | log2 << 7;
        parameters[1] = log2 | log2 << 3 | log2 << 6 | log2 << 9;
    }
    return S_OK;
}
std::mutex target_mutex;
std::map<std::uint64_t, ID3D12Resource *> target_of;
std::atomic<ID3D12Resource *> last_target{nullptr};
std::map<std::uint64_t, std::string> view_text; // XV_D3D_LOST, under target_mutex
std::vector<ID3D12Resource *> bound_targets;    // the first of each size, under target_mutex
DXGI_FORMAT depth_view_format(DXGI_FORMAT resource) {
    switch (resource) {
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_D16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
template <std::size_t Index>
void STDMETHODCALLTYPE create_target_view(ID3D12Device *self, ID3D12Resource *resource,
                                          const void *desc, Handle handle) {
    if (resource && !is_live_resource(resource))
        resource = nullptr;
    using View = std::conditional_t<Index == 20, D3D12_RENDER_TARGET_VIEW_DESC,
                                    D3D12_DEPTH_STENCIL_VIEW_DESC>;
    View view{};
    if (!resource && !desc) {
        if constexpr (Index == 20) {
            view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        } else {
            view.Format = DXGI_FORMAT_D32_FLOAT;
            view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        }
        desc = &view;
    }
    const auto depth = Index == 21 && resource ? depth_view_format(resource->GetDesc().Format)
                                               : DXGI_FORMAT_UNKNOWN;
    if (desc) {
        std::memcpy(&view, desc, sizeof view);
        view.Format = view_format(
            resource, host_format(self, view.Format,
                                  Index == 20 ? FormatUse::target_view : FormatUse::depth_view));
        if (view.Format == DXGI_FORMAT_UNKNOWN)
            view.Format = depth;
        if constexpr (Index == 20) {
            if (resource) {
                const auto of = resource->GetDesc();
                if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
                    (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ||
                     view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)) {
                    const auto mip = view.Texture2D.MipSlice;
                    const auto first = view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY
                                           ? view.Texture2DArray.FirstArraySlice
                                           : 0u;
                    const auto size = view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY
                                          ? view.Texture2DArray.ArraySize
                                          : ~0u;
                    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
                    view.Texture3D = {mip, first, size};
                } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                           (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1D ||
                            view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY)) {
                    if (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY) {
                        const auto a = view.Texture1DArray;
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                        view.Texture2DArray = {a.MipSlice, a.FirstArraySlice, a.ArraySize, 0};
                    } else {
                        const auto mip = view.Texture1D.MipSlice;
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        view.Texture2D = {mip, 0};
                    }
                } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
                           (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ||
                            view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)) {
                    if (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
                        const auto a = view.Texture2DArray;
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
                        view.Texture1DArray = {a.MipSlice, a.FirstArraySlice, a.ArraySize};
                    } else {
                        const auto mip = view.Texture2D.MipSlice;
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
                        view.Texture1D = {mip};
                    }
                } else if (of.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                           view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D) {
                    const auto a = view.Texture3D;
                    const auto mip =
                        std::min<UINT>(a.MipSlice, std::max<UINT>(of.MipLevels, 1) - 1);
                    if (a.FirstWSlice >= of.DepthOrArraySize) {
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        view.Texture2D = {mip, 0};
                    } else {
                        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                        view.Texture2DArray = {
                            mip, a.FirstWSlice,
                            std::min<UINT>(a.WSize, of.DepthOrArraySize - a.FirstWSlice), 0};
                    }
                }
            }
        }
        desc = &view;
    } else if constexpr (Index == 21) {
        if (depth != DXGI_FORMAT_UNKNOWN) {
            const auto of = resource->GetDesc();
            const bool many = of.SampleDesc.Count > 1;
            view.Format = depth;
            if (of.DepthOrArraySize > 1) {
                view.ViewDimension = many ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY
                                          : D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                if (many)
                    view.Texture2DMSArray = {0, of.DepthOrArraySize};
                else
                    view.Texture2DArray = {0, 0, of.DepthOrArraySize};
            } else {
                view.ViewDimension =
                    many ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
            }
            desc = &view;
        }
    }
    original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, Handle)>(self, Index)(
        self, resource, desc, host_handle(handle));
    mark_host(handle);
    note_view_samples(host_handle(handle).ptr, resource);
    if (Index == 21) { // XV_CAPTURE: what a depth view is of
        const std::lock_guard lock(target_mutex);
        target_of[host_handle(handle).ptr] = resource;
    }
    if (Index == 20) {
        const std::lock_guard lock(target_mutex);
        target_of[host_handle(handle).ptr] = resource;
        // XV_D3D_PROBE reads the targets back: each is held, so that one the title lets go
        // of is still there to read
        static const bool probing = std::getenv("XV_D3D_PROBE") != nullptr;
        static std::set<ID3D12Resource *> held;
        if (probing && resource && held.insert(resource).second)
            resource->AddRef();
    }
    // XV_D3D_LOST: what each view is of, for the draw the host drops the device at
    if (static const bool checking = std::getenv("XV_D3D_LOST") != nullptr; checking) {
        char text[200] = "no resource";
        if (resource) {
            const auto of = resource->GetDesc();
            std::snprintf(text, sizeof text,
                          "resource %p dimension %d %llux%ux%u mips %u format %d samples %u flags "
                          "0x%x",
                          static_cast<void *>(resource), of.Dimension, of.Width, of.Height,
                          of.DepthOrArraySize, of.MipLevels, of.Format, of.SampleDesc.Count,
                          of.Flags);
        }
        std::uint32_t words[4]{};
        if (desc)
            std::memcpy(words, desc, sizeof words);
        char more[120];
        std::snprintf(more, sizeof more, "; view %s format %u dimension %u, %u %u",
                      desc ? "with" : "without a description:", words[0], words[1], words[2],
                      words[3]);
        const std::lock_guard lock(target_mutex);
        view_text[host_handle(handle).ptr] =
            std::string(Index == 20 ? "RTV of " : "DSV of ") + text + more;
    }
}
template void STDMETHODCALLTYPE create_target_view<20>(ID3D12Device *, ID3D12Resource *,
                                                       const void *, Handle);
template void STDMETHODCALLTYPE create_target_view<21>(ID3D12Device *, ID3D12Resource *,
                                                       const void *, Handle);
void STDMETHODCALLTYPE create_sampler(ID3D12Device *self, const D3D12_SAMPLER_DESC *desc,
                                      Handle handle) {
    original<void(STDMETHODCALLTYPE *)(void *, const void *, Handle)>(self, 22)(
        self, desc, host_handle(handle));
    mark_host(handle);
}
void STDMETHODCALLTYPE create_sampler_x(ID3D12Device *self, const ConsoleSampler *desc,
                                        Handle handle) {
    if (!desc)
        return;
    // filters: 0 point, 1 bilinear, 2 and 3 the same with anisotropy; mips: 0 none, 1 point,
    // 2 linear; mode: 0 a blend, 1 the minimum, 2 the maximum
    const bool compares = desc->comparison > D3D12_COMPARISON_FUNC_NEVER &&
                          desc->comparison < D3D12_COMPARISON_FUNC_ALWAYS;
    const UINT reduction = compares                 ? 1
                           : desc->filter_mode == 1 ? 2
                           : desc->filter_mode == 2 ? 3
                                                    : 0;
    const bool anisotropic = desc->filter_mag >= 2 || desc->filter_min >= 2;
    const UINT basic = (desc->filter_min & 1) << 4 | (desc->filter_mag & 1) << 2 |
                       (desc->filter_mip == 2 ? 1u : 0u);
    const auto address = [](D3D12_TEXTURE_ADDRESS_MODE mode) {
        return mode >= 1 && mode <= 5 ? mode : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    };
    D3D12_SAMPLER_DESC host{};
    host.Filter = static_cast<D3D12_FILTER>((anisotropic ? 0x55u : basic) | reduction << 7);
    host.AddressU = address(desc->address_u);
    host.AddressV = address(desc->address_v);
    host.AddressW = address(desc->address_w);
    host.MipLODBias = desc->lod_bias;
    host.MaxAnisotropy = anisotropic ? std::clamp(desc->max_anisotropy, 1u, 16u) : 1;
    host.ComparisonFunc = compares ? desc->comparison : D3D12_COMPARISON_FUNC_NEVER;
    std::copy(desc->border, desc->border + 4, host.BorderColor);
    host.MinLOD = desc->min_lod;
    host.MaxLOD = desc->filter_mip ? desc->max_lod : desc->min_lod;
    original<void(STDMETHODCALLTYPE *)(void *, const void *, Handle)>(self, 22)(
        self, &host, host_handle(handle));
    mark_host(handle);
}
void carry(Handle destination, Handle source, UINT stride) {
    const auto src_host = host_view(source).ptr;
    const auto dst_host = host_handle(destination).ptr;
    bool copied_host = false;
    bool target_heap = false; // of target or depth views
    {
        const std::lock_guard lock(shadow_mutex);
        const auto *const heap = shadow_heap(destination.ptr);
        if (!heap)
            return;
        target_heap = heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
                      heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        std::uint64_t first = host_mark;
        if (shadow_heap(source.ptr))
            std::memcpy(&first, reinterpret_cast<const void *>(source.ptr), sizeof first);
        if (first == host_mark || first == 0) {
            set_mark(*heap, destination.ptr);
            copied_host = true;
        } else {
            std::memcpy(reinterpret_cast<void *>(destination.ptr),
                        reinterpret_cast<const void *>(source.ptr), stride);
        }
    }
    if (copied_host && dst_host != src_host && target_heap)
        copy_view_samples(dst_host, src_host);
    if (copied_host && dst_host != src_host) {
        const std::lock_guard lock(memory_view_mutex);
        if (const auto found = buffer_views.find(src_host); found != buffer_views.end())
            buffer_views[dst_host] = found->second;
        else
            buffer_views.erase(dst_host);
        if (const auto found = uav_views.find(src_host); found != uav_views.end())
            uav_views[dst_host] = found->second;
        else
            uav_views.erase(dst_host);
        if (const auto found = memory_views.find(src_host); found != memory_views.end()) {
            auto view = found->second;
            view.handle = destination;
            memory_views[dst_host] = view;
        } else {
            memory_views.erase(dst_host);
        }
    }
}
// The type a copy of descriptors is of. Forza Horizon 4 gives 4, which is no type: the
// console copies all the same, so its descriptors need no type to be copied, and the host
// copies nothing. The type is then that of the heap the copy goes into.
D3D12_DESCRIPTOR_HEAP_TYPE copied_type(D3D12_DESCRIPTOR_HEAP_TYPE type, Handle destination) {
    if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && type <= D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        return type;
    const std::lock_guard lock(shadow_mutex);
    const auto *const heap = shadow_heap(destination.ptr);
    if (static std::atomic<bool> told{false}; !told.exchange(true)) {
        std::fprintf(stderr,
                     "[Runtime] the title copies descriptors as type %d, which is none: the "
                     "type of the heap they go into is taken (the first is %d)\n",
                     static_cast<int>(type), heap ? static_cast<int>(heap->type) : -1);
        std::fflush(stderr);
    }
    return heap ? heap->type : type;
}
void STDMETHODCALLTYPE copy_descriptors(ID3D12Device *self, UINT destination_ranges,
                                        const Handle *destinations, const UINT *destination_sizes,
                                        UINT source_ranges, const Handle *sources,
                                        const UINT *source_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    std::vector<Handle> host_destinations(destinations, destinations + destination_ranges);
    std::vector<Handle> host_sources(sources, sources + source_ranges);
    if (destinations && destination_ranges)
        type = copied_type(type, destinations[0]);
    const UINT stride = console_stride(type);
    // the descriptors one by one, in the order both lists of ranges give them
    UINT source_range = 0, source_at = 0;
    for (UINT range = 0; range < destination_ranges; ++range) {
        const UINT count = destination_sizes ? destination_sizes[range] : 1;
        for (UINT i = 0; i < count && source_range < source_ranges; ++i) {
            carry({destinations[range].ptr + std::size_t{i} * stride},
                  {sources[source_range].ptr + std::size_t{source_at} * stride}, stride);
            if (++source_at >= (source_sizes ? source_sizes[source_range] : 1))
                ++source_range, source_at = 0;
        }
        host_destinations[range] = host_handle(destinations[range]);
    }
    for (UINT range = 0; range < source_ranges; ++range)
        host_sources[range] = host_handle(sources[range]);
    using Copy =
        void(STDMETHODCALLTYPE *)(void *, UINT, const Handle *, const UINT *, UINT, const Handle *,
                                  const UINT *, D3D12_DESCRIPTOR_HEAP_TYPE);
    original<Copy>(self, 23)(self, destination_ranges, host_destinations.data(), destination_sizes,
                             source_ranges, host_sources.data(), source_sizes, type);
    for (UINT range = 0; range < destination_ranges; ++range)
        wrote(destinations[range], destination_sizes ? destination_sizes[range] : 1);
}
void STDMETHODCALLTYPE copy_descriptors_simple(ID3D12Device *self, UINT count, Handle destination,
                                               Handle source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    type = copied_type(type, destination);
    const UINT stride = console_stride(type);
    for (UINT i = 0; i < count; ++i)
        carry({destination.ptr + std::size_t{i} * stride}, {source.ptr + std::size_t{i} * stride},
              stride);
    using Copy =
        void(STDMETHODCALLTYPE *)(void *, UINT, Handle, Handle, D3D12_DESCRIPTOR_HEAP_TYPE);
    original<Copy>(self, 24)(self, count, host_handle(destination), host_handle(source), type);
    wrote(destination, count);
}
struct VisibleHeapArena {
    ID3D12Device *device = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ID3D12DescriptorHeap *heap = nullptr;
    UINT capacity = 0;
    UINT used = 0;
    UINT host_stride = 0;
    std::uint64_t gpu_start = 0;
    std::vector<std::pair<UINT, UINT>> free_ranges;
};
std::mutex visible_arena_mutex;
std::vector<VisibleHeapArena> visible_arenas;

void release_suballocated_visible_heap(ID3D12DescriptorHeap *backing, std::uint64_t gpu,
                                       UINT count) {
    if (!backing || !gpu || !count)
        return;
    const std::lock_guard lock(visible_arena_mutex);
    for (auto &arena : visible_arenas) {
        if (arena.heap != backing || !arena.host_stride || gpu < arena.gpu_start)
            continue;
        const UINT offset = static_cast<UINT>((gpu - arena.gpu_start) / arena.host_stride);
        if (offset + count > arena.capacity)
            continue;
        arena.free_ranges.emplace_back(offset, count);
        std::ranges::sort(arena.free_ranges);
        std::size_t out = 0;
        for (const auto &[start, len] : arena.free_ranges) {
            if (out &&
                arena.free_ranges[out - 1].first + arena.free_ranges[out - 1].second == start)
                arena.free_ranges[out - 1].second += len;
            else
                arena.free_ranges[out++] = {start, len};
        }
        arena.free_ranges.resize(out);
        if (!arena.free_ranges.empty() &&
            arena.free_ranges.back().first + arena.free_ranges.back().second == arena.used) {
            arena.used = arena.free_ranges.back().first;
            arena.free_ranges.pop_back();
        }
        return;
    }
}

bool suballocate_visible_heap(ID3D12Device *device, const D3D12_DESCRIPTOR_HEAP_DESC &desc,
                              ID3D12DescriptorHeap *&out_heap, D3D12_CPU_DESCRIPTOR_HANDLE &out_cpu,
                              std::uint64_t &out_gpu) {
    if (!(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) || !desc.NumDescriptors)
        return false;
    const UINT chunk = desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER       ? 2048u
                       : desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? 65536u
                                                                             : 0u;
    if (!chunk || desc.NumDescriptors > chunk / 2)
        return false;
    const UINT host_stride = device->GetDescriptorHandleIncrementSize(desc.Type);
    const std::lock_guard lock(visible_arena_mutex);
    for (auto &arena : visible_arenas) {
        if (arena.device != device || arena.type != desc.Type)
            continue;
        for (auto it = arena.free_ranges.begin(); it != arena.free_ranges.end(); ++it) {
            if (it->second >= desc.NumDescriptors) {
                const UINT offset = it->first;
                if (it->second == desc.NumDescriptors)
                    arena.free_ranges.erase(it);
                else {
                    it->first += desc.NumDescriptors;
                    it->second -= desc.NumDescriptors;
                }
                arena.heap->AddRef();
                out_heap = arena.heap;
                out_cpu = {arena.heap->GetCPUDescriptorHandleForHeapStart().ptr +
                           std::uint64_t{offset} * host_stride};
                out_gpu = arena.gpu_start + std::uint64_t{offset} * host_stride;
                return true;
            }
        }
        if (arena.used + desc.NumDescriptors <= arena.capacity) {
            const UINT offset = arena.used;
            arena.used += desc.NumDescriptors;
            arena.heap->AddRef();
            out_heap = arena.heap;
            out_cpu = {arena.heap->GetCPUDescriptorHandleForHeapStart().ptr +
                       std::uint64_t{offset} * host_stride};
            out_gpu = arena.gpu_start + std::uint64_t{offset} * host_stride;
            return true;
        }
    }
    D3D12_DESCRIPTOR_HEAP_DESC arena_desc = desc;
    arena_desc.NumDescriptors = chunk;
    void *made = nullptr;
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
    if (FAILED(original<Create>(device, 14)(device, &arena_desc, __uuidof(ID3D12DescriptorHeap),
                                            &made)) ||
        !made)
        return false;
    auto *const created = static_cast<ID3D12DescriptorHeap *>(made);
    const auto gpu_start = created->GetGPUDescriptorHandleForHeapStart().ptr;
    visible_arenas.push_back(
        {device, desc.Type, created, chunk, desc.NumDescriptors, host_stride, gpu_start, {}});
    created->AddRef();
    out_heap = created;
    out_cpu = created->GetCPUDescriptorHandleForHeapStart();
    out_gpu = gpu_start;
    return true;
}

HRESULT STDMETHODCALLTYPE create_descriptor_heap(ID3D12Device *self,
                                                 const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID iid,
                                                 void **heap) {
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
    // The Series console's sampler heap without a bound (type 4) is a sampler heap here, as
    // large as the host makes one: 2048 samplers, which is more than titles keep
    D3D12_DESCRIPTOR_HEAP_DESC changed{};
    const auto *const caller = _ReturnAddress();
    const std::size_t title_bytes =
        desc ? std::size_t{desc->NumDescriptors} * console_stride(desc->Type) : 0;
    if (desc && static_cast<int>(desc->Type) == 4) {
        changed = *desc;
        changed.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        changed.NumDescriptors = std::min(changed.NumDescriptors, 2048u);
        desc = &changed;
    }
    // and a heap of target views is never one shaders see, whatever the title says of it
    if (desc &&
        (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
         desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) &&
        desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        changed = *desc;
        changed.Flags &= ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        desc = &changed;
    }
    // The host shows its shaders a million descriptors at most: a larger heap is made that
    // large, and what the title keeps past that is not seen
    // (a host that makes a larger one is given the title's: that is tried first)
    constexpr UINT default_visible_limit = 1'000'000;
    const UINT title_count = desc ? desc->NumDescriptors : 0;
    const auto &mapped_iid = host_d3d12_iid(iid);
    ID3D12DescriptorHeap *suballocated_heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE suballocated_cpu{};
    std::uint64_t suballocated_gpu = 0;
    if (heap && desc && console == Target::durango && desc->NumDescriptors <= 128 &&
        suballocate_visible_heap(self, *desc, suballocated_heap, suballocated_cpu,
                                 suballocated_gpu)) {
        auto *const proxy =
            new HeapProxy{heap_vtable.data(), suballocated_heap, 1, *desc, suballocated_gpu};
        {
            const std::lock_guard lock(heap_proxy_mutex);
            heap_proxies.insert(proxy);
        }
        *heap = proxy;
        register_shadow(self, proxy, *desc, suballocated_cpu, suballocated_gpu,
                        title_bytes ? title_heap_memory(caller, title_bytes) : nullptr,
                        desc->NumDescriptors);
        note_default_visible_heap(suballocated_heap, desc->Type, false);
        return S_OK;
    }
    auto result = E_FAIL;
    if (desc && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE &&
        desc->NumDescriptors > default_visible_limit &&
        FAILED(result = original<Create>(self, 14)(self, desc, mapped_iid, heap))) {
        // The adapter's own limit where it tells one (OPTIONS19) that is under what the title
        // asked for. Binding tier alone cannot determine it: WARP and hardware can report
        // different limits at the same tier.
        UINT host_visible_limit = default_visible_limit;
#if defined(__ID3D12Device12_INTERFACE_DEFINED__)
        D3D12_FEATURE_DATA_D3D12_OPTIONS19 options{};
        using CheckFeature = HRESULT(STDMETHODCALLTYPE *)(void *, D3D12_FEATURE, void *, UINT);
        if (SUCCEEDED(original<CheckFeature>(self, 13)(self, D3D12_FEATURE_D3D12_OPTIONS19,
                                                       &options, sizeof(options))) &&
            options.MaxViewDescriptorHeapSize &&
            options.MaxViewDescriptorHeapSize < desc->NumDescriptors) {
            host_visible_limit = options.MaxViewDescriptorHeapSize;
        }
#endif
        std::fprintf(stderr,
                     "[Runtime] a descriptor heap of %u descriptors for shaders is made with "
                     "%u, the host's limit (0x%08lx for all of them): the views past that are "
                     "not seen\n",
                     desc->NumDescriptors, host_visible_limit, static_cast<unsigned long>(result));
        std::fflush(stderr);
        changed = *desc;
        changed.NumDescriptors = host_visible_limit;
        desc = &changed;
    }
    if (FAILED(result))
        result = original<Create>(self, 14)(self, desc, mapped_iid, heap);
    if (FAILED(result) && heap && desc &&
        suballocate_visible_heap(self, *desc, suballocated_heap, suballocated_cpu,
                                 suballocated_gpu)) {
        auto *const proxy =
            new HeapProxy{heap_vtable.data(), suballocated_heap, 1, *desc, suballocated_gpu};
        {
            const std::lock_guard lock(heap_proxy_mutex);
            heap_proxies.insert(proxy);
        }
        *heap = proxy;
        register_shadow(self, proxy, *desc, suballocated_cpu, suballocated_gpu,
                        title_bytes ? title_heap_memory(caller, title_bytes) : nullptr,
                        desc->NumDescriptors);
        note_default_visible_heap(suballocated_heap, desc->Type, false);
        return S_OK;
    }
    if (FAILED(result) && desc) {
        std::fprintf(stderr,
                     "[Runtime] CreateDescriptorHeap type %d, %u descriptors, flags 0x%x, node "
                     "0x%x: 0x%08lx%c",
                     desc->Type, desc->NumDescriptors, desc->Flags, desc->NodeMask,
                     static_cast<unsigned long>(result), 10);
        std::fflush(stderr);
    }
    if (FAILED(result) || !heap || !*heap || !desc)
        return result;
    auto *const host_heap_object = static_cast<ID3D12DescriptorHeap *>(*heap);
    const auto host = host_heap_object->GetCPUDescriptorHandleForHeapStart();
    const auto gpu = desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                         ? host_heap_object->GetGPUDescriptorHandleForHeapStart().ptr
                         : 0;
    auto *const proxy = new HeapProxy{heap_vtable.data(), host_heap_object, 1, *desc};
    {
        const std::lock_guard lock(heap_proxy_mutex);
        heap_proxies.insert(proxy);
    }
    *heap = proxy;
    // the shadow is as long as the title's heap; the host's may be shorter
    auto shadowed = *desc;
    if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        shadowed.NumDescriptors = title_count;
    register_shadow(self, proxy, shadowed, host, gpu,
                    title_bytes ? title_heap_memory(caller, title_bytes) : nullptr,
                    desc->NumDescriptors);
    if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        note_default_visible_heap(host_heap_object, desc->Type, false);
    return result;
}
std::mutex title_signature_mutex;
std::vector<TitleSignature> title_signatures;
std::map<const void *, std::vector<std::uint8_t>> signature_parts;
std::span<const std::uint8_t> signature_part(const void *signature) {
    const std::lock_guard lock(title_signature_mutex);
    const auto found = signature_parts.find(signature);
    return found == signature_parts.end() ? std::span<const std::uint8_t>{}
                                          : std::span<const std::uint8_t>{found->second};
}
void remember_signature(ID3D12RootSignature *signature, const void *blob, SIZE_T size) {
    const auto *const bytes = static_cast<const std::uint8_t *>(blob);
    std::uint32_t flags = 0;
    std::vector<std::uint8_t> rts0;
    if (size >= 32 && !std::memcmp(bytes, "DXBC", 4)) {
        std::uint32_t count = 0;
        std::memcpy(&count, bytes + 28, 4);
        for (std::uint32_t i = 0; i < count && 36 + 4 * i <= size; ++i) {
            std::uint32_t offset = 0;
            std::memcpy(&offset, bytes + 32 + 4 * i, 4);
            if (offset + 8 + 24 <= size && !std::memcmp(bytes + offset, "RTS0", 4)) {
                std::memcpy(&flags, bytes + offset + 8 + 20, 4);
                std::uint32_t length = 0;
                std::memcpy(&length, bytes + offset + 4, 4);
                if (offset + 8 + std::size_t{length} <= size)
                    rts0.assign(bytes + offset + 8, bytes + offset + 8 + length);
            }
        }
    }
    const std::lock_guard lock(title_signature_mutex);
    if (!rts0.empty())
        signature_parts[signature] = std::move(rts0);
    for (const auto &known : title_signatures)
        if (known.signature == signature)
            return;
    signature->AddRef();
    title_signatures.push_back(
        {signature, (flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) != 0});
}
HRESULT STDMETHODCALLTYPE create_root_signature(ID3D12Device *self, UINT node, const void *blob,
                                                SIZE_T size, REFIID iid, void **signature) {
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, UINT, const void *, SIZE_T, REFIID, void **);
    // A shader container says how long it is (the dword at 24). The host turns down a size
    // that differs from it; titles get away with a wrong one on the console (a sample passes
    // one shader with the size of another), so the container's own is what the host is given.
    std::uint32_t contained = 0;
    if (blob && size >= 32 && !std::memcmp(blob, "DXBC", 4)) {
        std::memcpy(&contained, static_cast<const std::uint8_t *>(blob) + 24, 4);
        MEMORY_BASIC_INFORMATION info{};
        const auto *const end = static_cast<const std::uint8_t *>(blob) + contained;
        if (contained >= 32 && contained != size && VirtualQuery(blob, &info, sizeof info) &&
            info.State == MEM_COMMIT &&
            end <= static_cast<const std::uint8_t *>(info.BaseAddress) + info.RegionSize)
            size = contained;
    }
    const auto result = original<Create>(self, 16)(self, node, blob, size, iid, signature);
    if (SUCCEEDED(result) && signature && *signature) {
        read_root_signature(*signature, blob, size);
        remember_signature(static_cast<ID3D12RootSignature *>(*signature), blob, size);
    }
    if (FAILED(result)) {
        std::fprintf(stderr, "[Runtime] CreateRootSignature from %zu bytes: 0x%08lx\n",
                     static_cast<std::size_t>(size), static_cast<unsigned long>(result));
        report_messages();
    }
    return result;
}
std::mutex unbacked_mutex;
std::set<const void *> unbacked;
HRESULT unbacked_texture(ID3D12Device *self, std::uint64_t address, const D3D12_RESOURCE_DESC *desc,
                         D3D12_RESOURCE_STATES state, REFIID iid, void **resource) {
    if (console != Target::scarlett || !desc || !address || !resource ||
        desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->SampleDesc.Count > 1 ||
        desc->Flags &
            (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        readable_memory(address, 1))
        return E_NOTIMPL;
    auto host = host_resource_desc(self, *desc);
    host.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    host.Alignment = 0;
    const UINT title_mips =
        host.MipLevels ? host.MipLevels : std::bit_width(std::max<UINT64>(host.Width, host.Height));
    const auto dropped = drop_levels(host);
    using Create =
        HRESULT(STDMETHODCALLTYPE *)(void *, const D3D12_RESOURCE_DESC *, D3D12_RESOURCE_STATES,
                                     const D3D12_CLEAR_VALUE *, REFIID, void **);
    const auto result =
        original<Create>(self, 30)(self, &host, host_state(state), nullptr, iid, resource);
    if (FAILED(result))
        return result;
    note_dropped(*resource, dropped, title_mips);
    // its address is where it was placed, as a committed one's
    console_resource(*resource);
    mappable_resource(*resource);
    ID3DDestructionNotifier *notifier = nullptr;
    UINT id = 0;
    if (SUCCEEDED(static_cast<IUnknown *>(*resource)->QueryInterface(IID_PPV_ARGS(&notifier)))) {
        notifier->RegisterDestructionCallback(
            [](void *gone) {
                const std::lock_guard lock(unbacked_mutex);
                unbacked.erase(gone);
            },
            *resource, &id);
        notifier->Release();
    }
    const std::lock_guard lock(unbacked_mutex);
    unbacked.insert(*resource);
    return result;
}
void back_texture(ID3D12CommandQueue *queue, ID3D12Device *device, ID3D12Resource *texture) {
    {
        const std::lock_guard lock(unbacked_mutex);
        if (!unbacked.erase(texture))
            return;
    }
    UINT tiles = 0;
    D3D12_PACKED_MIP_INFO packed{};
    device->GetResourceTiling(texture, &tiles, &packed, nullptr, nullptr, 0, nullptr);
    if (!tiles)
        return;
    // Its tiles from a heap that many share, in order: a heap made for each of the thousands
    // a title streams in takes the host longer than all else it does for them. A heap goes
    // when the last texture with tiles of it does; a texture larger than one has its own.
    constexpr UINT shared_tiles = 256;
    static ID3D12Heap *shared = nullptr; // under the uploader's lock, with a reference of ours
    static UINT used = shared_tiles;
    const auto make = [&](UINT count) -> ID3D12Heap * {
        const D3D12_HEAP_DESC heap_desc{std::uint64_t{count} *
                                            D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
                                        {D3D12_HEAP_TYPE_DEFAULT},
                                        0,
                                        D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
        ID3D12Heap *made = nullptr;
        return SUCCEEDED(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&made))) ? made : nullptr;
    };
    ID3D12Heap *heap = nullptr;
    UINT offset = 0;
    if (tiles > shared_tiles / 4) {
        heap = make(tiles);
    } else {
        if (used + tiles > shared_tiles) {
            if (shared)
                shared->Release();
            shared = make(shared_tiles);
            used = 0;
        }
        if (shared) {
            heap = shared;
            heap->AddRef();
            offset = used;
            used += tiles;
        }
    }
    if (!heap)
        return;
    // the standard mips' tiles in order, then the packed ones
    const UINT standard = tiles - packed.NumTilesForPackedMips;
    D3D12_TILED_RESOURCE_COORDINATE starts[2]{};
    D3D12_TILE_REGION_SIZE sizes[2]{};
    UINT regions = 0;
    if (standard)
        sizes[regions++].NumTiles = standard;
    if (packed.NumTilesForPackedMips) {
        starts[regions].Subresource = packed.NumStandardMips;
        sizes[regions++].NumTiles = packed.NumTilesForPackedMips;
    }
    queue->UpdateTileMappings(texture, regions, starts, sizes, heap, 1, nullptr, &offset, &tiles,
                              D3D12_TILE_MAPPING_FLAG_NONE);
    static constexpr GUID backing{
        0x6f2b1c4e, 0x58d3, 0x4a7f, {0x9e, 0x21, 0x3c, 0x5a, 0x7d, 0x80, 0x14, 0xb6}};
    texture->SetPrivateDataInterface(backing, heap);
    heap->Release();
}
HRESULT STDMETHODCALLTYPE create_placed_resource_x(ID3D12Device *self, std::uint64_t address,
                                                   const D3D12_RESOURCE_DESC *desc,
                                                   D3D12_RESOURCE_STATES state,
                                                   const D3D12_CLEAR_VALUE *clear, REFIID iid,
                                                   void **resource) {
    if (static std::atomic<int> shown{0};
        desc && std::getenv("XV_D3D_TRACE") &&
        (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || shown < 4) && shown++ < 40) {
        std::uint64_t first = 0;
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
            info.State == MEM_COMMIT)
            std::memcpy(&first, reinterpret_cast<const void *>(address), sizeof first);
        std::fprintf(stderr,
                     "[Runtime] CreatePlacedResourceX at %llx: dimension %d %llux%ux%u mips %u "
                     "format %d layout %d flags 0x%x state 0x%x, memory %s %llx\n",
                     static_cast<unsigned long long>(address), desc->Dimension, desc->Width,
                     desc->Height, desc->DepthOrArraySize, desc->MipLevels, desc->Format,
                     desc->Layout, desc->Flags, state,
                     info.State == MEM_COMMIT ? "committed" : "not committed",
                     static_cast<unsigned long long>(first));
        std::fflush(stderr);
    }
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    auto result = unbacked_texture(self, address, desc, state, iid, resource);
    if (FAILED(result)) {
        // one only shaders read, which the title fills in its memory, is made as the texture
        // quality setting has it
        placed_for_reading = desc && address &&
                             desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                             !(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                              D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        result = create_committed_resource(self, &heap, D3D12_HEAP_FLAG_NONE, desc, state, clear,
                                           iid, resource);
        placed_for_reading = false;
    }
    if (SUCCEEDED(result) && resource && *resource && desc && address &&
        desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        note_placed_texture(static_cast<ID3D12Resource *>(*resource), address, *desc);
    if (SUCCEEDED(result) && resource && *resource && desc && address &&
        desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        note_placed_buffer(static_cast<ID3D12Resource *>(*resource), address);
    // a texture the title fills in its memory: the host's copy follows it
    if (SUCCEEDED(result) && resource && *resource && desc &&
        !(desc->Flags &
          (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
        track_placement(static_cast<ID3D12Resource *>(*resource),
                        reinterpret_cast<const void *>(address),
                        console == Target::scarlett ? desc : nullptr, desc->Format);
    return result;
}
D3D12_RESOURCE_STATES legacy_state(UINT layout) {
    constexpr auto shader_resource =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static constexpr D3D12_RESOURCE_STATES states[]{
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_STATE_DEPTH_READ,
        shader_resource,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
        D3D12_RESOURCE_STATE_RESOLVE_DEST,
        D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE,
        D3D12_RESOURCE_STATE_VIDEO_DECODE_READ,
        D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE,
        D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ,
        D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE,
        D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ,
        D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE,
        // the direct queue's
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        shader_resource,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST,
        // the compute queue's
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST,
        // 30, then 31
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_GENERIC_READ,
    };
    return layout < std::size(states) ? states[layout] : D3D12_RESOURCE_STATE_COMMON;
}
D3D12_RESOURCE_STATES layout_state(UINT layout, const void *caller) {
    later_queue = true;
    if (static std::atomic<int> shown{0}; layout != ~0u && shown++ < 8) {
        std::fprintf(stderr, "[Runtime] a resource created with layout %u from %s\n", layout,
                     detail::guest_location(caller).c_str());
        std::fflush(stderr);
    }
    return legacy_state(layout);
}
HRESULT made_in_layout(HRESULT result, const D3D12_RESOURCE_DESC *desc, UINT layout,
                       void **resource) {
    if (SUCCEEDED(result) && desc && desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        resource && *resource)
        remember_state(static_cast<ID3D12Resource *>(*resource), legacy_state(layout));
    return result;
}
HRESULT STDMETHODCALLTYPE create_placed_resource_x_layout(ID3D12Device *self, std::uint64_t address,
                                                          const D3D12_RESOURCE_DESC *desc,
                                                          UINT layout,
                                                          const D3D12_CLEAR_VALUE *clear,
                                                          REFIID iid, void **resource) {
    return made_in_layout(create_placed_resource_x(self, address, desc,
                                                   layout_state(layout, _ReturnAddress()), clear,
                                                   iid, resource),
                          desc, layout, resource);
}
HRESULT STDMETHODCALLTYPE create_placed_resource_2(ID3D12Device *self, ID3D12Heap *heap,
                                                   UINT64 offset, const D3D12_RESOURCE_DESC *desc,
                                                   UINT layout, const D3D12_CLEAR_VALUE *clear,
                                                   UINT, const DXGI_FORMAT *, REFIID iid,
                                                   void **resource) {
    return made_in_layout(create_placed_resource(self, heap, offset, desc,
                                                 layout_state(layout, _ReturnAddress()), clear, iid,
                                                 resource),
                          desc, layout, resource);
}
HRESULT STDMETHODCALLTYPE create_reserved_resource_2(ID3D12Device *self,
                                                     const D3D12_RESOURCE_DESC *desc, UINT layout,
                                                     const D3D12_CLEAR_VALUE *clear, void *, UINT,
                                                     const DXGI_FORMAT *, REFIID iid,
                                                     void **resource) {
    return made_in_layout(create_reserved_resource(self, desc,
                                                   layout_state(layout, _ReturnAddress()), clear,
                                                   iid, resource),
                          desc, layout, resource);
}
HRESULT STDMETHODCALLTYPE create_component_placed_resource_x2(
    ID3D12Device *self, const std::uint64_t *addresses, const D3D12_RESOURCE_DESC *desc,
    UINT layout, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **resource) {
    if (!addresses)
        return E_INVALIDARG;
    return create_placed_resource_x_layout(self, addresses[0], desc, layout, clear, iid, resource);
}
void STDMETHODCALLTYPE create_sampler_2(ID3D12Device *self, const D3D12_SAMPLER_DESC *desc,
                                        Handle handle) {
    create_sampler(self, desc, handle);
}
HRESULT STDMETHODCALLTYPE create_command_queue_1(ID3D12Device *self,
                                                 const D3D12_COMMAND_QUEUE_DESC *desc, REFIID,
                                                 REFIID iid, void **queue) {
    return create_command_queue(self, desc, iid, queue);
}
HRESULT STDMETHODCALLTYPE create_committed_resource_layout(
    ID3D12Device *self, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC *desc, UINT layout, const D3D12_CLEAR_VALUE *clear, void *, UINT,
    const DXGI_FORMAT *, REFIID iid, void **resource) {
    const auto result = made_in_layout(
        create_committed_resource(self, heap, flags, desc, layout_state(layout, _ReturnAddress()),
                                  clear, iid, resource),
        desc, layout, resource);
    // A display target's memory is taken through the title's allocation hooks on the
    // console, in 64 KiB pages (bits 14 and 15 of the attributes: 2); a title that keeps a
    // pool for them checks how much of it went. The host's resource has no use for it.
    if (const auto *const hooks = allocation_hooks(_ReturnAddress());
        hooks && SUCCEEDED(result) && flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY && resource &&
        *resource) {
        const auto made = static_cast<ID3D12Resource *>(*resource)->GetDesc();
        const auto info = self->GetResourceAllocationInfo(0, 1, &made);
        if (info.SizeInBytes != UINT64_MAX)
            hooks->allocate(static_cast<SIZE_T>(info.SizeInBytes), 0x8000 | 128ull << 16);
    }
    return result;
}
UINT element_bytes(DXGI_FORMAT format) {
    // the 16-bit colours, and the 32-bit ones blue first (B8G8R8A8_UNORM to B8G8R8X8_UNORM_SRGB)
    if (format == DXGI_FORMAT_B5G6R5_UNORM || format == DXGI_FORMAT_B5G5R5A1_UNORM ||
        format == DXGI_FORMAT_B4G4R4A4_UNORM)
        return 2;
    const int f = format;
    return f >= 1 && f <= 4     ? 16
           : f >= 5 && f <= 8   ? 12
           : f >= 9 && f <= 18  ? 8
           : f >= 23 && f <= 43 ? 4
           : f >= 48 && f <= 59 ? 2
           : f >= 60 && f <= 64 ? 1
           : f == 67            ? 4
           : f >= 87 && f <= 93 ? 4
                                : 0;
}
void view_at(const char *what, const D3D12_RESOURCE_DESC *of, UINT dimension, std::uint64_t address,
             const void *caller) {
    later_queue = true;
    if (static std::atomic<int> shown{0}; shown++ < 24) {
        std::fprintf(stderr,
                     "[Runtime] %s at %llx: resource dimension %d %llux%u format %d, view "
                     "dimension %u, from %s\n",
                     what, static_cast<unsigned long long>(address), of ? of->Dimension : -1,
                     of ? of->Width : 0, of ? of->Height : 0, of ? of->Format : 0, dimension,
                     detail::guest_location(caller).c_str());
        std::fflush(stderr);
    }
}
std::mutex memory_texture_mutex;
std::map<std::uint64_t, MemoryTexture> memory_textures;
std::mutex aliased_texture_mutex;
std::map<ID3D12Resource *, AliasedTexture> aliased_textures;
void forget_aliased_involving(const void *resource) {
    std::vector<ID3D12Resource *> throughs;
    {
        const std::lock_guard lock(aliased_texture_mutex);
        for (auto it = aliased_textures.begin(); it != aliased_textures.end();) {
            if (it->second.dest == resource || it->second.source == resource) {
                if (it->second.through)
                    throughs.push_back(it->second.through);
                it = aliased_textures.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto *t : throughs)
        t->Release();
}
void forget_aliased_texture(ID3D12Resource *dest) { forget_aliased_involving(dest); }
void register_aliased_texture(ID3D12Device *device, ID3D12Resource *dest, ID3D12Resource *source,
                              std::uint64_t address) {
    const auto sd = source->GetDesc(), dd = dest->GetDesc();
    const auto subresources = [](const D3D12_RESOURCE_DESC &d) -> UINT {
        const UINT layers =
            d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize;
        return static_cast<UINT>(d.MipLevels) * layers;
    };
    const UINT parts = subresources(sd);
    if (!parts || parts > 64 || parts != subresources(dd))
        return;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> sfp(parts), dfp(parts);
    UINT64 sbytes = 0, dbytes = 0;
    device->GetCopyableFootprints(&sd, 0, parts, 0, sfp.data(), nullptr, nullptr, &sbytes);
    device->GetCopyableFootprints(&dd, 0, parts, 0, dfp.data(), nullptr, nullptr, &dbytes);
    if (!sbytes || sbytes != dbytes)
        return;
    for (UINT i = 0; i < parts; ++i) {
        if (sfp[i].Offset != dfp[i].Offset || sfp[i].Footprint.Width != dfp[i].Footprint.Width ||
            sfp[i].Footprint.Height != dfp[i].Footprint.Height ||
            sfp[i].Footprint.Depth != dfp[i].Footprint.Depth ||
            sfp[i].Footprint.RowPitch != dfp[i].Footprint.RowPitch)
            return;
    }
    const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC bdesc{};
    bdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bdesc.Width = sbytes;
    bdesc.Height = 1;
    bdesc.DepthOrArraySize = 1;
    bdesc.MipLevels = 1;
    bdesc.SampleDesc = {1, 0};
    bdesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *through = nullptr;
    using Create = HRESULT(STDMETHODCALLTYPE *)(
        void *, const D3D12_HEAP_PROPERTIES *, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC *,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE *, REFIID, void **);
    if (FAILED(original<Create>(device, 27)(device, &props, D3D12_HEAP_FLAG_NONE, &bdesc,
                                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&through))) ||
        !through)
        return;
    {
        const std::lock_guard lock(aliased_texture_mutex);
        aliased_textures[dest] = {dest, source, through, std::move(sfp), std::move(dfp)};
    }
    if (static std::atomic<int> shown{0}; shown++ < 24) {
        std::fprintf(stderr, "[Runtime] aliased texture %llux%ux%u mips %u: f%d -> f%d at %llx\n",
                     sd.Width, sd.Height, sd.DepthOrArraySize, sd.MipLevels,
                     static_cast<int>(sd.Format), static_cast<int>(dd.Format),
                     static_cast<unsigned long long>(address));
        std::fflush(stderr);
    }
}
ID3D12Resource *texture_at(ID3D12Device *self, std::uint64_t address,
                           const D3D12_RESOURCE_DESC *of) {
    if (!address || !of || of->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !of->Width ||
        !of->Height || !of->DepthOrArraySize || of->Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        of->Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        (of->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
             ? of->DepthOrArraySize > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION
             : of->DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION))
        return nullptr;
    const std::lock_guard lock(memory_texture_mutex);
    const auto same = [&](const D3D12_RESOURCE_DESC &other) {
        return other.Dimension == of->Dimension && other.Width == of->Width &&
               other.Height == of->Height && other.DepthOrArraySize == of->DepthOrArraySize &&
               other.MipLevels == of->MipLevels && other.Format == of->Format;
    };
    if (const auto found = memory_textures.find(address); found != memory_textures.end()) {
        if (same(found->second.desc))
            return found->second.resource;
        forget_aliased_texture(found->second.resource);
        found->second.resource->Release();
        memory_textures.erase(found);
    }
    // the texture the title placed there, if the view is of one like it
    if (auto *const placed = texture_placed_at(address, *of))
        return placed;
    ID3D12Resource *resource = nullptr;
    if (const auto result = create_placed_resource_x(self, address, of, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&resource));
        FAILED(result) || !resource) {
        if (static std::atomic<int> shown{0}; shown++ < 8) {
            std::fprintf(stderr,
                         "[Runtime] no texture for the memory at %llx: dimension %d %llux%ux%u "
                         "mips %u format %d flags 0x%x: 0x%08lx\n",
                         static_cast<unsigned long long>(address), of->Dimension, of->Width,
                         of->Height, of->DepthOrArraySize, of->MipLevels, of->Format, of->Flags,
                         static_cast<unsigned long>(result));
            std::fflush(stderr);
        }
        return nullptr;
    }
    if (auto *const alias_src = texture_alias_at(address, *of))
        register_aliased_texture(self, resource, alias_src, address);
    memory_textures[address] = {resource, *of};
    return resource;
}
void STDMETHODCALLTYPE create_srv_at(ID3D12Device *self, const D3D12_RESOURCE_DESC *of,
                                     const void *desc, Handle handle) {
    if (!desc)
        return;
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    std::uint64_t address = 0;
    std::memcpy(&view, desc, sizeof view);
    std::memcpy(&address, static_cast<const std::uint8_t *>(desc) + sizeof view, sizeof address);
    view_at("a shader resource view of memory", of, view.ViewDimension, address, _ReturnAddress());
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, size = 0;
    if (view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        auto *const texture = texture_at(self, address, of);
        create_srv(self, texture, texture ? &view : null_view(view, of), handle);
        return;
    }
    const UINT element = view.Buffer.StructureByteStride ? view.Buffer.StructureByteStride
                         : view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW
                             ? 4
                             : element_bytes(view.Format);
    const auto skipped = view.Buffer.FirstElement * element;
    const auto bytes = std::uint64_t{view.Buffer.NumElements} * element;
    bool in_explicit = false;
    {
        const std::lock_guard lock(buffer_mutex);
        auto found = buffers_at.upper_bound(address);
        if (found != buffers_at.begin() && address < std::prev(found)->second.end) {
            --found;
            resource = found->second.resource;
            offset = address - found->first;
            size = found->second.end - address;
            in_explicit = true;
        }
    }
    if (!in_explicit && skipped + bytes > (2ull << 20) && skipped + bytes <= (512ull << 20))
        consolidate_title_memory(static_cast<std::uintptr_t>(address), skipped + bytes);
    std::uint64_t tgpu = 0;
    bool in_section = !in_explicit && title_memory_buffer(address, resource, offset, size, tgpu);
    bool spans_chunks =
        in_section && skipped + bytes > size &&
        readable_bytes(reinterpret_cast<const void *>(address), skipped + bytes) > size;
    const bool raw_unaligned = in_section && (view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) &&
                               (((offset + skipped) & 15) != 0);
    bool elem_unaligned = in_section && element > 1 && (offset % element != 0);
    // A large structured view whose section offset is 16-byte aligned (not element-aligned)
    // cannot be copied to the ring; expose it with stride 16 so SM 6.6 StructuredBuffer<Words>
    // still addresses every dword by byte offset without dropping it to a null view.
    if (in_section && elem_unaligned && !spans_chunks && bytes > (16ull << 20) &&
        ((offset + skipped) % 16 == 0)) {
        const auto start_bytes = offset + skipped;
        view.Format = DXGI_FORMAT_UNKNOWN;
        view.Buffer.FirstElement = start_bytes / 16;
        view.Buffer.NumElements = static_cast<UINT>((bytes + 15) / 16);
        view.Buffer.StructureByteStride = 16;
        view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        offset = 0;
        elem_unaligned = false;
    }
    const bool known =
        in_explicit || (in_section && !raw_unaligned && !elem_unaligned && !spans_chunks);
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_LOST") && shown++ < 6) {
        float first[16]{};
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
            info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            std::memcpy(first, reinterpret_cast<const void *>(address), sizeof first);
        std::fprintf(stderr,
                     "[Lost] a view of a buffer of memory at %llx (%s): first %llu, %u of %u "
                     "bytes, flags %u, format %d, of %llu bytes: %g %g %g %g | %g %g %g %g | %g %g "
                     "%g %g | %g %g %g %g%c",
                     static_cast<unsigned long long>(address), known ? "a buffer" : "no buffer",
                     static_cast<unsigned long long>(view.Buffer.FirstElement),
                     view.Buffer.NumElements, view.Buffer.StructureByteStride, view.Buffer.Flags,
                     view.Format, static_cast<unsigned long long>(of ? of->Width : 0), first[0],
                     first[1], first[2], first[3], first[4], first[5], first[6], first[7], first[8],
                     first[9], first[10], first[11], first[12], first[13], first[14], first[15],
                     10);
    }
    if (!known) {
        // Memory of the title's that is in no buffer here (or whose offset is not aligned to
        // its element or 16 bytes for raw views, or that crosses a chunk): what the view is of
        // is copied, as it is now, to where the host can have a view.
        const auto avail =
            element && bytes && bytes <= (16ull << 20)
                ? readable_bytes(reinterpret_cast<const void *>(address + skipped), bytes)
                : 0;
        if (console != Target::scarlett || !element || !bytes || bytes > (16ull << 20) ||
            avail < bytes ||
            !ring_copy(reinterpret_cast<const void *>(address + skipped), bytes, bytes,
                       256 % element ? element : 256, &resource, &offset)) {
            // nothing the host can have a view of: a view of nothing, whose reads give 0
            create_srv(self, nullptr, null_view(view, of), handle);
            return;
        }
        view.Buffer.FirstElement = 0;
    }
    if (element)
        view.Buffer.FirstElement += offset / element;
    create_srv(self, resource, &view, handle);
    if (known && in_section) {
        const auto slot = host_handle(handle).ptr;
        const std::lock_guard lock(memory_view_mutex);
        if (const auto found = buffer_views.find(slot); found != buffer_views.end())
            found->second.title_address = address + skipped;
    }
    if (!known) {
        MemoryView kept;
        kept.handle = handle;
        std::memcpy(kept.resource, desc, sizeof kept.resource);
        keep_memory_view(kept);
    }
}
void structured_view(ID3D12Device *device, std::uint64_t slot, std::uint32_t stride) {
    BufferView view;
    {
        const std::lock_guard lock(memory_view_mutex);
        const auto found = buffer_views.find(slot);
        if (found == buffer_views.end())
            return;
        view = found->second;
    }
    const std::uint64_t element =
        view.desc.Buffer.StructureByteStride                 ? view.desc.Buffer.StructureByteStride
        : view.desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW ? 4
                                                             : element_bytes(view.desc.Format);
    const auto start = view.desc.Buffer.FirstElement * element;
    const auto bytes = view.desc.Buffer.NumElements * element;
    const bool already_structured = view.desc.Format == DXGI_FORMAT_UNKNOWN &&
                                    view.desc.Buffer.StructureByteStride == stride &&
                                    !(view.desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW);
    if (!element || already_structured || !bytes)
        return;
    const auto count = std::max<std::uint64_t>(1, (bytes + stride - 1) / stride);
    if (start % stride) {
        // The view lies in a buffer whose offset is not a multiple of the shader's element
        // stride: copy what it views to a stride-aligned offset in the ring.
        const auto copy_bytes = count * stride;
        if (copy_bytes > (16ull << 20))
            return;
        ID3D12Resource *ring = nullptr;
        std::uint64_t off = 0;
        if (view.title_address) {
            const auto avail =
                readable_bytes(reinterpret_cast<const void *>(view.title_address), bytes);
            if (!avail || !ring_copy(reinterpret_cast<const void *>(view.title_address), avail,
                                     copy_bytes, stride, &ring, &off))
                return;
        } else {
            D3D12_HEAP_PROPERTIES hprops{};
            if (SUCCEEDED(view.resource->GetHeapProperties(&hprops, nullptr)) &&
                hprops.Type == D3D12_HEAP_TYPE_DEFAULT)
                return;
            void *memory = nullptr;
            const D3D12_RANGE read{static_cast<SIZE_T>(start), static_cast<SIZE_T>(start + bytes)};
            if (FAILED(view.resource->Map(0, &read, &memory)) || !memory)
                return;
            const auto copied = ring_copy(static_cast<const std::uint8_t *>(memory) + start, bytes,
                                          copy_bytes, stride, &ring, &off);
            const D3D12_RANGE nothing{0, 0};
            view.resource->Unmap(0, &nothing);
            if (!copied)
                return;
        }
        auto made = view.desc;
        made.Format = DXGI_FORMAT_UNKNOWN;
        made.Buffer.FirstElement = off / stride;
        made.Buffer.NumElements = static_cast<UINT>(count);
        made.Buffer.StructureByteStride = stride;
        made.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        if (!fit_buffer_view(ring, made))
            return;
        original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, Handle)>(device, 18)(
            device, ring, &made, Handle{slot});
        wrote_slot(slot);
        return;
    }
    auto made = view.desc;
    made.Format = DXGI_FORMAT_UNKNOWN;
    made.Buffer.FirstElement = start / stride;
    made.Buffer.NumElements = static_cast<UINT>(count);
    made.Buffer.StructureByteStride = stride;
    made.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    if (!fit_buffer_view(view.resource, made))
        return;
    original<void(STDMETHODCALLTYPE *)(void *, void *, const void *, Handle)>(device, 18)(
        device, view.resource, &made, Handle{slot});
    wrote_slot(slot);
    const std::lock_guard lock(memory_view_mutex);
    buffer_views[slot] = {view.resource, made, view.title_address};
}
void structured_uav_view(ID3D12Device *device, std::uint64_t slot, std::uint32_t stride) {
    UavBufferView view;
    {
        const std::lock_guard lock(memory_view_mutex);
        const auto found = uav_views.find(slot);
        if (found == uav_views.end())
            return;
        view = found->second;
    }
    // Leave typed buffer UAVs (RWBuffer<float4>) alone; only promote RAW or structured views.
    if (!(view.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) &&
        !view.desc.Buffer.StructureByteStride)
        return;
    const std::uint64_t element =
        view.desc.Buffer.StructureByteStride                 ? view.desc.Buffer.StructureByteStride
        : view.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW ? 4
                                                             : element_bytes(view.desc.Format);
    const auto start = view.desc.Buffer.FirstElement * element;
    const auto bytes = view.desc.Buffer.NumElements * element;
    const bool already_structured = view.desc.Format == DXGI_FORMAT_UNKNOWN &&
                                    view.desc.Buffer.StructureByteStride == stride &&
                                    !(view.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW);
    if (!element || already_structured || !bytes)
        return;
    if (start % stride) {
        if (start % 16 == 0)
            stride = 16;
        else
            return;
    }
    auto made = view.desc;
    made.Format = DXGI_FORMAT_UNKNOWN;
    made.Buffer.FirstElement = start / stride;
    made.Buffer.NumElements =
        static_cast<UINT>(std::max<std::uint64_t>(1, (bytes + stride - 1) / stride));
    made.Buffer.StructureByteStride = stride;
    made.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    if (!fit_buffer_view(view.resource, made))
        return;
    original<void(STDMETHODCALLTYPE *)(void *, void *, void *, const void *, Handle)>(device, 19)(
        device, view.resource, nullptr, &made, Handle{slot});
    wrote_slot(slot);
    const std::lock_guard lock(memory_view_mutex);
    const auto raw_orig = view.promoted_from_raw ? view.raw_desc
                          : (view.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
                              ? view.desc
                              : D3D12_UNORDERED_ACCESS_VIEW_DESC{};
    const bool was_raw =
        view.promoted_from_raw || (view.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    uav_views[slot] = {view.resource, made, raw_orig, was_raw};
}
void activate_console_heap_shaders(ID3D12Device *device) {
    if (!device || console_heap_shaders_active.exchange(true, std::memory_order_acq_rel))
        return;
    std::vector<std::uint64_t> srv_slots, uav_slots;
    {
        const std::lock_guard lock(memory_view_mutex);
        for (const auto &[slot, v] : buffer_views)
            if ((v.desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ||
                v.desc.Buffer.StructureByteStride == 4 || v.desc.Buffer.StructureByteStride == 8)
                srv_slots.push_back(slot);
        for (const auto &[slot, v] : uav_views)
            if ((v.desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ||
                v.desc.Buffer.StructureByteStride == 4 || v.desc.Buffer.StructureByteStride == 8)
                uav_slots.push_back(slot);
    }
    for (const auto slot : srv_slots)
        structured_view(device, slot, 16u);
    for (const auto slot : uav_slots)
        structured_uav_view(device, slot, 16u);
}
void refresh_memory_view(std::uint64_t slot) {
    MemoryView view;
    {
        const std::lock_guard lock(memory_view_mutex);
        const auto found = memory_views.find(slot);
        if (found == memory_views.end())
            return;
        view = found->second;
    }
    auto *const device = d3d12_device.load();
    if (!device)
        return;
    if (static std::atomic<int> shown{0};
        std::getenv("XV_D3D_LOST") && (shown++ < 12 || lost_again)) {
        std::uint64_t address = view.buffer.BufferLocation;
        if (!view.constants)
            std::memcpy(&address, view.resource + sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC),
                        sizeof address);
        else if (view.buffer.SizeInBytes >= 0x1a0)
            address += 0x160;
        float first[16]{};
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
            info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            std::memcpy(first, reinterpret_cast<const void *>(address), sizeof first);
        std::fprintf(stderr,
                     "[Lost] a view of memory at %llx (%s) made again: %g %g %g %g | %g %g %g %g "
                     "| %g %g %g %g | %g %g %g %g%c",
                     static_cast<unsigned long long>(address),
                     view.constants ? "constants" : "a buffer", first[0], first[1], first[2],
                     first[3], first[4], first[5], first[6], first[7], first[8], first[9],
                     first[10], first[11], first[12], first[13], first[14], first[15], 10);
    }
    if (view.constants)
        create_cbv(device, &view.buffer, view.handle);
    else
        create_srv_at(device, nullptr, view.resource, view.handle);
}
void STDMETHODCALLTYPE create_uav_at(ID3D12Device *self, const D3D12_RESOURCE_DESC *of,
                                     const void *desc, Handle handle) {
    if (!desc)
        return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view;
    std::uint64_t address = 0;
    std::memcpy(&view, desc, sizeof view);
    std::memcpy(&address, static_cast<const std::uint8_t *>(desc) + sizeof view, sizeof address);
    view_at("an unordered access view of memory", of, view.ViewDimension, address,
            _ReturnAddress());
    ID3D12Resource *resource = nullptr;
    std::uint64_t offset = 0, size = 0;
    bool found_uav = false;
    {
        const std::lock_guard lock(buffer_mutex);
        auto found = buffers_at.upper_bound(address);
        if (found != buffers_at.begin() && address < std::prev(found)->second.end) {
            --found;
            resource = found->second.resource;
            offset = address - found->first;
            size = found->second.end - address;
            found_uav = true;
        }
    }
    if (!found_uav) {
        std::uint64_t tgpu = 0;
        found_uav = title_memory_buffer(address, resource, offset, size, tgpu);
    }
    if (view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || !found_uav) {
        create_uav(self, nullptr, nullptr, null_view(view, of), handle);
        return;
    }
    const UINT element = view.Buffer.StructureByteStride ? view.Buffer.StructureByteStride
                         : view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW
                             ? 4
                             : element_bytes(view.Format);
    if (element > 1 && offset % element != 0) {
        create_uav(self, nullptr, nullptr, null_view(view, of), handle);
        return;
    }
    if (element)
        view.Buffer.FirstElement += offset / element;
    create_uav(self, resource, nullptr, &view, handle);
}
D3D12_PRIMITIVE_TOPOLOGY_TYPE host_topology_type(D3D12_PRIMITIVE_TOPOLOGY_TYPE type) {
    return type == 19 || type == 32 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : type;
}
void describe_shader(const char *stage, const D3D12_SHADER_BYTECODE &code) {
    const auto *const bytes = static_cast<const std::uint8_t *>(code.pShaderBytecode);
    if (!bytes || code.BytecodeLength < 32)
        return;
    std::string parts;
    std::uint32_t count = 0;
    if (!std::memcmp(bytes, "DXBC", 4)) {
        std::memcpy(&count, bytes + 28, 4);
        for (std::uint32_t i = 0; i < std::min(count, 32u); ++i) {
            std::uint32_t offset = 0, size = 0;
            std::memcpy(&offset, bytes + 32 + 4 * i, 4);
            if (offset + 8 > code.BytecodeLength)
                break;
            std::memcpy(&size, bytes + offset + 4, 4);
            parts += ' ' + std::string(reinterpret_cast<const char *>(bytes + offset), 4) + ':' +
                     std::to_string(size);
        }
    }
    std::fprintf(stderr, "[Runtime]   %s shader, %zu bytes, starts %.4s, parts:%s\n", stage,
                 static_cast<std::size_t>(code.BytecodeLength), bytes, parts.c_str());
    if (static std::atomic<bool> dumped{false};
        std::getenv("XV_SHADER_DUMP") && !dumped.exchange(true))
        if (auto *const file = std::fopen(std::getenv("XV_SHADER_DUMP"), "wb")) {
            std::fwrite(bytes, 1, code.BytecodeLength, file);
            std::fclose(file);
        }
}
std::span<const std::uint8_t> shader_bytes(const D3D12_SHADER_BYTECODE &code) {
    if (!code.pShaderBytecode)
        return {};
    return {static_cast<const std::uint8_t *>(code.pShaderBytecode), code.BytecodeLength};
}
bool dred_marks() {
    static const bool on = std::getenv("XV_D3D_DRED") != nullptr;
    return on;
}
thread_local wchar_t shaders_made[64];
std::map<const void *, std::wstring> pipeline_marks; // under kept_mutex
void without_console_opcodes(D3D12_SHADER_BYTECODE &code) {
    const auto container = shader_bytes(code);
    if (container.size() < 32 || std::memcmp(container.data(), "DXBC", 4) != 0)
        return;
    // by what the shader is: a title makes many pipelines of the same few shaders, and most
    // have no such instruction (those are kept as nothing)
    std::uint64_t key = 0xcbf29ce484222325ull ^ container.size();
    for (const auto byte : container)
        key = (key ^ byte) * 0x100000001b3ull;
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> made;
    const std::vector<std::uint8_t> *found = nullptr;
    {
        const std::lock_guard lock(mutex);
        if (const auto it = made.find(key); it != made.end())
            found = &it->second;
    }
    if (!found) {
        std::vector<std::uint8_t> host;
        if (!modules::without_console_opcodes(container, host))
            host.clear();
        const std::lock_guard lock(mutex);
        found = &made.try_emplace(key, std::move(host)).first->second;
    }
    if (!found->empty())
        code = {found->data(), found->size()};
}
bool host_bytecode(modules::ShaderStage stage, D3D12_SHADER_BYTECODE &code,
                   modules::HostShaderModel model, std::span<const modules::PackedInput> packed,
                   const void *signature) {
    const auto container = shader_bytes(code);
    if (!code.pShaderBytecode || !modules::console_only_shader(container))
        return false;
    if (dred_marks()) {
        const auto name = modules::host_shader_note(stage, container, false).substr(0, 10);
        if (const auto used = std::wcslen(shaders_made);
            used + name.size() + 2 < std::size(shaders_made))
            std::swprintf(shaders_made + used, std::size(shaders_made) - used, L"%hs ",
                          name.c_str());
    }
    const auto made =
        modules::host_shader(stage, container, model, packed, signature_part(signature));
    if (made.empty())
        return false;
    code = {made.data(), made.size()};
    return true;
}
bool host_graphics_pair(ID3D12Device *device, D3D12_SHADER_BYTECODE &vs, D3D12_SHADER_BYTECODE &ps,
                        bool allow_sm6, std::span<const modules::PackedInput> packed,
                        const void *signature) {
    using modules::HostShaderModel;
    using modules::ShaderStage;
    if (allow_sm6 && vs.pShaderBytecode && ps.pShaderBytecode) {
        auto pixel = ps;
        if (host_bytecode(ShaderStage::pixel, pixel, HostShaderModel::automatic, {}, signature)) {
            if (!modules::shader_has_dxil(shader_bytes(pixel))) {
                ps = pixel;
                host_bytecode(ShaderStage::vertex, vs, HostShaderModel::sm5, packed, signature);
                return true;
            }
            // A graphics pipeline cannot mix DXBC and DXIL on all supported drivers.
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
            D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
            auto vertex = vs;
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options,
                                                      sizeof options)) &&
                options.WaveOps &&
                SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model,
                                                      sizeof model)) &&
                model.HighestShaderModel >= D3D_SHADER_MODEL_6_6 &&
                (modules::shader_has_dxil(shader_bytes(vertex)) ||
                 host_bytecode(ShaderStage::vertex, vertex, HostShaderModel::sm6, packed,
                               signature))) {
                vs = vertex;
                ps = pixel;
                return true;
            }
        }
    }
    const bool vertex =
        host_bytecode(ShaderStage::vertex, vs, HostShaderModel::sm5, packed, signature);
    const bool pixel = host_bytecode(ShaderStage::pixel, ps, HostShaderModel::sm5, {}, signature);
    return vertex || pixel;
}
ID3D12RootSignature *shader_root_signature(ID3D12Device *self, bool drawing,
                                           std::initializer_list<D3D12_SHADER_BYTECODE> shaders) {
    {
        const std::lock_guard lock(title_signature_mutex);
        for (auto known = title_signatures.rbegin(); known != title_signatures.rend(); ++known)
            if (known->input_layout == drawing) {
                known->signature->AddRef();
                return known->signature;
            }
    }
    for (const auto &shader : shaders) {
        ID3D12RootSignature *signature = nullptr;
        if (shader.pShaderBytecode &&
            SUCCEEDED(self->CreateRootSignature(0, shader.pShaderBytecode, shader.BytecodeLength,
                                                IID_PPV_ARGS(&signature))))
            return signature;
    }
    return nullptr;
}
} // namespace impl
} // namespace xv::runtime::modules::d3d12x
