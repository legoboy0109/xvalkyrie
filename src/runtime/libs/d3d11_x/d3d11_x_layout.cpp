#include "runtime/libs/d3d11_x/d3d11_x_layout.hpp"
#include "backends/graphics/backend.hpp"
#include "backends/graphics/d3d11/host.hpp"
#include "backends/surface/surface.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/durango/runtime.hpp"
#include "runtime/libs/combase/combase_application.hpp"
#include "runtime/libs/d3d11_x/d3d11_x_descriptors.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#include "runtime/libs/kernelx/kernelx_watchdog.hpp"
#include "runtime/libs/xmem/xmem_placement.hpp"
#include "shader/console_shader.hpp"
#include "shader/inflate.hpp"
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <initializer_list>
#include <intrin.h>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

// Where each method is. Host slots are the desktop vtable indices of d3d11_1.h; the
// console positions come from how titles call them.
namespace xv::runtime::durango::d3d11x {
namespace d3d12x = modules::d3d12x;
using modules::placement_data, modules::readable_memory, modules::track_placement,
    modules::upload_placements;
void *unwrap(void *object);
namespace {
constexpr Fix in(std::uint8_t argument) { return {Fix::in, argument}; }
constexpr Fix in_array(std::uint8_t argument, std::uint8_t count) {
    return {Fix::in_array, argument, count};
}
constexpr Fix out(std::uint8_t argument, Kind kind) { return {Fix::out, argument, 0, kind}; }
constexpr Fix created(std::uint8_t argument, Kind kind) {
    return {Fix::out_checked, argument, 0, kind};
}
constexpr Fix out_array(std::uint8_t argument, std::uint8_t count, Kind kind) {
    return {Fix::out_array, argument, count, kind};
}
constexpr Fix out_iid(std::uint8_t argument, std::uint8_t iid) {
    return {Fix::out_iid, argument, iid};
}
Method forward(std::size_t host, std::initializer_list<Fix> fixes = {}) {
    Method method{Method::forward, static_cast<std::uint16_t>(host)};
    std::size_t index = 0;
    for (const auto &fix : fixes)
        method.fixes[index++] = fix;
    return method;
}
Method custom(auto *function) {
    return {Method::custom, 0, {}, reinterpret_cast<void *>(function)};
}

// ID3D11DeviceChild: the four desktop methods, then two console ones (private data for
// graphics interfaces, object name).
void device_child(Layout &result) {
    result.vtable[3] = forward(3, {out(1, Kind::device)}); // GetDevice
    for (std::size_t slot = 4; slot <= 6; ++slot)
        result.vtable[slot] = forward(slot);
    result.vtable[7] = result.vtable[8] = {Method::ignore};
}
// A device child whose own methods (host slots 7 to `last`) follow at 9
Layout child(const char *name, std::size_t last) {
    Layout result{name};
    device_child(result);
    for (std::size_t host = 7; host <= last; ++host)
        result.vtable[host + 2] = forward(host);
    return result;
}
// Console resources and views keep fields of their own that titles read when they write
// packets themselves (GPU addresses, descriptors); zeros here, in an object this large
constexpr std::size_t child_words = 32;
// ID3D11Resource: three desktop methods at 9, a console one at 12, then the type's own
void STDMETHODCALLTYPE get_descriptor(void *self, std::uint32_t *descriptor);
Layout resource(const char *name, std::size_t last) {
    Layout result{name, child_words};
    device_child(result);
    result.vtable[12] = custom(&get_descriptor);
    for (std::size_t host = 7; host <= 9; ++host)
        result.vtable[host + 2] = forward(host);
    for (std::size_t host = 10; host <= last; ++host)
        result.vtable[host + 3] = forward(host);
    return result;
}
Layout view() {
    auto result = child("view", 8);
    result.words = child_words;
    result.vtable[9] = forward(7, {out(1, Kind::resource)}); // GetResource
    result.vtable[12] = {Method::ignore};
    return result;
}

void seed_tex_shadow(ID3D11Texture2D *created, const D3D11_TEXTURE2D_DESC &host,
                     const D3D11_SUBRESOURCE_DATA *initial);

// CreateTexture2D: the console description has flags and values the host rejects
HRESULT STDMETHODCALLTYPE create_texture2d(void *self, const D3D11_TEXTURE2D_DESC *description,
                                           const D3D11_SUBRESOURCE_DATA *initial,
                                           ID3D11Texture2D **texture) {
    if (!description)
        return E_INVALIDARG;
    auto host = *description;
    // generate mips, cube, indirect arguments, raw and structured buffers, clamp
    host.MiscFlags &= 0x1 | 0x4 | 0x10 | 0x20 | 0x40 | 0x80;
    if (host.SampleDesc.Count <= 1)
        host.SampleDesc = {1, 0};
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    // The quality of a multisampled texture is the console's own count of fragments and
    // their layout: where the host has no such level, its first one stands for it
    if (host.SampleDesc.Count > 1 && host.SampleDesc.Quality < 0xfffffffe) {
        UINT levels = 0;
        device->CheckMultisampleQualityLevels(host.Format, host.SampleDesc.Count, &levels);
        if (host.SampleDesc.Quality >= levels)
            host.SampleDesc.Quality = 0;
    }
    // the console lets the CPU read a dynamic texture too, and write a default one on UMA
    if (host.Usage == D3D11_USAGE_DYNAMIC) {
        host.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    } else if (host.Usage == D3D11_USAGE_DEFAULT && host.CPUAccessFlags) {
        if ((host.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) &&
            host.BindFlags == D3D11_BIND_SHADER_RESOURCE && host.MipLevels == 1 &&
            host.ArraySize == 1 && host.SampleDesc.Count == 1) {
            host.Usage = D3D11_USAGE_DYNAMIC;
            host.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        } else {
            host.CPUAccessFlags = 0;
        }
    }
    host.Width = std::max(host.Width, 1u);
    host.Height = std::max(host.Height, 1u);
    const bool bc_format =
        (host.Format >= DXGI_FORMAT_BC1_TYPELESS && host.Format <= DXGI_FORMAT_BC5_SNORM) ||
        (host.Format >= DXGI_FORMAT_BC6H_TYPELESS && host.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    if (bc_format) {
        host.Width = (host.Width + 3u) & ~3u;
        host.Height = (host.Height + 3u) & ~3u;
    }
    if (host.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) {
        const bool also_depth = (host.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
        if (host.Format == DXGI_FORMAT_D16_UNORM)
            host.Format = also_depth ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R16_UNORM;
        else if (host.Format == DXGI_FORMAT_D32_FLOAT)
            host.Format = also_depth ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        else if (host.Format == DXGI_FORMAT_D24_UNORM_S8_UINT)
            host.Format = DXGI_FORMAT_R24G8_TYPELESS;
        else if (host.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
            host.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    }
    ID3D11Texture2D *created = nullptr;
    auto result = device->CreateTexture2D(&host, initial, texture ? &created : nullptr);
    while (result == E_OUTOFMEMORY && (host.Width > 4 || host.Height > 4)) {
        const UINT orig_mips =
            host.MipLevels
                ? host.MipLevels
                : 1u + static_cast<UINT>(std::bit_width(std::max(host.Width, host.Height)) - 1);
        host.Width = std::max(host.Width >> 1, 1u);
        host.Height = std::max(host.Height >> 1, 1u);
        if (host.MipLevels > 1)
            --host.MipLevels;
        const bool block_fmt =
            (host.Format >= DXGI_FORMAT_BC1_TYPELESS && host.Format <= DXGI_FORMAT_BC5_SNORM) ||
            (host.Format >= DXGI_FORMAT_BC6H_TYPELESS && host.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
        if (block_fmt && (host.Width < 4 || host.Height < 4)) {
            host.Width = std::max(host.Width, 4u);
            host.Height = std::max(host.Height, 4u);
            host.MipLevels = 1;
        }
        std::vector<D3D11_SUBRESOURCE_DATA> shifted;
        const D3D11_SUBRESOURCE_DATA *sub_init = nullptr;
        if (initial && orig_mips > (host.MipLevels ? host.MipLevels : 1u)) {
            const UINT new_mips = host.MipLevels ? host.MipLevels : 1u;
            const UINT drop = orig_mips - new_mips;
            const UINT slices = std::max(host.ArraySize, 1u);
            shifted.reserve(std::size_t{slices} * new_mips);
            for (UINT s = 0; s < slices; ++s)
                for (UINT m = 0; m < new_mips; ++m)
                    shifted.push_back(initial[s * orig_mips + drop + m]);
            sub_init = shifted.data();
        }
        result = device->CreateTexture2D(&host, sub_init, texture ? &created : nullptr);
        if (host.Width <= 4 && host.Height <= 4)
            break;
    }
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Runtime] CreateTexture2D %ux%u mips %u array %u format %u samples %u/%u "
                     "usage %u bind 0x%x cpu 0x%x misc 0x%x: 0x%08lx\n",
                     host.Width, host.Height, host.MipLevels, host.ArraySize,
                     static_cast<unsigned>(host.Format), description->SampleDesc.Count,
                     description->SampleDesc.Quality, static_cast<unsigned>(host.Usage),
                     host.BindFlags, host.CPUAccessFlags, description->MiscFlags,
                     static_cast<unsigned long>(result));
        std::fflush(stderr);
    } else if (texture) {
        if (initial && host.Usage == D3D11_USAGE_DYNAMIC && host.SampleDesc.Count <= 1)
            seed_tex_shadow(created, host, initial);
        *texture = static_cast<ID3D11Texture2D *>(wrap(created, Kind::texture2d));
    }
    // every format once: what the title draws with
    static std::atomic<std::uint64_t> seen[3]{};
    const auto format = static_cast<unsigned>(host.Format);
    if (format < 192 &&
        !(seen[format / 64].fetch_or(1ull << (format % 64)) & (1ull << (format % 64)))) {
        std::fprintf(stderr, "[Runtime] first 2D texture of format %u: %ux%u usage %u bind 0x%x\n",
                     format, host.Width, host.Height, static_cast<unsigned>(host.Usage),
                     host.BindFlags);
        std::fflush(stderr);
    }
    return result;
}

// the readable or the depth format of a depth texture's family, which the console lets
// views name loosely
DXGI_FORMAT depth_family_format(ID3D11Resource *resource, bool depth) {
    ID3D11Texture2D *texture = nullptr;
    if (!resource || FAILED(resource->QueryInterface(&texture)))
        return DXGI_FORMAT_UNKNOWN;
    D3D11_TEXTURE2D_DESC description;
    texture->GetDesc(&description);
    texture->Release();
    switch (description.Format) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return depth ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
HRESULT STDMETHODCALLTYPE create_render_target_view(void *self, void *resource,
                                                    const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                                                    ID3D11RenderTargetView **view) {
    auto *const host = static_cast<ID3D11Resource *>(unwrap(resource));
    modules::placement_host_use(host);
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    ID3D11RenderTargetView *created = nullptr;
    auto result = device->CreateRenderTargetView(host, desc, view ? &created : nullptr);
    // the console takes descriptions the host does not; the resource's own format and
    // first mip then
    if (result == E_INVALIDARG && desc)
        result = device->CreateRenderTargetView(host, nullptr, view ? &created : nullptr);
    if (FAILED(result)) {
        D3D11_TEXTURE2D_DESC texture{};
        if (ID3D11Texture2D *texture2d = nullptr;
            host && SUCCEEDED(host->QueryInterface(&texture2d))) {
            texture2d->GetDesc(&texture);
            texture2d->Release();
        }
        std::fprintf(stderr,
                     "[Runtime] CreateRenderTargetView format %u dimension %u of a %ux%u texture "
                     "of format %u bind 0x%x: 0x%08lx\n",
                     desc ? static_cast<unsigned>(desc->Format) : 0u,
                     desc ? static_cast<unsigned>(desc->ViewDimension) : 0u, texture.Width,
                     texture.Height, static_cast<unsigned>(texture.Format), texture.BindFlags,
                     static_cast<unsigned long>(result));
    } else if (view)
        *view = static_cast<ID3D11RenderTargetView *>(wrap(created, Kind::view));
    return result;
}
HRESULT STDMETHODCALLTYPE create_depth_stencil_view(void *self, void *resource,
                                                    const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
                                                    ID3D11DepthStencilView **view) {
    auto *const host = static_cast<ID3D11Resource *>(unwrap(resource));
    modules::placement_host_use(host);
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    ID3D11DepthStencilView *created = nullptr;
    auto result = device->CreateDepthStencilView(host, desc, view ? &created : nullptr);
    if (result == E_INVALIDARG && desc) {
        auto retry = *desc;
        retry.Flags &= D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
        if (const auto format = depth_family_format(host, true); format != DXGI_FORMAT_UNKNOWN)
            retry.Format = format;
        result = device->CreateDepthStencilView(host, &retry, view ? &created : nullptr);
        if (result == E_INVALIDARG)
            result = device->CreateDepthStencilView(host, nullptr, view ? &created : nullptr);
    }
    if (FAILED(result))
        std::fprintf(stderr, "[Runtime] CreateDepthStencilView format %u dimension %u: 0x%08lx\n",
                     desc ? static_cast<unsigned>(desc->Format) : 0u,
                     desc ? static_cast<unsigned>(desc->ViewDimension) : 0u,
                     static_cast<unsigned long>(result));
    else if (view)
        *view = static_cast<ID3D11DepthStencilView *>(wrap(created, Kind::view));
    return result;
}
// CreateShaderResourceView, which says what it was given when the host refuses it
struct CbShadow {
    std::vector<std::byte> bytes;
    UINT orig_size = 0;
};
std::mutex cb_mutex;
std::map<ID3D11Buffer *, CbShadow> cb_shadows;
// A constant buffer a context has mapped. For a write the title is given `staging`, which
// starts as what the buffer had, and Unmap copies it to the host's memory and the shadow.
// The host's pointer is never read: it is write-combined memory on DXVK, where reading each
// buffer back at Unmap (to keep the shadow) cost Sonic Forces a quarter of its frame rate.
// One per context, as deferred contexts map the same buffer at the same time.
struct CbMap {
    void *host = nullptr;
    bool reads = false;
    std::vector<std::byte> staging;
};
std::map<std::pair<ID3D11DeviceContext *, ID3D11Resource *>, CbMap> cb_mapped;
struct SliceCbKey {
    ID3D11DeviceContext *ctx;
    UINT stage, slot;
    bool operator<(const SliceCbKey &o) const {
        return std::tie(ctx, stage, slot) < std::tie(o.ctx, o.stage, o.slot);
    }
};
std::map<SliceCbKey, std::pair<ID3D11Buffer *, UINT>> slice_cbs;

std::mutex rect_gs_mutex;
std::map<ID3D11VertexShader *, std::vector<std::uint8_t>> vs_bytecodes;
std::map<ID3D11VertexShader *, ID3D11GeometryShader *> rect_geometry_shaders;
std::map<ID3D11VertexShader *, ID3D11GeometryShader *> quad_geometry_shaders;
std::map<void *, bool> rect_gs_bound;

template <class Shader, modules::ShaderStage Stage,
          HRESULT (STDMETHODCALLTYPE ID3D11Device::*Create)(const void *, SIZE_T,
                                                            ID3D11ClassLinkage *, Shader **)>
HRESULT STDMETHODCALLTYPE create_shader(void *self, const void *code, SIZE_T size, void *linkage,
                                        Shader **shader) {
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    auto *const host_linkage = static_cast<ID3D11ClassLinkage *>(unwrap(linkage));
    Shader *created = nullptr;
    const void *used_code = code;
    SIZE_T used_size = size;
    auto result = (device->*Create)(code, size, host_linkage, shader ? &created : nullptr);
    if (FAILED(result) && code && size) {
        const auto translated = modules::host_shader(
            Stage, {static_cast<const std::uint8_t *>(code), size}, modules::HostShaderModel::sm5);
        if (!translated.empty()) {
            used_code = translated.data();
            used_size = translated.size();
            result =
                (device->*Create)(used_code, used_size, host_linkage, shader ? &created : nullptr);
        }
    }
    if (FAILED(result)) {
        std::span<const std::uint8_t> standin;
        if constexpr (Stage == modules::ShaderStage::vertex)
            standin = modules::empty_vertex_shader();
        else if constexpr (Stage == modules::ShaderStage::pixel)
            standin = modules::empty_pixel_shader();
        else if constexpr (Stage == modules::ShaderStage::compute)
            standin = modules::empty_compute_shader();
        if (!standin.empty()) {
            used_code = standin.data();
            used_size = standin.size();
            result =
                (device->*Create)(used_code, used_size, host_linkage, shader ? &created : nullptr);
        }
    }
    if (SUCCEEDED(result) && created) {
        if constexpr (Stage == modules::ShaderStage::vertex) {
            if (used_code && used_size) {
                const auto *const p = static_cast<const std::uint8_t *>(used_code);
                const std::lock_guard lock(rect_gs_mutex);
                vs_bytecodes[created].assign(p, p + used_size);
            }
        }
        if (shader)
            *shader = static_cast<Shader *>(wrap(created, Kind::child));
    }
    return result;
}

// CreateBuffer (3): the console's own miscellaneous flags (above the desktop's 16 bits) mean
// nothing to the host, which turns the buffer down for them
HRESULT STDMETHODCALLTYPE create_buffer(void *self, const D3D11_BUFFER_DESC *desc,
                                        const D3D11_SUBRESOURCE_DATA *data, ID3D11Buffer **buffer) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    host.MiscFlags &= 0xffff;
    std::vector<std::byte> padded;
    D3D11_SUBRESOURCE_DATA padded_data{};
    if (host.BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
        host.ByteWidth = (std::max(host.ByteWidth, 16u) + 255u) & ~255u;
        if (data && data->pSysMem) {
            padded.resize(host.ByteWidth);
            std::memcpy(padded.data(), data->pSysMem, std::min(desc->ByteWidth, host.ByteWidth));
            padded_data = {padded.data(), data->SysMemPitch, data->SysMemSlicePitch};
            data = &padded_data;
        }
    }
    ID3D11Buffer *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateBuffer(&host, data, buffer ? &created : nullptr);
    if (SUCCEEDED(result) && created && (host.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        const std::lock_guard lock(cb_mutex);
        auto &shadow = cb_shadows[created];
        shadow.orig_size = desc->ByteWidth;
        shadow.bytes.assign(host.ByteWidth, std::byte{0});
        if (!padded.empty())
            shadow.bytes = std::move(padded);
    }
    if (FAILED(result))
        std::fprintf(stderr,
                     "[Runtime] CreateBuffer of %u bytes, usage %u bind 0x%x access 0x%x misc "
                     "0x%x stride %u: 0x%08lx\n",
                     desc->ByteWidth, desc->Usage, desc->BindFlags, desc->CPUAccessFlags,
                     desc->MiscFlags, desc->StructureByteStride,
                     static_cast<unsigned long>(result));
    else if (buffer)
        *buffer = static_cast<ID3D11Buffer *>(wrap(created, Kind::buffer));
    return result;
}
// The inputs a vertex shader reads that `elements` does not name, from the input signature
// of its DXBC. The console reads zeros for them and the host refuses the layout, so they
// are given a vertex stream of their own that nothing is ever bound to.
constexpr UINT unbound_stream = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1;
void add_missing_inputs(std::vector<D3D11_INPUT_ELEMENT_DESC> &elements, const void *code,
                        SIZE_T size) {
    const auto *const bytes = static_cast<const std::uint8_t *>(code);
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        if (at + 4 <= size)
            std::memcpy(&value, bytes + at, 4);
        return value;
    };
    if (!code || size < 32 || std::memcmp(code, "DXBC", 4))
        return;
    for (std::uint32_t chunk = 0; chunk < word(28); ++chunk) {
        const std::size_t at = word(32 + 4 * chunk);
        const bool wide = at + 4 <= size && !std::memcmp(bytes + at, "ISG1", 4);
        if (at + 16 > size || (!wide && std::memcmp(bytes + at, "ISGN", 4)))
            continue;
        const std::size_t data = at + 8, stride = wide ? 32 : 24;
        for (std::uint32_t index = 0; index < word(data); ++index) {
            const auto entry = data + 8 + index * stride + (wide ? 4 : 0);
            const auto name = data + word(entry);
            if (entry + 24 > size || name >= size || word(entry + 8)) // a system value
                continue;
            const auto *const semantic = reinterpret_cast<const char *>(bytes + name);
            if (!std::memchr(semantic, 0, size - name))
                continue;
            const auto number = word(entry + 4);
            const bool named = std::any_of(elements.begin(), elements.end(), [&](const auto &e) {
                return e.SemanticIndex == number && !_stricmp(e.SemanticName, semantic);
            });
            if (named)
                continue;
            const auto type = word(entry + 12); // 1 unsigned, 2 signed, 3 float
            elements.push_back({semantic, number,
                                type == 1   ? DXGI_FORMAT_R32G32B32A32_UINT
                                : type == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                            : DXGI_FORMAT_R32G32B32A32_FLOAT,
                                unbound_stream, 0, D3D11_INPUT_PER_VERTEX_DATA, 0});
        }
    }
}
// CreateInputLayout (11): the console's R10G10B10_SNORM_A2_UNORM (189), what packed normals
// are in, is no vertex format of the host's. Its bits are read unsigned there.
HRESULT STDMETHODCALLTYPE create_input_layout(void *self, const D3D11_INPUT_ELEMENT_DESC *elements,
                                              UINT count, const void *code, SIZE_T size,
                                              ID3D11InputLayout **layout) {
    std::vector<D3D11_INPUT_ELEMENT_DESC> host(elements, elements + (elements ? count : 0));
    for (auto &element : host)
        if (element.Format == static_cast<DXGI_FORMAT>(189))
            element.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    ID3D11InputLayout *created = nullptr;
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    auto result =
        device->CreateInputLayout(host.data(), count, code, size, layout ? &created : nullptr);
    if (result == E_INVALIDARG) {
        add_missing_inputs(host, code, size);
        if (host.size() > count)
            result = device->CreateInputLayout(host.data(), static_cast<UINT>(host.size()), code,
                                               size, layout ? &created : nullptr);
    }
    if (FAILED(result) && code && size) {
        const auto translated = modules::host_shader(
            modules::ShaderStage::vertex, {static_cast<const std::uint8_t *>(code), size},
            modules::HostShaderModel::sm5);
        if (!translated.empty()) {
            host.assign(elements, elements + (elements ? count : 0));
            for (auto &element : host)
                if (element.Format == static_cast<DXGI_FORMAT>(189))
                    element.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            result = device->CreateInputLayout(host.data(), count, translated.data(),
                                               translated.size(), layout ? &created : nullptr);
            if (result == E_INVALIDARG) {
                add_missing_inputs(host, translated.data(), translated.size());
                if (host.size() > count)
                    result = device->CreateInputLayout(host.data(), static_cast<UINT>(host.size()),
                                                       translated.data(), translated.size(),
                                                       layout ? &created : nullptr);
            }
        }
    }
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Runtime] CreateInputLayout: 0x%08lx, signature of %zu bytes%s, elements:",
                     static_cast<unsigned long>(result), size,
                     code && size >= 4 && !std::memcmp(code, "DXBC", 4) ? "" : " (not DXBC)");
        for (const auto &element : host)
            std::fprintf(
                stderr, " %s%u/%u@%u+%u(%u,%u)", element.SemanticName, element.SemanticIndex,
                static_cast<unsigned>(element.Format), element.InputSlot, element.AlignedByteOffset,
                static_cast<unsigned>(element.InputSlotClass), element.InstanceDataStepRate);
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    } else if (layout) {
        *layout = static_cast<ID3D11InputLayout *>(wrap(created, Kind::child));
    }
    return result;
}
HRESULT STDMETHODCALLTYPE create_texture1d(void *self, const D3D11_TEXTURE1D_DESC *desc,
                                           const D3D11_SUBRESOURCE_DATA *data,
                                           ID3D11Texture1D **texture) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    host.MiscFlags &= 0xffff;
    host.Width = std::max(host.Width, 1u);
    if (host.Usage == D3D11_USAGE_DYNAMIC)
        host.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    else if (host.Usage == D3D11_USAGE_DEFAULT)
        host.CPUAccessFlags = 0;
    ID3D11Texture1D *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateTexture1D(&host, data, texture ? &created : nullptr);
    if (SUCCEEDED(result) && texture)
        *texture = static_cast<ID3D11Texture1D *>(wrap(created, Kind::texture1d));
    return result;
}
// CreateTexture3D (6), likewise
HRESULT STDMETHODCALLTYPE create_texture3d(void *self, const D3D11_TEXTURE3D_DESC *desc,
                                           const D3D11_SUBRESOURCE_DATA *data,
                                           ID3D11Texture3D **texture) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    host.MiscFlags &= 0xffff;
    ID3D11Texture3D *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateTexture3D(&host, data, texture ? &created : nullptr);
    if (FAILED(result))
        std::fprintf(stderr,
                     "[Runtime] CreateTexture3D %ux%ux%u mips %u format %u bind 0x%x: %lx\n",
                     desc->Width, desc->Height, desc->Depth, desc->MipLevels,
                     static_cast<unsigned>(desc->Format), desc->BindFlags,
                     static_cast<unsigned long>(result));
    else if (texture)
        *texture = static_cast<ID3D11Texture3D *>(wrap(created, Kind::texture3d));
    return result;
}
// CreateDeferredContext (27) and CreateDeferredContextX (68): the console's flags say how the
// title means to use the context's command lists (long lived, as bundles, with objects it
// keeps alive itself). The host takes no flags at all and needs none of that told.
HRESULT STDMETHODCALLTYPE create_deferred_context(void *self, UINT, void **context) {
    ID3D11DeviceContext *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateDeferredContext(0, context ? &created : nullptr);
    if (SUCCEEDED(result) && context)
        *context = wrap(created, Kind::context);
    return result;
}
HRESULT STDMETHODCALLTYPE create_shader_resource_view(void *self, void *resource,
                                                      const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                                                      ID3D11ShaderResourceView **view) {
    auto *const host = static_cast<ID3D11Resource *>(unwrap(resource));
    modules::placement_host_use(host);
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    ID3D11ShaderResourceView *created = nullptr;
    auto result = device->CreateShaderResourceView(host, desc, view ? &created : nullptr);
    if (result == E_INVALIDARG && desc) {
        auto retry = *desc;
        retry.Format = depth_family_format(host, false);
        if (retry.Format != DXGI_FORMAT_UNKNOWN && retry.Format != desc->Format)
            result = device->CreateShaderResourceView(host, &retry, view ? &created : nullptr);
    }
    if (result == E_INVALIDARG && desc && host) {
        if (ID3D11Texture2D *tex = nullptr; SUCCEEDED(host->QueryInterface(&tex))) {
            D3D11_TEXTURE2D_DESC of{};
            tex->GetDesc(&of);
            tex->Release();
            const UINT max_mips = std::max(of.MipLevels, 1u);
            auto clamped = *desc;
            if (clamped.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                clamped.Texture2D.MostDetailedMip =
                    std::min(clamped.Texture2D.MostDetailedMip, max_mips - 1u);
                const UINT rem = max_mips - clamped.Texture2D.MostDetailedMip;
                if (clamped.Texture2D.MipLevels == 0 || clamped.Texture2D.MipLevels > rem)
                    clamped.Texture2D.MipLevels = rem;
                result =
                    device->CreateShaderResourceView(host, &clamped, view ? &created : nullptr);
            } else if (clamped.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
                clamped.Texture2DArray.MostDetailedMip =
                    std::min(clamped.Texture2DArray.MostDetailedMip, max_mips - 1u);
                const UINT rem = max_mips - clamped.Texture2DArray.MostDetailedMip;
                if (clamped.Texture2DArray.MipLevels == 0 || clamped.Texture2DArray.MipLevels > rem)
                    clamped.Texture2DArray.MipLevels = rem;
                result =
                    device->CreateShaderResourceView(host, &clamped, view ? &created : nullptr);
            } else if (clamped.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE) {
                clamped.TextureCube.MostDetailedMip =
                    std::min(clamped.TextureCube.MostDetailedMip, max_mips - 1u);
                const UINT rem = max_mips - clamped.TextureCube.MostDetailedMip;
                if (clamped.TextureCube.MipLevels == 0 || clamped.TextureCube.MipLevels > rem)
                    clamped.TextureCube.MipLevels = rem;
                result =
                    device->CreateShaderResourceView(host, &clamped, view ? &created : nullptr);
            }
        }
    }
    if (result == E_INVALIDARG && desc && desc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
        desc->Format != DXGI_FORMAT_UNKNOWN) {
        if (ID3D11Texture2D *tex = nullptr; host && SUCCEEDED(host->QueryInterface(&tex))) {
            D3D11_TEXTURE2D_DESC of{};
            tex->GetDesc(&of);
            tex->Release();
            if (of.SampleDesc.Count > 1 || of.Format != desc->Format) {
                const std::uint64_t zero = 0;
                const D3D11_SUBRESOURCE_DATA init{&zero, 8, 8};
                D3D11_TEXTURE2D_DESC dummy{1,
                                           1,
                                           1,
                                           1,
                                           desc->Format,
                                           {1, 0},
                                           D3D11_USAGE_DEFAULT,
                                           D3D11_BIND_SHADER_RESOURCE,
                                           0,
                                           0};
                ID3D11Texture2D *fallback = nullptr;
                if (SUCCEEDED(device->CreateTexture2D(&dummy, &init, &fallback)) && fallback) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC fallback_desc{};
                    fallback_desc.Format = desc->Format;
                    fallback_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    fallback_desc.Texture2D.MostDetailedMip = 0;
                    fallback_desc.Texture2D.MipLevels = 1;
                    result = device->CreateShaderResourceView(fallback, &fallback_desc,
                                                              view ? &created : nullptr);
                    fallback->Release();
                }
            }
        }
    }
    if (FAILED(result)) {
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        if (host)
            host->GetType(&dimension);
        std::fprintf(
            stderr,
            "[Runtime] CreateShaderResourceView of a resource of dimension %u: format %u "
            "view dimension %u, words %08x %08x %08x %08x: 0x%08lx\n",
            static_cast<unsigned>(dimension), desc ? static_cast<unsigned>(desc->Format) : 0u,
            desc ? static_cast<unsigned>(desc->ViewDimension) : 0u,
            desc ? desc->Buffer.FirstElement : 0u, desc ? desc->Buffer.NumElements : 0u,
            desc ? desc->Texture2DArray.FirstArraySlice : 0u,
            desc ? desc->Texture2DArray.ArraySize : 0u, static_cast<unsigned long>(result));
        if (ID3D11Texture2D *texture = nullptr; host && SUCCEEDED(host->QueryInterface(&texture))) {
            D3D11_TEXTURE2D_DESC of;
            texture->GetDesc(&of);
            texture->Release();
            std::fprintf(stderr, "[Runtime] the texture: %ux%u format %u samples %u bind 0x%x\n",
                         of.Width, of.Height, static_cast<unsigned>(of.Format), of.SampleDesc.Count,
                         of.BindFlags);
        }
        std::fflush(stderr);
    } else if (view) {
        *view = static_cast<ID3D11ShaderResourceView *>(wrap(created, Kind::view));
    }
    return result;
}

// ID3D11DMAEngineContextX: copies, fills and fences of the console's
// copy engine, recorded on a deferred context of the host and run by Submit
ID3D11DeviceContext *dma_host(void *self) {
    return static_cast<ID3D11DeviceContext *>(unwrap(self));
}
std::atomic<UINT64> dma_fences{0};
UINT STDMETHODCALLTYPE dma_type(void *) { return D3D11_DEVICE_CONTEXT_DEFERRED; }
void STDMETHODCALLTYPE dma_copy_resource(void *self, void *destination, void *source, UINT) {
    modules::placement_host_use(unwrap(destination));
    modules::placement_host_use(unwrap(source));
    dma_host(self)->CopyResource(static_cast<ID3D11Resource *>(unwrap(destination)),
                                 static_cast<ID3D11Resource *>(unwrap(source)));
}
void STDMETHODCALLTYPE dma_copy_region(void *self, void *destination, UINT subresource, UINT x,
                                       UINT y, UINT z, void *source, UINT source_subresource,
                                       const D3D11_BOX *box, UINT) {
    modules::placement_host_use(unwrap(destination));
    modules::placement_host_use(unwrap(source));
    dma_host(self)->CopySubresourceRegion(
        static_cast<ID3D11Resource *>(unwrap(destination)), subresource, x, y, z,
        static_cast<ID3D11Resource *>(unwrap(source)), source_subresource, box);
}
UINT64 STDMETHODCALLTYPE dma_insert_fence(void *, UINT) { return ++dma_fences; }
HRESULT STDMETHODCALLTYPE dma_submit(void *self) {
    auto *const deferred = dma_host(self);
    ID3D11CommandList *list = nullptr;
    auto result = deferred->FinishCommandList(FALSE, &list);
    if (FAILED(result))
        return result;
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *immediate = nullptr;
    deferred->GetDevice(&device);
    device->GetImmediateContext(&immediate);
    immediate->ExecuteCommandList(list, FALSE);
    immediate->Release();
    device->Release();
    list->Release();
    return S_OK;
}
// on memory the CPU sees, which is where the title points the copy engine at
void STDMETHODCALLTYPE dma_copy_memory(void *, void *destination, const void *source, UINT64 size) {
    std::memmove(destination, source, size);
}
void STDMETHODCALLTYPE dma_fill_memory(void *, void *destination, UINT64 size, UINT value) {
    auto *const words = static_cast<UINT *>(destination);
    for (UINT64 i = 0; i < size / 4; ++i)
        words[i] = value;
}
void STDMETHODCALLTYPE dma_timestamp(void *, UINT64 *destination) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    *destination = static_cast<UINT64>(now.QuadPart);
}
void STDMETHODCALLTYPE dma_write_value(void *, UINT *destination, UINT value) {
    *destination = value;
}
void STDMETHODCALLTYPE dma_write_value64(void *, UINT64 *destination, UINT64 value, UINT) {
    *destination = value;
}
// LZDecompressMemory (25): the copy engine inflates what a title packed with zlib, with the
// stream's header or without. Nothing says how much room there is: what comes out is
// what the title packed.
std::atomic<UINT> dma_error{0};
HRESULT STDMETHODCALLTYPE dma_inflate(void *, void *destination, const void *source, UINT size,
                                      UINT) {
    const auto *const bytes = static_cast<const std::uint8_t *>(source);
    std::vector<std::uint8_t> plain;
    bool done = modules::inflate_zlib({bytes, size}, plain);
    if (!done) {
        std::vector<std::uint8_t> headed{0x78, 0x01};
        headed.insert(headed.end(), bytes, bytes + size);
        plain.clear();
        done = modules::inflate_zlib(headed, plain);
    }
    if (!done) {
        if (static std::atomic<int> shown{0}; shown++ < 4) {
            std::fprintf(stderr,
                         "[Runtime] LZDecompressMemory of %u bytes that are not a zlib "
                         "stream:",
                         size);
            for (UINT i = 0; i < std::min(size, 16u); ++i)
                std::fprintf(stderr, " %02x", bytes[i]);
            std::fprintf(stderr, "\n");
            std::fflush(stderr);
        }
        dma_error = 1;
        return E_FAIL;
    }
    std::memcpy(destination, plain.data(), plain.size());
    dma_error = 0;
    return S_OK;
}
void STDMETHODCALLTYPE dma_error_code(void *, UINT *destination) { *destination = dma_error; }
// GetDescX (10) of a state. Only a sampler has it: the hardware's words for the sampler, of
// which the addressing, the filters, the comparison and the levels are filled in from the
// host's description. The other states have a host method at that place.
std::uint64_t STDMETHODCALLTYPE state_desc_x(void *self, std::uint64_t a, std::uint64_t b,
                                             std::uint64_t c) {
    auto *const host = static_cast<IUnknown *>(unwrap(self));
    ID3D11SamplerState *sampler = nullptr;
    if (FAILED(host->QueryInterface(&sampler))) {
        using Raw =
            std::uint64_t(STDMETHODCALLTYPE *)(void *, std::uint64_t, std::uint64_t, std::uint64_t);
        return (*reinterpret_cast<Raw **>(host))[8](host, a, b, c);
    }
    D3D11_SAMPLER_DESC desc{};
    sampler->GetDesc(&desc);
    sampler->Release();
    const auto clamp = [](D3D11_TEXTURE_ADDRESS_MODE mode) -> std::uint32_t {
        return mode == D3D11_TEXTURE_ADDRESS_WRAP          ? 0
               : mode == D3D11_TEXTURE_ADDRESS_MIRROR      ? 1
               : mode == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE ? 3
               : mode == D3D11_TEXTURE_ADDRESS_BORDER      ? 6
                                                           : 2;
    };
    const auto level = [](float value) {
        return static_cast<std::uint32_t>(std::clamp(value, 0.0f, 15.99f) * 256.0f) & 0xfff;
    };
    const bool compares = desc.Filter & 0x80, anisotropic = (desc.Filter & 0x55) == 0x55;
    const std::uint32_t min_linear = desc.Filter >> 4 & 1, mag_linear = desc.Filter >> 2 & 1,
                        mip_linear = desc.Filter & 1;
    std::uint32_t ratio = 0;
    for (UINT most = desc.MaxAnisotropy; anisotropic && most > 1 && ratio < 4; most >>= 1)
        ++ratio;
    const std::uint32_t words[4] = {
        clamp(desc.AddressU) | clamp(desc.AddressV) << 3 | clamp(desc.AddressW) << 6 | ratio << 9 |
            (compares ? (desc.ComparisonFunc - 1u) & 7 : 0u) << 12,
        level(desc.MinLOD) | level(desc.MaxLOD) << 12,
        (static_cast<std::uint32_t>(static_cast<int>(desc.MipLODBias * 256.0f)) & 0x3fff) |
            mag_linear << 20 | min_linear << 22 | (1u + mip_linear) << 26,
        0};
    std::memcpy(reinterpret_cast<void *>(a), words, sizeof words);
    return 0;
}
// CreateSamplerStateX (67): a sampler from the hardware's words, the other way round
HRESULT STDMETHODCALLTYPE create_sampler_state_x(void *self, const std::uint32_t *words,
                                                 void **state) {
    if (!words || !state)
        return E_INVALIDARG;
    const auto address = [](std::uint32_t clamp) {
        return clamp == 0   ? D3D11_TEXTURE_ADDRESS_WRAP
               : clamp == 1 ? D3D11_TEXTURE_ADDRESS_MIRROR
               : clamp == 3 ? D3D11_TEXTURE_ADDRESS_MIRROR_ONCE
               : clamp == 6 ? D3D11_TEXTURE_ADDRESS_BORDER
                            : D3D11_TEXTURE_ADDRESS_CLAMP;
    };
    const auto level = [](std::uint32_t value) {
        return value >= 0xff0 ? D3D11_FLOAT32_MAX : static_cast<float>(value) / 256.0f;
    };
    D3D11_SAMPLER_DESC desc{};
    desc.AddressU = address(words[0] & 7);
    desc.AddressV = address(words[0] >> 3 & 7);
    desc.AddressW = address(words[0] >> 6 & 7);
    const auto ratio = words[0] >> 9 & 7, compare = words[0] >> 12 & 7;
    desc.MaxAnisotropy = 1u << std::min(ratio, 4u);
    UINT filter = ratio ? 0x55
                        : (words[2] >> 22 & 1) << 4 | (words[2] >> 20 & 1) << 2 |
                              ((words[2] >> 26 & 3) == 2 ? 1u : 0u);
    if (compare)
        filter |= 0x80;
    desc.Filter = static_cast<D3D11_FILTER>(filter);
    desc.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(compare ? compare + 1 : 1);
    desc.MinLOD = level(words[1] & 0xfff);
    desc.MaxLOD = level(words[1] >> 12 & 0xfff);
    desc.MipLODBias = static_cast<float>(static_cast<int>(words[2] << 18) >> 18) / 256.0f;
    ID3D11SamplerState *host = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))->CreateSamplerState(&desc, &host);
    *state = SUCCEEDED(result) ? wrap(host, Kind::state) : nullptr;
    return result;
}
Layout dma() {
    Layout result{"DMA engine context"};
    device_child(result);
    result.vtable[9] = custom(&dma_type);
    result.vtable[10] = custom(&dma_copy_resource);
    result.vtable[11] = custom(&dma_copy_region);
    result.vtable[17] = custom(&dma_insert_fence);
    result.vtable[18] = {Method::ignore}; // InsertWaitOnFence: everything is done in order
    result.vtable[19] = custom(&dma_submit);
    result.vtable[20] = custom(&dma_error_code);
    result.vtable[21] = {Method::ignore}; // CopyLastErrorCodeToBuffer
    result.vtable[22] = custom(&dma_copy_memory);
    result.vtable[23] = custom(&dma_fill_memory);
    result.vtable[27] = custom(&dma_timestamp);
    result.vtable[29] = custom(&dma_write_value);
    result.vtable[25] = custom(&dma_inflate);
    result.vtable[30] = {Method::ignore}; // InsertWaitOnMemory
    result.vtable[31] = custom(&dma_write_value64);
    for (std::size_t slot : {32, 33, 34}) // PIX events
        result.vtable[slot] = {Method::ignore};
    return result;
}
// ID3D11ComputeContextX: compute work a title records apart from its drawing, on a deferred
// context of the host that is run where the title flushes it or puts a fence in. The
// methods after the device child's are, from 9: GetType, Dispatch, DispatchIndirect, the
// CSSet... ones, the placement ones, copies, clears, InsertFence (25), InsertWaitOnFence,
// Flush, ClearState.
template <class T> std::vector<T *> hosts_of(T *const *objects, UINT count) {
    std::vector<T *> hosts(count);
    for (UINT i = 0; objects && i < count; ++i)
        modules::placement_host_use(hosts[i] = static_cast<T *>(unwrap(objects[i])));
    return hosts;
}
void STDMETHODCALLTYPE compute_dispatch(void *self, UINT x, UINT y, UINT z) {
    dma_host(self)->Dispatch(x, y, z);
}
void STDMETHODCALLTYPE compute_dispatch_indirect(void *self, void *arguments, UINT offset) {
    modules::placement_host_use(unwrap(arguments));
    dma_host(self)->DispatchIndirect(static_cast<ID3D11Buffer *>(unwrap(arguments)), offset);
}
void STDMETHODCALLTYPE compute_resources(void *self, UINT first, UINT count,
                                         ID3D11ShaderResourceView *const *views) {
    dma_host(self)->CSSetShaderResources(first, count, hosts_of(views, count).data());
}
void STDMETHODCALLTYPE compute_unordered(void *self, UINT first, UINT count,
                                         ID3D11UnorderedAccessView *const *views,
                                         const UINT *initial) {
    dma_host(self)->CSSetUnorderedAccessViews(first, count, hosts_of(views, count).data(), initial);
}
void STDMETHODCALLTYPE compute_shader(void *self, void *shader) {
    dma_host(self)->CSSetShader(static_cast<ID3D11ComputeShader *>(unwrap(shader)), nullptr, 0);
}
void STDMETHODCALLTYPE compute_samplers(void *self, UINT first, UINT count,
                                        ID3D11SamplerState *const *samplers) {
    dma_host(self)->CSSetSamplers(first, count, hosts_of(samplers, count).data());
}
void STDMETHODCALLTYPE compute_constants(void *self, UINT first, UINT count,
                                         ID3D11Buffer *const *buffers) {
    dma_host(self)->CSSetConstantBuffers(first, count, hosts_of(buffers, count).data());
}
void STDMETHODCALLTYPE compute_clear_uint(void *self, void *view, const UINT *values) {
    dma_host(self)->ClearUnorderedAccessViewUint(
        static_cast<ID3D11UnorderedAccessView *>(unwrap(view)), values);
}
void STDMETHODCALLTYPE compute_clear_float(void *self, void *view, const FLOAT *values) {
    dma_host(self)->ClearUnorderedAccessViewFloat(
        static_cast<ID3D11UnorderedAccessView *>(unwrap(view)), values);
}
UINT64 STDMETHODCALLTYPE compute_fence(void *self, UINT) {
    dma_submit(self);
    return ++dma_fences;
}
void STDMETHODCALLTYPE compute_flush(void *self) { dma_submit(self); }
void STDMETHODCALLTYPE compute_clear_state(void *self) { dma_host(self)->ClearState(); }
Layout compute() {
    Layout result{"compute context"};
    device_child(result);
    for (std::size_t slot = 9; slot < 60; ++slot)
        result.vtable[slot] = {Method::ignore}; // events, limits, cache flushes, waits
    result.vtable[10] = custom(&compute_dispatch);
    result.vtable[11] = custom(&compute_dispatch_indirect);
    result.vtable[12] = custom(&compute_resources);
    result.vtable[13] = custom(&compute_unordered);
    result.vtable[14] = custom(&compute_shader);
    result.vtable[15] = custom(&compute_samplers);
    result.vtable[16] = result.vtable[17] = custom(&compute_constants);
    for (std::size_t slot : {18, 19, 20}) // the placement ones: not seen yet
        result.vtable[slot] = {};
    result.vtable[21] = custom(&dma_copy_resource);
    result.vtable[22] = custom(&dma_copy_region);
    result.vtable[23] = custom(&compute_clear_uint);
    result.vtable[24] = custom(&compute_clear_float);
    result.vtable[25] = custom(&compute_fence);
    result.vtable[27] = custom(&compute_flush);
    result.vtable[28] = custom(&compute_clear_state);
    result.vtable[29] = custom(&dma_copy_memory);
    result.vtable[30] = custom(&dma_fill_memory);
    return result;
}
// CreateComputeContextX (73): the description sizes the console's rings
HRESULT STDMETHODCALLTYPE create_compute_context(void *self, const void *, void **context) {
    if (!context)
        return E_INVALIDARG;
    ID3D11DeviceContext *deferred = nullptr;
    const auto result =
        static_cast<ID3D11Device *>(unwrap(self))->CreateDeferredContext(0, &deferred);
    if (SUCCEEDED(result))
        *context = wrap(deferred, Kind::compute);
    return result;
}
HRESULT STDMETHODCALLTYPE create_dma_engine_context(void *self, const void *, void **context) {
    if (!context)
        return E_INVALIDARG;
    ID3D11DeviceContext *deferred = nullptr;
    const auto result =
        static_cast<ID3D11Device *>(unwrap(self))->CreateDeferredContext(0, &deferred);
    if (SUCCEEDED(result))
        *context = wrap(deferred, Kind::dma);
    return result;
}

// Placement resources live at memory the title allocated and writes itself: the host's
// copy starts from it and follows it (placement.cpp)
HRESULT STDMETHODCALLTYPE create_placement_buffer(void *self, const D3D11_BUFFER_DESC *desc,
                                                  void *address, ID3D11Buffer **buffer) {
    if (!desc)
        return E_INVALIDARG;
    if (static std::atomic<int> shown{0}; std::getenv("XV_D3D_TRACE") && shown++ < 4) {
        std::fprintf(stderr,
                     "[Runtime] placement buffer of %u bytes, usage %u bind 0x%x misc 0x%x at %p, "
                     "from %s\n",
                     desc->ByteWidth, desc->Usage, desc->BindFlags, desc->MiscFlags, address,
                     detail::guest_location(_ReturnAddress()).c_str());
        std::fflush(stderr);
    }
    auto host = *desc;
    host.MiscFlags &= 0x1 | 0x4 | 0x10 | 0x20 | 0x40 | 0x80;
    if (host.Usage == D3D11_USAGE_IMMUTABLE)
        host.Usage = D3D11_USAGE_DEFAULT;
    if (host.Usage == D3D11_USAGE_DEFAULT)
        host.CPUAccessFlags = 0;
    if (host.Usage == D3D11_USAGE_DYNAMIC)
        host.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    std::vector<std::byte> padded;
    if (host.BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
        host.ByteWidth = (std::max(host.ByteWidth, 16u) + 255u) & ~255u;
        if (address) {
            padded.resize(host.ByteWidth);
            if (readable_memory(reinterpret_cast<std::uintptr_t>(address), desc->ByteWidth))
                std::memcpy(padded.data(), address, std::min(desc->ByteWidth, host.ByteWidth));
        }
    }
    const D3D11_SUBRESOURCE_DATA initial{!padded.empty() ? padded.data() : address, 0, 0};
    ID3D11Buffer *created = nullptr;
    auto *const device = static_cast<ID3D11Device *>(unwrap(self));
    auto result =
        device->CreateBuffer(&host, (address || !padded.empty()) ? &initial : nullptr, &created);
    if (FAILED(result) && address)
        result = device->CreateBuffer(&host, nullptr, &created);
    if (FAILED(result))
        return result;
    if (host.BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
        const std::lock_guard lock(cb_mutex);
        auto &shadow = cb_shadows[created];
        shadow.orig_size = desc->ByteWidth;
        shadow.bytes.assign(host.ByteWidth, std::byte{0});
        if (!padded.empty())
            shadow.bytes = std::move(padded);
    }
    track_placement(created, address);
    if (buffer) {
        *buffer = static_cast<ID3D11Buffer *>(wrap(created, Kind::buffer));
        describe_buffer(*buffer, created, address);
    } else
        created->Release();
    return result;
}
HRESULT STDMETHODCALLTYPE create_placement_texture1d(void *self, const D3D11_TEXTURE1D_DESC *desc,
                                                     UINT, UINT, void *,
                                                     ID3D11Texture1D **texture) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    host.MiscFlags &= 0x1 | 0x4 | 0x10 | 0x20 | 0x40 | 0x80;
    ID3D11Texture1D *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateTexture1D(&host, nullptr, texture ? &created : nullptr);
    if (SUCCEEDED(result) && texture)
        *texture = static_cast<ID3D11Texture1D *>(wrap(created, Kind::texture1d));
    return result;
}
HRESULT STDMETHODCALLTYPE create_placement_texture2d(void *self, const D3D11_TEXTURE2D_DESC *desc,
                                                     UINT tile_mode, UINT pitch,
                                                     const void *address,
                                                     ID3D11Texture2D **texture) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    if (host.Usage == D3D11_USAGE_IMMUTABLE)
        host.Usage = D3D11_USAGE_DEFAULT;
    std::vector<D3D11_SUBRESOURCE_DATA> data(std::size_t{std::max(host.MipLevels, 1u)} *
                                             std::max(host.ArraySize, 1u));
    const bool initial = host.MipLevels &&
                         placement_data(host, address, data.data(), static_cast<UINT>(data.size()));
    ID3D11Texture2D *created = nullptr;
    auto result = create_texture2d(self, &host, initial ? data.data() : nullptr, &created);
    if (FAILED(result) && initial)
        result = create_texture2d(self, &host, nullptr, &created);
    if (FAILED(result))
        return result;
    if (initial || (address && (!desc->MipLevels || tile_mode > 1)))
        track_placement(static_cast<ID3D11Texture2D *>(unwrap(created)), address, tile_mode, pitch);
    if (texture)
        *texture = created;
    else
        reinterpret_cast<IUnknown *>(created)->Release();
    return result;
}
// the addresses of a renderable texture are where the GPU writes it: nothing to read there
HRESULT STDMETHODCALLTYPE create_renderable_texture2d(void *self, const D3D11_TEXTURE2D_DESC *desc,
                                                      UINT, UINT, const void *,
                                                      ID3D11Texture2D **texture) {
    return create_texture2d(self, desc, nullptr, texture);
}
HRESULT STDMETHODCALLTYPE create_placement_texture3d(void *self, const D3D11_TEXTURE3D_DESC *desc,
                                                     UINT, UINT, void *,
                                                     ID3D11Texture3D **texture) {
    if (!desc)
        return E_INVALIDARG;
    auto host = *desc;
    host.MiscFlags &= 0x1 | 0x4 | 0x10 | 0x20 | 0x40 | 0x80;
    // what the title has at the address is not given to the host: nothing to be immutable with
    if (host.Usage == D3D11_USAGE_IMMUTABLE)
        host.Usage = D3D11_USAGE_DEFAULT;
    ID3D11Texture3D *created = nullptr;
    const auto result = static_cast<ID3D11Device *>(unwrap(self))
                            ->CreateTexture3D(&host, nullptr, texture ? &created : nullptr);
    if (SUCCEEDED(result) && texture)
        *texture = static_cast<ID3D11Texture3D *>(wrap(created, Kind::texture3d));
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Runtime] CreatePlacementTexture3D %ux%ux%u mips %u format %u usage %u bind "
                     "0x%x misc 0x%x: 0x%08lx\n",
                     desc->Width, desc->Height, desc->Depth, desc->MipLevels,
                     static_cast<unsigned>(desc->Format), static_cast<unsigned>(desc->Usage),
                     desc->BindFlags, desc->MiscFlags, static_cast<unsigned long>(result));
        std::fflush(stderr);
    }
    return result;
}

// GetDescriptor (12) of a resource, and the device's Compose methods (74 to 78): an engine
// that keeps descriptors of its own asks the resource for its descriptor and the device for
// the descriptor of a view of it, and binds those with the fast-resource calls. The views
// are the host's, made once for each resource and description, and never let go of.
void STDMETHODCALLTYPE get_descriptor(void *self, std::uint32_t *descriptor) {
    if (descriptor)
        describe_resource(descriptor, self, static_cast<ID3D11Resource *>(unwrap(self)));
}
// D3D11X_RESOURCE_VIEW_DESC
struct ComposedView {
    UINT flags, unused;
    UINT64 address;
    UINT data_format, number_format;
    UINT swizzle[4];
    UINT memory_type, dimension;
    UINT words[8]; // of the view: a buffer's flags, first and count; a texture's levels, then
                   // its slices
};
// the format of a view of a typeless resource, by the console's number format
DXGI_FORMAT numbered_format(DXGI_FORMAT format, UINT number) {
    struct Family {
        DXGI_FORMAT typeless, unorm, snorm, uint, sint, real, srgb;
    };
    static constexpr DXGI_FORMAT none = DXGI_FORMAT_UNKNOWN;
    static constexpr Family families[] = {
        {DXGI_FORMAT_R32G32B32A32_TYPELESS, none, none, DXGI_FORMAT_R32G32B32A32_UINT,
         DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_FLOAT, none},
        {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM,
         DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_UINT,
         DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_FLOAT, none},
        {DXGI_FORMAT_R32G32_TYPELESS, none, none, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT,
         DXGI_FORMAT_R32G32_FLOAT, none},
        {DXGI_FORMAT_R32G32B32_TYPELESS, none, none, DXGI_FORMAT_R32G32B32_UINT,
         DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32_FLOAT, none},
        {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, none,
         DXGI_FORMAT_R10G10B10A2_UINT, none, none, none},
        {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM,
         DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SINT, none,
         DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
        {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, none, none, none, none,
         DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
        {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM,
         DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_FLOAT, none},
        {DXGI_FORMAT_R32_TYPELESS, none, none, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT,
         DXGI_FORMAT_R32_FLOAT, none},
        {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, none,
         DXGI_FORMAT_X24_TYPELESS_G8_UINT, none, none, none},
        {DXGI_FORMAT_R32G8X24_TYPELESS, none, none, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, none,
         DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, none},
        {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SNORM,
         DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SINT, none, none},
        {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_SNORM,
         DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_FLOAT, none},
        {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_UINT,
         DXGI_FORMAT_R8_SINT, none, none},
        {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, none, none, none, none,
         DXGI_FORMAT_BC1_UNORM_SRGB},
        {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, none, none, none, none,
         DXGI_FORMAT_BC2_UNORM_SRGB},
        {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, none, none, none, none,
         DXGI_FORMAT_BC3_UNORM_SRGB},
        {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, none, none, none,
         none},
        {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM, none, none, none,
         none},
        {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16, none, none,
         DXGI_FORMAT_BC6H_UF16, none},
        {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, none, none, none, none,
         DXGI_FORMAT_BC7_UNORM_SRGB},
    };
    for (const auto &family : families) {
        if (family.typeless != format)
            continue;
        const auto picked = number == 1 || number == 6 ? family.snorm
                            : number == 4              ? family.uint
                            : number == 5              ? family.sint
                            : number == 7              ? family.real
                            : number == 9              ? family.srgb
                                                       : family.unorm;
        for (const auto one : {picked, family.unorm, family.real, family.uint})
            if (one != none)
                return one;
    }
    return format;
}
// A buffer has no format of its own: the view's, by the console's data and number formats.
// One with a structure is viewed by that.
DXGI_FORMAT buffer_view_format(ID3D11Resource *resource, UINT data, UINT number) {
    if (ID3D11Buffer *buffer = nullptr; SUCCEEDED(resource->QueryInterface(&buffer))) {
        D3D11_BUFFER_DESC desc;
        buffer->GetDesc(&desc);
        buffer->Release();
        if (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)
            return DXGI_FORMAT_UNKNOWN;
    }
    static constexpr std::pair<UINT, DXGI_FORMAT> typeless[] = {
        {0x01, DXGI_FORMAT_R8_TYPELESS},           {0x02, DXGI_FORMAT_R16_TYPELESS},
        {0x03, DXGI_FORMAT_R8G8_TYPELESS},         {0x04, DXGI_FORMAT_R32_TYPELESS},
        {0x05, DXGI_FORMAT_R16G16_TYPELESS},       {0x06, DXGI_FORMAT_R11G11B10_FLOAT},
        {0x08, DXGI_FORMAT_R10G10B10A2_TYPELESS},  {0x09, DXGI_FORMAT_R10G10B10A2_TYPELESS},
        {0x0a, DXGI_FORMAT_R8G8B8A8_TYPELESS},     {0x0b, DXGI_FORMAT_R32G32_TYPELESS},
        {0x0c, DXGI_FORMAT_R16G16B16A16_TYPELESS}, {0x0d, DXGI_FORMAT_R32G32B32_TYPELESS},
        {0x0e, DXGI_FORMAT_R32G32B32A32_TYPELESS}};
    for (const auto &[console, host] : typeless)
        if (console == data)
            return numbered_format(host, number);
    return DXGI_FORMAT_UNKNOWN;
}
DXGI_FORMAT resource_format(ID3D11Resource *resource, D3D11_RESOURCE_DIMENSION &dimension) {
    resource->GetType(&dimension);
    if (ID3D11Texture2D *texture = nullptr; SUCCEEDED(resource->QueryInterface(&texture))) {
        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);
        texture->Release();
        return desc.Format;
    }
    if (ID3D11Texture3D *texture = nullptr; SUCCEEDED(resource->QueryInterface(&texture))) {
        D3D11_TEXTURE3D_DESC desc;
        texture->GetDesc(&desc);
        texture->Release();
        return desc.Format;
    }
    if (ID3D11Texture1D *texture = nullptr; SUCCEEDED(resource->QueryInterface(&texture))) {
        D3D11_TEXTURE1D_DESC desc;
        texture->GetDesc(&desc);
        texture->Release();
        return desc.Format;
    }
    return DXGI_FORMAT_UNKNOWN;
}
std::mutex composed_mutex;
std::map<std::string, IUnknown *> composed; // by resource, kind and description
std::string composed_key(char kind, const void *resource, const void *desc, std::size_t size) {
    std::string key(1, kind);
    key.append(reinterpret_cast<const char *>(&resource), sizeof resource);
    if (desc)
        key.append(static_cast<const char *>(desc), size);
    return key;
}
void report_composed(const char *what, ID3D11Resource *resource, const ComposedView *desc,
                     HRESULT result) {
    static std::atomic<int> shown{0};
    if (shown++ >= 8)
        return;
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    const auto format = resource ? resource_format(resource, dimension) : DXGI_FORMAT_UNKNOWN;
    std::fprintf(stderr,
                 "[Runtime] Compose%s of a resource of dimension %d format %d: view dimension %u "
                 "flags 0x%x format %u/%u words %u %u %u %u: 0x%08lx\n",
                 what, static_cast<int>(dimension), static_cast<int>(format),
                 desc ? desc->dimension : 0u, desc ? desc->flags : 0u,
                 desc ? desc->data_format : 0u, desc ? desc->number_format : 0u,
                 desc ? desc->words[0] : 0u, desc ? desc->words[1] : 0u, desc ? desc->words[2] : 0u,
                 desc ? desc->words[3] : 0u, static_cast<unsigned long>(result));
    if (ID3D11Buffer *buffer = nullptr; resource && SUCCEEDED(resource->QueryInterface(&buffer))) {
        D3D11_BUFFER_DESC of;
        buffer->GetDesc(&of);
        buffer->Release();
        std::fprintf(stderr, "[Runtime] the buffer: %u bytes, bind 0x%x misc 0x%x stride %u\n",
                     of.ByteWidth, of.BindFlags, of.MiscFlags, of.StructureByteStride);
    }
    std::fflush(stderr);
}
void STDMETHODCALLTYPE compose_shader_resource_view(void *self, const std::uint32_t *source,
                                                    const ComposedView *desc,
                                                    std::uint32_t *descriptor) {
    if (!descriptor)
        return;
    std::memset(descriptor, 0, 32);
    auto *const resource = source ? described_resource(source) : nullptr;
    if (!resource)
        return report_composed("ShaderResourceView", nullptr, desc, E_INVALIDARG);
    const auto key = composed_key('s', resource, desc, sizeof *desc);
    const std::lock_guard lock(composed_mutex);
    auto &view = composed[key];
    if (!view) {
        D3D11_RESOURCE_DIMENSION dimension;
        const auto format = resource_format(resource, dimension);
        D3D11_SHADER_RESOURCE_VIEW_DESC host{};
        if (desc) {
            const auto levels = desc->words[1] ? desc->words[1] : ~0u;
            host.Format = numbered_format(format, desc->number_format);
            host.ViewDimension = static_cast<D3D11_SRV_DIMENSION>(desc->dimension);
            switch (desc->dimension) {
            case 1:
                host.Format = buffer_view_format(resource, desc->data_format, desc->number_format);
                host.Buffer.FirstElement = desc->words[1];
                host.Buffer.NumElements = desc->words[2];
                if (desc->words[0] & 1) {
                    host.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
                    host.Format = DXGI_FORMAT_R32_TYPELESS;
                    host.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
                }
                break;
            case 6:
                break;
            case 7:
                host.Texture2DMSArray = {desc->words[0], desc->words[1]};
                break;
            case 3:
            case 5:
            case 10:
                host.Texture2DArray = {desc->words[0], levels, desc->words[2], desc->words[3]};
                break;
            default:
                host.Texture2D = {desc->words[0], levels};
            }
        }
        auto *const device = static_cast<ID3D11Device *>(unwrap(self));
        ID3D11ShaderResourceView *created = nullptr;
        auto result = device->CreateShaderResourceView(resource, desc ? &host : nullptr, &created);
        if (FAILED(result) && desc)
            result = device->CreateShaderResourceView(resource, nullptr, &created);
        if (FAILED(result))
            return report_composed("ShaderResourceView", resource, desc, result);
        view = created;
    }
    describe_composed(descriptor, static_cast<ID3D11ShaderResourceView *>(view));
}
void STDMETHODCALLTYPE compose_unordered_access_view(void *self, const std::uint32_t *source,
                                                     const ComposedView *desc,
                                                     std::uint32_t *descriptor) {
    if (!descriptor)
        return;
    std::memset(descriptor, 0, 32);
    auto *const resource = source ? described_resource(source) : nullptr;
    if (!resource)
        return report_composed("UnorderedAccessView", nullptr, desc, E_INVALIDARG);
    const auto key = composed_key('u', resource, desc, sizeof *desc);
    const std::lock_guard lock(composed_mutex);
    auto &view = composed[key];
    if (!view) {
        D3D11_RESOURCE_DIMENSION dimension;
        const auto format = resource_format(resource, dimension);
        D3D11_UNORDERED_ACCESS_VIEW_DESC host{};
        if (desc) {
            host.Format = numbered_format(format, desc->number_format);
            host.ViewDimension = static_cast<D3D11_UAV_DIMENSION>(desc->dimension);
            switch (desc->dimension) {
            case 1:
                host.Format = buffer_view_format(resource, desc->data_format, desc->number_format);
                host.Buffer.FirstElement = desc->words[1];
                host.Buffer.NumElements = desc->words[2];
                if (desc->words[0] & 1) {
                    host.Format = DXGI_FORMAT_R32_TYPELESS;
                    host.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
                }
                break;
            case 3:
            case 5:
            case 8:
                host.Texture2DArray = {desc->words[0], desc->words[2], desc->words[3]};
                break;
            default:
                host.Texture2D.MipSlice = desc->words[0];
            }
        }
        auto *const device = static_cast<ID3D11Device *>(unwrap(self));
        ID3D11UnorderedAccessView *created = nullptr;
        auto result = device->CreateUnorderedAccessView(resource, desc ? &host : nullptr, &created);
        if (FAILED(result) && desc)
            result = device->CreateUnorderedAccessView(resource, nullptr, &created);
        if (FAILED(result))
            return report_composed("UnorderedAccessView", resource, desc, result);
        view = created;
    }
    describe_composed(descriptor, static_cast<ID3D11UnorderedAccessView *>(view));
}
// a constant buffer's or a vertex buffer's: the buffer's address, moved on by the view's
// offset, with its stride above it, and the bytes left
void STDMETHODCALLTYPE compose_buffer_view(void *, const std::uint32_t *source,
                                           const ComposedView *desc, std::uint32_t *descriptor) {
    if (!descriptor)
        return;
    std::memset(descriptor, 0, 16);
    if (!source || !described_resource(source))
        return report_composed("BufferView", nullptr, desc, E_INVALIDARG);
    std::uint64_t address = 0;
    std::memcpy(&address, source + 2, 8);
    auto size = source[4];
    if (desc && desc->dimension == 1) {
        const auto offset = std::min(desc->words[1], size);
        address += offset;
        size -= offset;
        address |= std::uint64_t{desc->words[2] & 0x3fff} << 48;
    }
    std::memcpy(descriptor, &address, 8);
    descriptor[2] = size;
}
// D3D11X_SAMPLER_STATE_DESC
struct ComposedSampler {
    UINT flags, magnify, minify, mip, z, mode;
    D3D11_TEXTURE_ADDRESS_MODE u, v, w;
    FLOAT least, most, bias, second_bias;
    UINT anisotropy;
    FLOAT anisotropy_bias;
    UINT threshold;
    D3D11_COMPARISON_FUNC comparison;
};
void STDMETHODCALLTYPE compose_sampler_state(void *self, const ComposedSampler *desc,
                                             std::uint32_t *descriptor) {
    if (!descriptor)
        return;
    std::memset(descriptor, 0, 16);
    if (!desc)
        return;
    const auto key = composed_key('a', nullptr, desc, sizeof *desc);
    const std::lock_guard lock(composed_mutex);
    auto &sampler = composed[key];
    if (!sampler) {
        // filters: 0 point, 1 linear, from 2 anisotropic; a mip filter of 0 is none
        D3D11_SAMPLER_DESC host{};
        const bool anisotropic = desc->magnify >= 2 || desc->minify >= 2;
        const bool compares =
            desc->comparison > D3D11_COMPARISON_NEVER && desc->comparison < D3D11_COMPARISON_ALWAYS;
        UINT filter = anisotropic ? 0x55
                                  : (desc->minify & 1) << 4 | (desc->magnify & 1) << 2 |
                                        (desc->mip == 2 ? 1u : 0u);
        if (compares)
            filter |= 0x80;
        host.Filter = static_cast<D3D11_FILTER>(filter);
        const auto address = [](D3D11_TEXTURE_ADDRESS_MODE mode) {
            return mode >= D3D11_TEXTURE_ADDRESS_WRAP && mode <= D3D11_TEXTURE_ADDRESS_MIRROR_ONCE
                       ? mode
                       : D3D11_TEXTURE_ADDRESS_CLAMP;
        };
        host.AddressU = address(desc->u);
        host.AddressV = address(desc->v);
        host.AddressW = address(desc->w);
        host.MinLOD = desc->least;
        host.MaxLOD = desc->mip ? desc->most : 0.0f;
        host.MipLODBias = desc->bias;
        host.MaxAnisotropy = std::clamp(desc->anisotropy, 1u, 16u);
        host.ComparisonFunc = compares ? desc->comparison : D3D11_COMPARISON_NEVER;
        ID3D11SamplerState *created = nullptr;
        const auto result =
            static_cast<ID3D11Device *>(unwrap(self))->CreateSamplerState(&host, &created);
        if (FAILED(result)) {
            std::fprintf(stderr,
                         "[Runtime] ComposeSamplerState filters %u %u %u mode %u address %d %d %d "
                         "comparison %d: 0x%08lx\n",
                         desc->magnify, desc->minify, desc->mip, desc->mode,
                         static_cast<int>(desc->u), static_cast<int>(desc->v),
                         static_cast<int>(desc->w), static_cast<int>(desc->comparison),
                         static_cast<unsigned long>(result));
            std::fflush(stderr);
            return;
        }
        sampler = created;
    }
    describe_composed(descriptor, static_cast<ID3D11SamplerState *>(sampler));
}
void STDMETHODCALLTYPE get_timestamps(void *, UINT64 *gpu, UINT64 *cpu) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (gpu)
        *gpu = static_cast<UINT64>(now.QuadPart);
    if (cpu)
        *cpu = __rdtsc();
}
void STDMETHODCALLTYPE get_driver_statistics(void *, UINT size, void *statistics) {
    if (statistics)
        std::memset(statistics, 0, size);
}

Layout device() {
    Layout result{"device"};
    const auto set = [&](std::size_t slot, std::initializer_list<Fix> fixes = {}) {
        result.vtable[slot] = forward(slot, fixes);
    };
    for (std::size_t slot = 3; slot <= 49; ++slot)
        set(slot);
    result.vtable[3] = custom(&create_buffer);
    result.vtable[4] = custom(&create_texture1d);
    result.vtable[5] = custom(&create_texture2d);
    result.vtable[6] = custom(&create_texture3d);
    for (std::size_t slot = 7; slot <= 10; ++slot) // views of a resource
        set(slot, {in(1), created(3, Kind::view)});
    result.vtable[7] = custom(&create_shader_resource_view);
    result.vtable[9] = custom(&create_render_target_view);
    result.vtable[10] = custom(&create_depth_stencil_view);
    result.vtable[11] = custom(&create_input_layout);
    result.vtable[12] = custom(&create_shader<ID3D11VertexShader, modules::ShaderStage::vertex,
                                              &ID3D11Device::CreateVertexShader>);
    result.vtable[13] =
        custom(&create_shader<ID3D11GeometryShader, modules::ShaderStage::geometry_triangles,
                              &ID3D11Device::CreateGeometryShader>);
    set(14, {in(8), created(9, Kind::child)}); // geometry shader with stream output
    result.vtable[15] = custom(&create_shader<ID3D11PixelShader, modules::ShaderStage::pixel,
                                              &ID3D11Device::CreatePixelShader>);
    for (std::size_t slot : {16, 17})
        set(slot, {in(3), created(4, Kind::child)});
    result.vtable[18] = custom(&create_shader<ID3D11ComputeShader, modules::ShaderStage::compute,
                                              &ID3D11Device::CreateComputeShader>);
    set(19, {created(1, Kind::state)});             // class linkage
    for (std::size_t slot = 20; slot <= 26; ++slot) // states, queries, counters
        set(slot, {created(2, Kind::state)});
    result.vtable[27] = custom(&create_deferred_context);
    set(40, {out(1, Kind::context)});
    set(43, {out(1, Kind::context)});
    set(44, {created(2, Kind::context)});
    set(45, {created(2, Kind::state)});
    set(46, {created(2, Kind::state)});
    for (std::size_t slot = 50; slot <= 53; ++slot)
        set(slot);
    set(50, {out(1, Kind::context)}); // GetImmediateContext2
    set(51, {created(2, Kind::context)});
    // shared resources and context states are not something a console title has
    for (std::size_t slot : {28, 47, 48, 49})
        result.vtable[slot] = {};
    // ID3D11DeviceX (ABI 6.2.11064 on):
    // SetPrivateDataInterfaceGraphics comes after SetPrivateDataInterface, the desktop
    // methods follow one slot later, then the console's own.
    for (std::size_t slot = 54; slot > 37; --slot)
        result.vtable[slot] = result.vtable[slot - 1];
    result.vtable[37] = {Method::ignore};
    result.vtable[55] = forward(40, {out(1, Kind::context)}); // GetImmediateContextX
    for (std::size_t slot : {56, 57, 58, 60, 61, 69, 80, 81, 82, 83, 84, 85})
        result.vtable[slot] = {Method::ignore}; // hints, fences done, debug, priority
    result.vtable[59] = custom(&create_dma_engine_context);
    result.vtable[62] = custom(&create_placement_buffer);
    result.vtable[63] = custom(&create_placement_texture1d);
    result.vtable[64] = custom(&create_placement_texture2d);
    result.vtable[65] = custom(&create_placement_texture3d);
    result.vtable[66] = custom(&get_timestamps);
    result.vtable[67] = custom(&create_sampler_state_x);
    result.vtable[68] = custom(&create_deferred_context);
    result.vtable[70] = forward(21, {created(2, Kind::state)}); // CreateDepthStencilStateX
    result.vtable[71] = custom(&create_renderable_texture2d);   // ...RenderableTexture2D
    result.vtable[72] = custom(&get_driver_statistics);
    result.vtable[73] = custom(&create_compute_context);
    result.vtable[74] = custom(&compose_shader_resource_view);
    result.vtable[75] = custom(&compose_unordered_access_view);
    result.vtable[76] = result.vtable[77] = custom(&compose_buffer_view);
    result.vtable[78] = custom(&compose_sampler_state);
    return result;
}

// what follows each frame the title presents, whichever way it does
void presented() {
    modules::frame_watchdog();
    collect_released();
    signal_frame_notifications();
    if (auto *const window = winrt::current_title_window()) {
        window->show();
        static std::atomic<int> frames{0};
        if (++frames == 120) { // once it has had time to appear
            std::fprintf(stderr, "[Runtime] title surface %s\n", window->describe().c_str());
            std::fflush(stderr);
        }
    }
}
void average(ID3D11Texture2D *texture, const char *what) {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    texture->GetDevice(&device);
    device->GetImmediateContext(&context);
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.MipLevels = 1;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging))) {
        context->CopySubresourceRegion(staging, 0, 0, 0, 0, texture, 0, nullptr);
        if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
            d3d12x::report_picture(static_cast<const std::uint8_t *>(mapped.pData), mapped.RowPitch,
                                   desc.Width, desc.Height, desc.Format, what);
            if (const auto *bmp = std::getenv("XV_D3D_PROBE_BMP");
                bmp && *bmp && std::strcmp(what, "back buffer") == 0 &&
                (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                 desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM)) {
                if (auto *out = std::fopen(bmp, "wb")) {
                    const UINT w = desc.Width, h = desc.Height, bytes = w * 4 * h;
                    std::uint8_t hdr[54]{'B', 'M'};
                    const UINT fsz = 54 + bytes, off = 54, dib = 40;
                    const INT32 sw = static_cast<INT32>(w), sh = -static_cast<INT32>(h);
                    const UINT16 planes = 1, bpp = 32;
                    std::memcpy(hdr + 2, &fsz, 4);
                    std::memcpy(hdr + 10, &off, 4);
                    std::memcpy(hdr + 14, &dib, 4);
                    std::memcpy(hdr + 18, &sw, 4);
                    std::memcpy(hdr + 22, &sh, 4);
                    std::memcpy(hdr + 26, &planes, 2);
                    std::memcpy(hdr + 28, &bpp, 2);
                    std::fwrite(hdr, 1, 54, out);
                    std::vector<std::uint8_t> row(w * 4);
                    for (UINT y = 0; y < h; ++y) {
                        const auto *src =
                            static_cast<const std::uint8_t *>(mapped.pData) + y * mapped.RowPitch;
                        for (UINT x = 0; x < w; ++x) {
                            const bool rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
                            row[x * 4 + 0] = src[x * 4 + (rgba ? 2 : 0)];
                            row[x * 4 + 1] = src[x * 4 + 1];
                            row[x * 4 + 2] = src[x * 4 + (rgba ? 0 : 2)];
                            row[x * 4 + 3] = 255;
                        }
                        std::fwrite(row.data(), 1, w * 4, out);
                    }
                    std::fclose(out);
                }
            }
            context->Unmap(staging, 0);
        }
        staging->Release();
    }
    context->Release();
    device->Release();
}
bool probing() {
    static const bool enabled = std::getenv("XV_D3D_PROBE") != nullptr;
    return enabled;
}
int probe_target_frame() {
    static const int at = [] {
        const auto *const text = std::getenv("XV_D3D_PROBE");
        const int frame = text ? std::atoi(text) : 0;
        return frame > 1 ? frame : 300;
    }();
    return at;
}
int probe_detail_draw() {
    static const int at = [] {
        const auto *const text = std::getenv("XV_D3D_PROBE_DRAW");
        return text ? std::atoi(text) : 0;
    }();
    return at;
}
std::atomic<int> probe_frames{0};
std::mutex probe_rt_mutex;
std::vector<ID3D11Texture2D *> probe_rts;
std::atomic<int> probe_draws_logged{0};

void probe_draw(ID3D11DeviceContext *host) {
    if (!probing() || probe_frames.load(std::memory_order_relaxed) != probe_target_frame() - 1)
        return;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11DepthStencilView *dsv = nullptr;
    host->OMGetRenderTargets(1, &rtv, &dsv);
    UINT rtw = 0, rth = 0, rtf = 0;
    if (rtv) {
        ID3D11Resource *res = nullptr;
        rtv->GetResource(&res);
        if (res) {
            D3D11_RESOURCE_DIMENSION dim{};
            res->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                auto *tex = static_cast<ID3D11Texture2D *>(res);
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                rtw = td.Width;
                rth = td.Height;
                rtf = static_cast<UINT>(td.Format);
                const std::lock_guard lock(probe_rt_mutex);
                if (probe_rts.size() < 8 &&
                    std::find(probe_rts.begin(), probe_rts.end(), tex) == probe_rts.end()) {
                    tex->AddRef();
                    probe_rts.push_back(tex);
                }
            }
            res->Release();
        }
    }
    const int n = ++probe_draws_logged;
    if (n <= 60) {
        UINT nvp = 1, nsc = 1;
        D3D11_VIEWPORT vp{};
        D3D11_RECT sc{};
        host->RSGetViewports(&nvp, &vp);
        host->RSGetScissorRects(&nsc, &sc);
        ID3D11VertexShader *vs = nullptr;
        ID3D11PixelShader *ps = nullptr;
        ID3D11InputLayout *il = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topo{};
        ID3D11Buffer *vb = nullptr;
        ID3D11Buffer *vcbs[14]{}, *pcbs[14]{};
        UINT vbs = 0, vbo = 0, vmask = 0, pmask = 0;
        ID3D11ShaderResourceView *psrvs[4]{};
        ID3D11RasterizerState *rs = nullptr;
        ID3D11DepthStencilState *dss = nullptr;
        ID3D11BlendState *bs = nullptr;
        D3D11_RASTERIZER_DESC rsd{};
        D3D11_DEPTH_STENCIL_DESC dsd{};
        D3D11_BLEND_DESC bsd{};
        host->VSGetShader(&vs, nullptr, nullptr);
        host->PSGetShader(&ps, nullptr, nullptr);
        host->IAGetInputLayout(&il);
        host->IAGetPrimitiveTopology(&topo);
        host->IAGetVertexBuffers(0, 1, &vb, &vbs, &vbo);
        host->VSGetConstantBuffers(0, 14, vcbs);
        host->PSGetConstantBuffers(0, 14, pcbs);
        host->PSGetShaderResources(0, 4, psrvs);
        host->RSGetState(&rs);
        host->OMGetDepthStencilState(&dss, nullptr);
        host->OMGetBlendState(&bs, nullptr, nullptr);
        if (rs) {
            rs->GetDesc(&rsd);
            rs->Release();
        }
        if (dss) {
            dss->GetDesc(&dsd);
            dss->Release();
        }
        if (bs) {
            bs->GetDesc(&bsd);
            bs->Release();
        }
        for (UINT s = 0; s < 14; ++s) {
            if (vcbs[s]) {
                vmask |= 1u << s;
                vcbs[s]->Release();
            }
            if (pcbs[s]) {
                pmask |= 1u << s;
                pcbs[s]->Release();
            }
        }
        std::string srv_info;
        for (UINT s = 0; s < 4; ++s) {
            if (!psrvs[s])
                continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            psrvs[s]->GetDesc(&sd);
            UINT sw = 0, sh = 0, tf = 0;
            if (ID3D11Resource *sr = nullptr; (psrvs[s]->GetResource(&sr), sr)) {
                if (ID3D11Texture2D *st = nullptr; SUCCEEDED(sr->QueryInterface(&st))) {
                    D3D11_TEXTURE2D_DESC stdc{};
                    st->GetDesc(&stdc);
                    sw = stdc.Width;
                    sh = stdc.Height;
                    tf = static_cast<UINT>(stdc.Format);
                    // XV_D3D_PROBE_DRAW=<n>: what the textures of that draw hold
                    // (32-bit formats only: the average reads four bytes a pixel)
                    if ((probe_detail_draw() == n || probe_detail_draw() < 0) &&
                        (tf == 87 || tf == 88 || tf == 91 || (tf >= 23 && tf <= 32)))
                        average(st, ("draw " + std::to_string(n) + " texture " + std::to_string(s))
                                        .c_str());
                    st->Release();
                }
                sr->Release();
            }
            srv_info += " t" + std::to_string(s) + "=" + std::to_string(sw) + "x" +
                        std::to_string(sh) + "(" + std::to_string(sd.Format) + "/" +
                        std::to_string(tf) + ")";
            psrvs[s]->Release();
        }
        std::fprintf(
            stderr,
            "[Probe] draw #%d: rtv=%ux%u(fmt %u) dsv=%d vp=%.0fx%.0f sc=%ld,%ld..%ld,%ld(en=%d) "
            "cull=%d z=%d(fn=%d) wmask=0x%x vs=%d ps=%d il=%d topo=%u vb=%d(s=%u,o=%u) "
            "vcbs=0x%x pcbs=0x%x%s\n",
            n, rtw, rth, rtf, dsv != nullptr, vp.Width, vp.Height, sc.left, sc.top, sc.right,
            sc.bottom, rsd.ScissorEnable, static_cast<int>(rsd.CullMode), dsd.DepthEnable,
            static_cast<int>(dsd.DepthFunc), bsd.RenderTarget[0].RenderTargetWriteMask,
            vs != nullptr, ps != nullptr, il != nullptr, static_cast<unsigned>(topo), vb != nullptr,
            vbs, vbo, vmask, pmask, srv_info.c_str());
        if (probe_detail_draw() == n || probe_detail_draw() < 0) {
            const auto &b = bsd.RenderTarget[0];
            std::fprintf(stderr,
                         "[Probe] draw #%d: blend %d (%d %d %d, alpha %d %d %d) depth write %d "
                         "stencil %d viewport %.0f,%.0f depth %.2f..%.2f\n",
                         n, b.BlendEnable, static_cast<int>(b.SrcBlend),
                         static_cast<int>(b.DestBlend), static_cast<int>(b.BlendOp),
                         static_cast<int>(b.SrcBlendAlpha), static_cast<int>(b.DestBlendAlpha),
                         static_cast<int>(b.BlendOpAlpha), static_cast<int>(dsd.DepthWriteMask),
                         dsd.StencilEnable, vp.TopLeftX, vp.TopLeftY, vp.MinDepth, vp.MaxDepth);
            // the vertex buffer's last 256 bytes written: a ring of quads fills from the start
            if (vb) {
                D3D11_BUFFER_DESC bd{};
                vb->GetDesc(&bd);
                std::fprintf(stderr, "[Probe] draw #%d: vertex buffer %u bytes usage %d\n", n,
                             bd.ByteWidth, static_cast<int>(bd.Usage));
                // what it holds: where the written part is, and the vertices at
                // XV_D3D_PROBE_VERTEX (a start vertex, as XV_D3D_SEQ shows the draw's)
                ID3D11Device *device = nullptr;
                host->GetDevice(&device);
                bd.Usage = D3D11_USAGE_STAGING;
                bd.BindFlags = 0;
                bd.MiscFlags = 0;
                bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ID3D11Buffer *copy = nullptr;
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(device->CreateBuffer(&bd, nullptr, &copy))) {
                    host->CopyResource(copy, vb);
                    if (SUCCEEDED(host->Map(copy, 0, D3D11_MAP_READ, 0, &mapped))) {
                        const auto *const bytes = static_cast<const std::uint8_t *>(mapped.pData);
                        std::size_t first = bd.ByteWidth, last = 0, set = 0;
                        for (std::size_t i = 0; i < bd.ByteWidth; ++i)
                            if (bytes[i]) {
                                first = std::min(first, i);
                                last = i;
                                ++set;
                            }
                        std::fprintf(stderr,
                                     "[Probe] draw #%d: vertex data: %zu bytes set, 0x%zx..0x%zx\n",
                                     n, set, first, last);
                        const auto *const text = std::getenv("XV_D3D_PROBE_VERTEX");
                        const std::size_t start = text ? std::strtoul(text, nullptr, 0) : 0;
                        for (std::size_t v = start; vbs && v < start + 4; ++v) {
                            if ((v + 1) * vbs > bd.ByteWidth)
                                break;
                            std::string line;
                            char word[40];
                            for (UINT at = 0; at + 4 <= vbs; at += 4) {
                                float f;
                                std::uint32_t u;
                                std::memcpy(&f, bytes + v * vbs + at, 4);
                                std::memcpy(&u, bytes + v * vbs + at, 4);
                                std::snprintf(word, sizeof word, " %g(%08x)", f, u);
                                line += word;
                            }
                            std::fprintf(stderr, "[Probe] draw #%d: vertex %zu:%s\n", n, v,
                                         line.c_str());
                        }
                        host->Unmap(copy, 0);
                    }
                    copy->Release();
                }
                device->Release();
            }
        }
        std::fflush(stderr);
        if (vs)
            vs->Release();
        if (ps)
            ps->Release();
        if (il)
            il->Release();
        if (vb)
            vb->Release();
    }
    if (rtv)
        rtv->Release();
    if (dsv)
        dsv->Release();
}

void probe(IDXGISwapChain *swap_chain) {
    if (!probing() || ++probe_frames != probe_target_frame())
        return;
    std::fprintf(stderr, "[Probe] frame %d total draws=%d\n", probe_target_frame(),
                 probe_draws_logged.load());
    ID3D11Texture2D *buffer = nullptr;
    if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) {
        average(buffer, "back buffer");
        buffer->Release();
        std::vector<ID3D11Texture2D *> rts;
        {
            const std::lock_guard lock(probe_rt_mutex);
            rts.swap(probe_rts);
        }
        for (std::size_t i = 0; i < rts.size(); ++i) {
            average(rts[i], ("render target " + std::to_string(i)).c_str());
            rts[i]->Release();
        }
        return;
    }
    // a Direct3D 12 swap chain: the buffer about to be presented, read back on the host
    IDXGISwapChain3 *third = nullptr;
    if (FAILED(swap_chain->QueryInterface(IID_PPV_ARGS(&third))))
        return;
    ID3D12Resource *resource = nullptr;
    if (SUCCEEDED(third->GetBuffer(third->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&resource)))) {
        std::vector<std::uint8_t> data;
        UINT pitch = 0, width = 0, height = 0;
        DXGI_FORMAT format{};
        if (d3d12x::read_back(resource, data, pitch, width, height, format))
            d3d12x::report_picture(
                data.data(), pitch, width, height, format,
                ("back buffer (" + std::to_string(d3d12x::draws_into_target(resource)) + " draws)")
                    .c_str());
        int index = 0;
        for (auto *const target : d3d12x::bound_render_targets())
            if (d3d12x::read_back(target, data, pitch, width, height, format,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET))
                d3d12x::report_picture(data.data(), pitch, width, height, format,
                                       ("render target " + std::to_string(index++) + " (" +
                                        std::to_string(d3d12x::draws_into_target(target)) +
                                        " draws)")
                                           .c_str());
        d3d12x::report_failure();
        resource->Release();
    }
    third->Release();
}
// What a console's Present never says: the desktop's statuses (occluded, mode changed,
// present required...) are plain success. A hidden window (covered, minimized, the display
// off) does not wait for the display either, so that wait is made here; titles that see
// DXGI_STATUS_OCCLUDED stop drawing.
HRESULT console_present_result(HRESULT result, UINT interval) {
    if (result == DXGI_STATUS_OCCLUDED)
        Sleep(16 * std::max(interval, 1u));
    if (FAILED(result)) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr, "[Runtime] Present failed on the host: 0x%08lx\n",
                         static_cast<unsigned long>(result));
            d3d12x::report_failure();
        }
        return result;
    }
    return S_OK;
}
template <class PresentFn>
HRESULT present_preserving_targets(IDXGISwapChain *host, PresentFn &&do_present) {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView *dsv = nullptr;
    bool saved = false;
    if (SUCCEEDED(host->GetDevice(IID_PPV_ARGS(&device))) && device) {
        device->GetImmediateContext(&context);
        if (context) {
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
            for (auto *rtv : rtvs)
                if (rtv)
                    saved = true;
            if (dsv)
                saved = true;
        }
        device->Release();
    }
    const auto result = do_present();
    if (context) {
        if (saved) {
            ID3D11RenderTargetView *after_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            ID3D11DepthStencilView *after_dsv = nullptr;
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, after_rtvs,
                                        &after_dsv);
            bool any_after = after_dsv != nullptr;
            for (auto *rtv : after_rtvs) {
                if (rtv) {
                    any_after = true;
                    rtv->Release();
                }
            }
            if (after_dsv)
                after_dsv->Release();
            if (!any_after)
                context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        }
        for (auto *rtv : rtvs)
            if (rtv)
                rtv->Release();
        if (dsv)
            dsv->Release();
        context->Release();
    }
    return result;
}

HRESULT STDMETHODCALLTYPE present(void *self, UINT interval, UINT flags) {
    auto *const host = static_cast<IDXGISwapChain *>(unwrap(self));
    probe(host);
    modules::d3d12x::swap_chain_presented(host);
    graphics::d3d11::frame_presented(host);
    const auto result =
        present_preserving_targets(host, [&] { return host->Present(interval, flags); });
    presented();
    return console_present_result(result, interval);
}
// Present1: the console takes no parameters to mean the whole frame, the host crashes
HRESULT STDMETHODCALLTYPE present1(void *self, UINT interval, UINT flags,
                                   const DXGI_PRESENT_PARAMETERS *parameters) {
    auto *const host = static_cast<IDXGISwapChain1 *>(unwrap(self));
    probe(host);
    modules::d3d12x::swap_chain_presented(host);
    graphics::d3d11::frame_presented(host);
    const DXGI_PRESENT_PARAMETERS whole{};
    const auto result = present_preserving_targets(
        host, [&] { return host->Present1(interval, flags, parameters ? parameters : &whole); });
    presented();
    return console_present_result(result, interval);
}

} // namespace

long present_swap_chain(void *swap_chain, unsigned interval) {
    return present(swap_chain, interval, 0);
}

namespace {
// GetBuffer: the console hands out every back buffer by index; a Direct3D 11 flip swap chain
// of the host only buffer 0, which is always the one being drawn. Direct3D 12's has one
// resource per index, as the console's.
HRESULT STDMETHODCALLTYPE get_buffer(void *self, UINT index, REFIID iid, void **surface) {
    const bool d3d12 = iid == __uuidof(ID3D12Resource);
    const auto result =
        static_cast<IDXGISwapChain *>(unwrap(self))->GetBuffer(d3d12 ? index : 0, iid, surface);
    if (SUCCEEDED(result) && surface && d3d12)
        d3d12x::console_d3d12_resource(*surface);
    if (SUCCEEDED(result) && surface &&
        (iid == __uuidof(ID3D11Texture2D) || iid == __uuidof(ID3D11Resource)))
        *surface = wrap(*surface, Kind::texture2d);
    return result;
}

Layout swap_chain() {
    Layout result{"swap chain"};
    for (std::size_t slot = 3; slot <= 28; ++slot)
        result.vtable[slot] = forward(slot);
    result.vtable[7] = forward(7, {out_iid(2, 1)}); // GetDevice
    result.vtable[8] = custom(&present);
    result.vtable[22] = custom(&present1);
    result.vtable[9] = custom(&get_buffer);
    return result;
}

// Methods with a float argument or result, which the generic path does not carry
void STDMETHODCALLTYPE clear_depth_stencil(void *self, void *view, UINT flags, FLOAT depth,
                                           UINT8 stencil) {
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->ClearDepthStencilView(static_cast<ID3D11DepthStencilView *>(unwrap(view)), flags, depth,
                                stencil);
}
void STDMETHODCALLTYPE set_min_lod(void *self, void *resource, FLOAT lod) {
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->SetResourceMinLOD(static_cast<ID3D11Resource *>(unwrap(resource)), lod);
}
FLOAT STDMETHODCALLTYPE get_min_lod(void *self, void *resource) {
    return static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->GetResourceMinLOD(static_cast<ID3D11Resource *>(unwrap(resource)));
}

// XXSetShaderResources through the in-object table: one view per call, passed as
// (address of the view pointer, slot, a hardware packet header that means nothing here).
// A pixel shader resource stays bound on the console when its resource becomes a render
// target; the host unbinds it. What the title bound is kept, and put back before each draw
// where the host dropped it.
constexpr UINT kept_views = 16;
struct KeptViews {
    std::array<ID3D11ShaderResourceView *, kept_views> views{};
};
std::mutex kept_mutex;
std::map<void *, KeptViews> kept;
void keep_pixel_view(void *self, UINT slot, ID3D11ShaderResourceView *view) {
    if (slot >= kept_views)
        return;
    const std::lock_guard lock(kept_mutex);
    auto &held = kept[self].views[slot];
    if (view)
        view->AddRef();
    if (held)
        held->Release();
    held = view;
}
void restore_pixel_views(void *self) {
    std::array<ID3D11ShaderResourceView *, kept_views> wanted;
    {
        const std::lock_guard lock(kept_mutex);
        const auto found = kept.find(self);
        if (found == kept.end())
            return;
        wanted = found->second.views;
    }
    auto *const host = static_cast<ID3D11DeviceContext *>(unwrap(self));
    std::array<ID3D11ShaderResourceView *, kept_views> bound{};
    host->PSGetShaderResources(0, kept_views, bound.data());
    for (UINT slot = 0; slot < kept_views; ++slot) {
        if (wanted[slot] && !bound[slot])
            host->PSSetShaderResources(slot, 1, &wanted[slot]);
        if (bound[slot])
            bound[slot]->Release();
    }
}
template <void (STDMETHODCALLTYPE ID3D11DeviceContext::*Set)(UINT, UINT,
                                                             ID3D11ShaderResourceView *const *)>
void STDMETHODCALLTYPE set_shader_resource(void *self, void **views, UINT slot, UINT header) {
    if (slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
        return;
    const UINT max_count = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - slot;
    const UINT count = std::clamp(((header >> 16) + 1u) / 8u, 1u, max_count);
    std::array<ID3D11ShaderResourceView *, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> hosts{};
    for (UINT i = 0; i < count; ++i) {
        hosts[i] = static_cast<ID3D11ShaderResourceView *>(views ? unwrap(views[i]) : nullptr);
        if constexpr (Set == &ID3D11DeviceContext::PSSetShaderResources)
            keep_pixel_view(self, slot + i, hosts[i]);
    }
    (static_cast<ID3D11DeviceContext *>(unwrap(self))->*Set)(slot, count, hosts.data());
}

// IASetIndexBuffer through the in-object table takes the index size first, as the
// hardware names it: 0 for 16-bit indices, 1 for 32-bit ones.
std::mutex ib_slice_mutex;
std::map<ID3D11DeviceContext *, std::pair<ID3D11Buffer *, UINT>> slice_ibs;

void STDMETHODCALLTYPE set_index_buffer(void *self, UINT hardware_format, void *buffer,
                                        UINT offset) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *host = static_cast<ID3D11Buffer *>(unwrap(buffer));
    modules::placement_host_use(host);
    const auto fmt = hardware_format ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    if (host) {
        D3D11_BUFFER_DESC bd{};
        host->GetDesc(&bd);
        if (!(bd.BindFlags & D3D11_BIND_INDEX_BUFFER) && offset < bd.ByteWidth) {
            const UINT copy_len = std::min(bd.ByteWidth - offset, 131072u);
            const UINT cap = std::max(copy_len, 4096u);
            ID3D11Buffer *slice = nullptr;
            {
                const std::lock_guard lock(ib_slice_mutex);
                auto &entry = slice_ibs[ctx];
                if (!entry.first || entry.second < cap) {
                    if (entry.first)
                        entry.first->Release();
                    entry = {nullptr, 0};
                    ID3D11Device *dev = nullptr;
                    ctx->GetDevice(&dev);
                    const D3D11_BUFFER_DESC sbd{
                        cap, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
                    if (SUCCEEDED(dev->CreateBuffer(&sbd, nullptr, &entry.first)))
                        entry.second = cap;
                    dev->Release();
                }
                slice = entry.first;
            }
            if (slice) {
                const D3D11_BOX box{offset, 0, 0, offset + copy_len, 1, 1};
                ctx->CopySubresourceRegion(slice, 0, 0, 0, 0, host, 0, &box);
                ctx->IASetIndexBuffer(slice, fmt, 0);
                return;
            }
        }
    }
    ctx->IASetIndexBuffer(host, fmt, offset);
}

// State a title sets without calling anything: the console headers write the input layout,
// the vertex and pixel shaders and the primitive topology into the context object and mark
// them dirty; the console applies them at the next draw. So do we.
namespace state {
constexpr std::size_t dirty = 0x168, topology = 0x170, input_layout = 0x178, vertex_shader = 0x180,
                      pixel_shader = 0x188;
// What the headers store for each D3D11_PRIMITIVE_TOPOLOGY, indexed by it: a hardware
// register value. Entries equal to the first one are topologies that do not exist.
constexpr std::uint64_t topologies[] = {
    0x1ffc0009e00,  0x3ffc0009e00,  0x5ffc0009e00,  0x7ffc0009e00, 0x9ffc0009e00,
    0xdffc0009e00,  0xbffc0009e00,  0x1ffc0009e00,  0x1ffc0009e00, 0x1ffc0009e00,
    0x157fc0009e00, 0x177fc0009e00, 0x197fc0009e00, 0x1b7fc0009e00};
template <class T> T read(void *object, std::size_t offset) {
    T value;
    std::memcpy(&value, static_cast<char *>(object) + offset, sizeof value);
    return value;
}
} // namespace state
constexpr std::size_t command_write = 0x50 / 8, command_end = 0x58 / 8, scratch_bytes = 1 << 20;
std::mutex scratch_mutex;
std::map<void *, std::unique_ptr<std::byte[]>> scratch;
void inherit_immediate_targets(ID3D11DeviceContext *host) {
    if (!host || host->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED)
        return;
    ID3D11RenderTargetView *rtvs[8]{};
    ID3D11DepthStencilView *dsv = nullptr;
    host->OMGetRenderTargets(8, rtvs, &dsv);
    bool any = dsv != nullptr;
    for (auto *r : rtvs)
        if (r)
            any = true;
    if (!any) {
        ID3D11Device *dev = nullptr;
        ID3D11DeviceContext *imm = nullptr;
        host->GetDevice(&dev);
        dev->GetImmediateContext(&imm);
        imm->OMGetRenderTargets(8, rtvs, &dsv);
        host->OMSetRenderTargets(8, rtvs, dsv);
        UINT nvp = 0;
        host->RSGetViewports(&nvp, nullptr);
        if (nvp == 0) {
            D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT ic = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            imm->RSGetViewports(&ic, vps);
            if (ic)
                host->RSSetViewports(ic, vps);
        }
        imm->Release();
        dev->Release();
    }
    for (auto *r : rtvs)
        if (r)
            r->Release();
    if (dsv)
        dsv->Release();
}

std::mutex inherit_rt_mutex;
std::map<void *, bool> inherit_rt_contexts;

void STDMETHODCALLTYPE remap_rt_inheritance(void *self) {
    const std::lock_guard lock(inherit_rt_mutex);
    inherit_rt_contexts[self] = true;
}

void apply_context_state(void *self) {
    auto *const ctx_host = static_cast<ID3D11DeviceContext *>(unwrap(self));
    upload_placements(ctx_host);
    inherit_immediate_targets(ctx_host);
    const std::byte *stream = nullptr;
    {
        const std::lock_guard lock(scratch_mutex);
        if (const auto found = scratch.find(self); found != scratch.end())
            stream = found->second.get();
    }
    if (stream)
        apply_descriptors(static_cast<ID3D11DeviceContext *>(unwrap(self)), stream,
                          static_cast<std::byte **>(self)[command_write]);
    restore_pixel_views(self);
    const auto dirty = state::read<std::uint32_t>(self, state::dirty);
    if (!dirty) {
        probe_draw(static_cast<ID3D11DeviceContext *>(unwrap(self)));
        return;
    }
    const std::uint32_t clean = 0;
    std::memcpy(static_cast<char *>(self) + state::dirty, &clean, sizeof clean);
    auto *const host = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *vs =
        static_cast<ID3D11VertexShader *>(unwrap(state::read<void *>(self, state::vertex_shader)));
    if (dirty & 0x08u)
        host->IASetInputLayout(static_cast<ID3D11InputLayout *>(
            unwrap(state::read<void *>(self, state::input_layout))));
    if (dirty & 0x10u)
        host->VSSetShader(vs, nullptr, 0);
    if (dirty & 0x120u)
        host->PSSetShader(static_cast<ID3D11PixelShader *>(
                              unwrap(state::read<void *>(self, state::pixel_shader))),
                          nullptr, 0);
    const auto value = state::read<std::uint64_t>(self, state::topology);
    if ((value & 0xffffffffull) != 0xc0009e00ull && !(dirty & (0x04u | 0x10u))) {
        probe_draw(host);
        return;
    }
    const auto prim = (value & 0xffffffffull) == 0xc0009e00ull ? ((value >> 37) & 0x3full) : 0ull;
    if (prim == 0x11ull || prim == 0x13ull) {
        const bool quad = prim == 0x13ull;
        host->IASetPrimitiveTopology(quad ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ
                                          : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11VertexShader *queried_vs = nullptr;
        if (!vs) {
            host->VSGetShader(&queried_vs, nullptr, nullptr);
            vs = queried_vs;
        }
        ID3D11GeometryShader *gs = nullptr;
        if (vs) {
            const std::lock_guard lock(rect_gs_mutex);
            auto &cache = quad ? quad_geometry_shaders : rect_geometry_shaders;
            const auto existing = cache.find(vs);
            if (existing != cache.end()) {
                gs = existing->second;
            } else if (const auto code = vs_bytecodes.find(vs); code != vs_bytecodes.end()) {
                const auto made = quad ? modules::quad_shader(code->second, true)
                                       : modules::rectangle_shader(code->second, true);
                if (!made.empty()) {
                    ID3D11Device *dev = nullptr;
                    host->GetDevice(&dev);
                    dev->CreateGeometryShader(made.data(), made.size(), nullptr, &gs);
                    dev->Release();
                }
                cache[vs] = gs;
            }
            rect_gs_bound[self] = true;
        }
        if (queried_vs)
            queried_vs->Release();
        host->GSSetShader(gs, nullptr, 0);
        probe_draw(host);
        return;
    }
    {
        const std::lock_guard lock(rect_gs_mutex);
        if (auto it = rect_gs_bound.find(self); it != rect_gs_bound.end() && it->second) {
            it->second = false;
            host->GSSetShader(nullptr, nullptr, 0);
        }
    }
    bool matched = false;
    for (std::size_t topology = 1; topology < std::size(state::topologies); ++topology)
        if (state::topologies[topology] == value && value != state::topologies[0]) {
            host->IASetPrimitiveTopology(static_cast<D3D11_PRIMITIVE_TOPOLOGY>(topology));
            matched = true;
            break;
        }
    if (!matched && value && value != state::topologies[0]) {
        if (static std::atomic<int> shown{0}; shown++ < 4)
            std::fprintf(stderr, "[Runtime] unknown console topology word 0x%llx\n",
                         static_cast<unsigned long long>(value));
    }
    probe_draw(host);
}
// DrawIndexed through the in-object table: (index count << 32 | first index, base vertex)
void STDMETHODCALLTYPE draw_indexed(void *self, UINT64 count_and_start, INT base_vertex) {
    apply_context_state(self);
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->DrawIndexed(static_cast<UINT>(count_and_start >> 32), static_cast<UINT>(count_and_start),
                      base_vertex);
}
void STDMETHODCALLTYPE draw_indexed_instanced(void *self, UINT64 count_and_start, INT base_vertex,
                                              UINT instance_count) {
    apply_context_state(self);
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->DrawIndexedInstanced(static_cast<UINT>(count_and_start >> 32), instance_count,
                               static_cast<UINT>(count_and_start), base_vertex, 0);
}
void STDMETHODCALLTYPE draw_instanced(void *self, UINT vertex_count, UINT start_vertex,
                                      UINT instance_count) {
    apply_context_state(self);
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->DrawInstanced(vertex_count, instance_count, start_vertex, 0);
}
void STDMETHODCALLTYPE execute_command_list(void *self, void *list, BOOL) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    upload_placements(ctx);
    auto *const host_list = static_cast<ID3D11CommandList *>(unwrap(list));
    if (host_list)
        ctx->ExecuteCommandList(host_list, TRUE);
}
HRESULT STDMETHODCALLTYPE finish_command_list(void *self, BOOL restore, void **list) {
    {
        const std::lock_guard lock(inherit_rt_mutex);
        inherit_rt_contexts[self] = false;
    }
    auto *const host = static_cast<ID3D11DeviceContext *>(unwrap(self));
    ID3D11CommandList *created = nullptr;
    const auto result = host->FinishCommandList(restore, list ? &created : nullptr);
    auto *const words = static_cast<std::byte **>(self);
    words[command_write] = nullptr;
    words[command_end] = nullptr;
    if (SUCCEEDED(result) && list)
        *list = wrap(created, Kind::state);
    return result;
}

// The fast and placement setters bind one thing at one slot; a placement address inside
// the resource is not something the host can take, so the resource is bound whole
template <class T, void (STDMETHODCALLTYPE ID3D11DeviceContext::*Set)(UINT, UINT, T *const *)>
void STDMETHODCALLTYPE set_one(void *self, UINT slot, void *object) {
    auto *const host = static_cast<T *>(unwrap(object));
    if constexpr (std::is_same_v<T, ID3D11Buffer>)
        modules::placement_host_use(host);
    if constexpr (std::is_same_v<T, ID3D11ShaderResourceView>)
        if constexpr (Set == &ID3D11DeviceContext::PSSetShaderResources)
            keep_pixel_view(self, slot, host);
    (static_cast<ID3D11DeviceContext *>(unwrap(self))->*Set)(slot, 1, &host);
}
template <class T, void (STDMETHODCALLTYPE ID3D11DeviceContext::*Set)(UINT, UINT, T *const *)>
void STDMETHODCALLTYPE set_placed(void *self, UINT slot, void *object, void *) {
    set_one<T, Set>(self, slot, object);
}
void STDMETHODCALLTYPE set_fast_vertex_buffer(void *self, UINT slot, void *buffer, UINT stride) {
    auto *const host = static_cast<ID3D11Buffer *>(unwrap(buffer));
    modules::placement_host_use(host);
    const UINT offset = 0;
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->IASetVertexBuffers(slot, 1, &host, &stride, &offset);
}
std::mutex up_ib_mutex;
std::map<ID3D11DeviceContext *, std::pair<ID3D11Buffer *, UINT>> up_ibs;

void resolve_placed_buffer(ID3D11DeviceContext *ctx, void *object, ID3D11Buffer *host,
                           std::uintptr_t addr, UINT &offset) {
    offset = 0;
    modules::placement_host_use(host);
    if (!host || !addr)
        return;
    if (buffer_offset(host, addr, offset))
        return;
    D3D11_BUFFER_DESC desc{};
    host->GetDesc(&desc);
    if (!readable_memory(addr, 4)) {
        if (addr < desc.ByteWidth)
            offset = static_cast<UINT>(addr);
        return;
    }
    if (readable_memory(addr, desc.ByteWidth)) {
        if (desc.Usage == D3D11_USAGE_DYNAMIC) {
            D3D11_MAPPED_SUBRESOURCE mp{};
            if (SUCCEEDED(ctx->Map(host, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                std::memcpy(mp.pData, reinterpret_cast<const void *>(addr), desc.ByteWidth);
                ctx->Unmap(host, 0);
            }
        } else if (desc.Usage == D3D11_USAGE_DEFAULT) {
            ctx->UpdateSubresource(host, 0, nullptr, reinterpret_cast<const void *>(addr), 0, 0);
        }
        rebind_buffer(object, host, reinterpret_cast<void *>(addr));
        track_placement(host, reinterpret_cast<const void *>(addr));
        return;
    }
    UINT avail = desc.ByteWidth;
    while (avail > 16 && !readable_memory(addr, avail))
        avail /= 2;
    if (!readable_memory(addr, avail))
        return;
    if (desc.Usage == D3D11_USAGE_DYNAMIC) {
        D3D11_MAPPED_SUBRESOURCE mp{};
        if (SUCCEEDED(ctx->Map(host, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            std::memcpy(mp.pData, reinterpret_cast<const void *>(addr), avail);
            ctx->Unmap(host, 0);
        }
    } else if (desc.Usage == D3D11_USAGE_DEFAULT &&
               !(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        const D3D11_BOX box{0, 0, 0, avail, 1, 1};
        ctx->UpdateSubresource(host, 0, &box, reinterpret_cast<const void *>(addr), 0, 0);
    }
}

void STDMETHODCALLTYPE set_placed_vertex_buffer(void *self, UINT slot, void *buffer, void *address,
                                                UINT stride) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *const host = static_cast<ID3D11Buffer *>(unwrap(buffer));
    modules::placement_host_use(host);
    UINT offset = 0;
    resolve_placed_buffer(ctx, buffer, host, reinterpret_cast<std::uintptr_t>(address), offset);
    ctx->IASetVertexBuffers(slot, 1, &host, &stride, &offset);
}
void STDMETHODCALLTYPE set_fast_index_buffer(void *self, UINT hardware_format, void *buffer) {
    set_index_buffer(self, hardware_format, buffer, 0);
}
void STDMETHODCALLTYPE set_placed_index_buffer(void *self, UINT hardware_format, void *buffer,
                                               void *address) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *const host = static_cast<ID3D11Buffer *>(unwrap(buffer));
    modules::placement_host_use(host);
    const auto addr = reinterpret_cast<std::uintptr_t>(address);
    UINT offset = 0;
    if (host && addr && !buffer_offset(host, addr, offset) && readable_memory(addr, 4)) {
        D3D11_BUFFER_DESC desc{};
        host->GetDesc(&desc);
        if (desc.ByteWidth <= 8u) {
            UINT copy_len = 65536u;
            while (copy_len > 4 && !readable_memory(addr, copy_len))
                copy_len /= 2;
            ID3D11Buffer *slice = nullptr;
            {
                const std::lock_guard lock(up_ib_mutex);
                auto &entry = up_ibs[ctx];
                if (!entry.first || entry.second < 65536u) {
                    if (entry.first)
                        entry.first->Release();
                    entry = {nullptr, 0};
                    ID3D11Device *dev = nullptr;
                    ctx->GetDevice(&dev);
                    const D3D11_BUFFER_DESC bd{65536u,
                                               D3D11_USAGE_DYNAMIC,
                                               D3D11_BIND_INDEX_BUFFER,
                                               D3D11_CPU_ACCESS_WRITE,
                                               0,
                                               0};
                    if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                        entry.second = 65536u;
                    dev->Release();
                }
                slice = entry.first;
            }
            if (slice && readable_memory(addr, copy_len)) {
                D3D11_MAPPED_SUBRESOURCE mp{};
                if (SUCCEEDED(ctx->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                    std::memcpy(mp.pData, address, copy_len);
                    ctx->Unmap(slice, 0);
                }
                ctx->IASetIndexBuffer(
                    slice, hardware_format ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
                return;
            }
        }
    }
    resolve_placed_buffer(ctx, buffer, host, addr, offset);
    set_index_buffer(self, hardware_format, buffer, offset);
}

// SetFastResources_Debug(table, end): what titles call instead of writing descriptor packets
// once the context's out-of-line flag (0x390) is set. Each header: entry count in its low
// byte, first slot in the next, stage in bits 16-19 (VS, HS, DS, GS, PS, CS, then 6 for
// vertex streams), resource kind in bits 28-30 (0 views, 1 buffers, else samplers); each
// entry is 4 dwords: our object, then the stride (bits 48-63) and placement address.
constexpr std::size_t out_of_line_flags = 0x390;
// Constants out of a placement's memory, which is not asked about first (see below): one the
// title has let go of leaves the zeroes the slice was filled with. SEH only, no objects here.
void copy_title_memory(void *to, std::uint64_t from, std::size_t bytes) {
    XV_TRY { std::memcpy(to, reinterpret_cast<const void *>(from), bytes); }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) {}
}
template <UINT Stage>
void STDMETHODCALLTYPE context_set_cb1(void *self, UINT start_slot, UINT num_buffers,
                                       void *const *buffers, const UINT *first_constant,
                                       const UINT *num_constants);
void STDMETHODCALLTYPE set_fast_resources(void *self, const UINT *table, const UINT *end) {
    auto *const context = static_cast<ID3D11DeviceContext *>(unwrap(self));
    using View = ID3D11ShaderResourceView;
    using Buffer = ID3D11Buffer;
    using Sampler = ID3D11SamplerState;
    using Context = ID3D11DeviceContext;
    using SetViews = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, View *const *);
    using SetBuffers = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, Buffer *const *);
    using SetSamplers = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, Sampler *const *);
    constexpr SetViews views[] = {&Context::VSSetShaderResources, &Context::HSSetShaderResources,
                                  &Context::DSSetShaderResources, &Context::GSSetShaderResources,
                                  &Context::PSSetShaderResources, &Context::CSSetShaderResources};
    constexpr SetBuffers constants[] = {
        &Context::VSSetConstantBuffers, &Context::HSSetConstantBuffers,
        &Context::DSSetConstantBuffers, &Context::GSSetConstantBuffers,
        &Context::PSSetConstantBuffers, &Context::CSSetConstantBuffers};
    constexpr SetSamplers samplers[] = {&Context::VSSetSamplers, &Context::HSSetSamplers,
                                        &Context::DSSetSamplers, &Context::GSSetSamplers,
                                        &Context::PSSetSamplers, &Context::CSSetSamplers};
    while (table && table < end) {
        const UINT header = *table++;
        const UINT count = header & 0xff, slot = (header >> 8) & 0xff, stage = (header >> 16) & 0xf,
                   kind = (header >> 28) & 7;
        for (UINT i = 0; i < count && table + 4 <= end; ++i, table += 4) {
            void *object;
            std::uint64_t extra;
            std::memcpy(&object, table, 8);
            std::memcpy(&extra, table + 2, 8);
            auto *const host = unwrap(object);
            // XV_D3D_SEQ=<frame>: these binds too, which are not forwarded calls
            if (static const char *const at = std::getenv("XV_D3D_SEQ");
                at && graphics::frames_presented() == static_cast<std::uint64_t>(std::atoi(at))) {
                std::fprintf(stderr,
                             "[Seq] fast bind: stage %u kind %u slot %u: %p (host %p) %llx\n",
                             stage, kind, slot + i, object, static_cast<void *>(host),
                             static_cast<unsigned long long>(extra));
                std::fflush(stderr);
            }
            if (kind == 0 && stage < 6) {
                auto *view = static_cast<View *>(host);
                if (stage == 4)
                    keep_pixel_view(self, slot + i, view);
                (context->*views[stage])(slot + i, 1, &view);
            } else if (kind == 1 && stage == 6) {
                auto *buffer = static_cast<Buffer *>(host);
                const UINT stride = static_cast<UINT>(extra >> 48);
                const auto low = extra & 0xffffffffffffull;
                UINT offset = 0;
                resolve_placed_buffer(context, object, buffer, low, offset);
                context->IASetVertexBuffers(slot + i, 1, &buffer, &stride, &offset);
            } else if (kind == 1 && stage < 6) {
                auto *buffer = static_cast<Buffer *>(host);
                UINT offset = 0;
                ID3D11DeviceContext1 *latest = nullptr;
                auto address = extra & 0xffffffffffffull;
                bool inside = buffer && address && buffer_offset(buffer, address, offset);
                bool raw_offset = false, from_placement = false;
                // A placement buffer is bound by an offset into it (Burnout Paradise's 100 MB
                // constant ring is: offsets 0x40 apart). Such an offset is often an address of
                // the title's own memory too, a readable one, so only a buffer that has no
                // placement leaves that to readability.
                // (An offset of 0 is one too, where the ring starts over.)
                const auto placed = buffer ? modules::placement_address_of(buffer) : 0;
                if (buffer && !inside && (placed || (address && !readable_memory(address, 16)))) {
                    D3D11_BUFFER_DESC desc{};
                    buffer->GetDesc(&desc);
                    if (address < desc.ByteWidth) {
                        offset = static_cast<UINT>(address);
                        inside = true;
                        raw_offset = true;
                        // Its constants are the title's memory at that offset, and are bound
                        // from there below whatever the offset's alignment: the range bind
                        // copies an unaligned range out of a shadow, which a placement buffer
                        // has none of (every constant read as zero, and nothing was drawn).
                        if (placed) {
                            address = placed + offset;
                            raw_offset = false;
                            from_placement = true;
                            // and its memory is not watched for the host's buffer, which
                            // nothing reads
                            modules::placement_read_directly(buffer);
                        }
                    }
                }
                if (raw_offset && offset % 256 != 0) {
                    const UINT fc = offset / 16, nc = 256;
                    void *wrapped_buf = object;
                    switch (stage) {
                    case 0:
                        context_set_cb1<0>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    case 1:
                        context_set_cb1<1>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    case 2:
                        context_set_cb1<2>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    case 3:
                        context_set_cb1<3>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    case 4:
                        context_set_cb1<4>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    case 5:
                        context_set_cb1<5>(self, slot + i, 1, &wrapped_buf, &fc, &nc);
                        break;
                    }
                    continue;
                }
                // A placement's memory is the buffer's own, there for as long as the buffer
                // is: not asked about. Asking is a system call or two, and Burnout Paradise
                // binds thousands of these a frame in its city (5 FPS with them asked).
                if (address && (!inside || offset % 256 != 0 || from_placement) &&
                    (from_placement || readable_memory(address, 16))) {
                    UINT copy_len = 4096u;
                    if (buffer) {
                        D3D11_BUFFER_DESC desc;
                        buffer->GetDesc(&desc);
                        const UINT avail = inside && desc.ByteWidth > offset
                                               ? desc.ByteWidth - offset
                                               : desc.ByteWidth;
                        copy_len = std::min(avail ? avail : 4096u, 4096u);
                    }
                    while (!from_placement && copy_len > 16 && !readable_memory(address, copy_len))
                        copy_len /= 2;
                    const UINT aligned = (std::max(copy_len, 256u) + 255u) & ~255u;
                    ID3D11Buffer *slice = nullptr;
                    {
                        const std::lock_guard lock(cb_mutex);
                        auto &entry = slice_cbs[{context, stage, slot + i}];
                        if (!entry.first || entry.second < aligned) {
                            if (entry.first)
                                entry.first->Release();
                            entry = {nullptr, 0};
                            ID3D11Device *dev = nullptr;
                            context->GetDevice(&dev);
                            const D3D11_BUFFER_DESC bd{aligned,
                                                       D3D11_USAGE_DYNAMIC,
                                                       D3D11_BIND_CONSTANT_BUFFER,
                                                       D3D11_CPU_ACCESS_WRITE,
                                                       0,
                                                       0};
                            if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                                entry.second = aligned;
                            dev->Release();
                        }
                        slice = entry.first;
                    }
                    if (slice) {
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(
                                context->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                            std::memset(mapped.pData, 0, aligned);
                            copy_title_memory(mapped.pData, address, copy_len);
                            context->Unmap(slice, 0);
                        }
                        (context->*constants[stage])(slot + i, 1, &slice);
                        continue;
                    }
                }
                modules::placement_host_use(buffer);
                if (inside && offset && SUCCEEDED(context->QueryInterface(&latest))) {
                    D3D11_BUFFER_DESC desc;
                    buffer->GetDesc(&desc);
                    const UINT first = offset / 16,
                               count =
                                   std::min(4096u, (desc.ByteWidth / 16 - first + 15) / 16 * 16);
                    using Set1 = void (STDMETHODCALLTYPE ID3D11DeviceContext1::*)(
                        UINT, UINT, Buffer *const *, const UINT *, const UINT *);
                    constexpr Set1 constants1[] = {&ID3D11DeviceContext1::VSSetConstantBuffers1,
                                                   &ID3D11DeviceContext1::HSSetConstantBuffers1,
                                                   &ID3D11DeviceContext1::DSSetConstantBuffers1,
                                                   &ID3D11DeviceContext1::GSSetConstantBuffers1,
                                                   &ID3D11DeviceContext1::PSSetConstantBuffers1,
                                                   &ID3D11DeviceContext1::CSSetConstantBuffers1};
                    (latest->*constants1[stage])(slot + i, 1, &buffer, &first, &count);
                    latest->Release();
                } else {
                    (context->*constants[stage])(slot + i, 1, &buffer);
                }
            } else if (stage < 6) {
                auto *sampler = static_cast<Sampler *>(host);
                (context->*samplers[stage])(slot + i, 1, &sampler);
            }
        }
    }
}
// The same of the first kit, whose headers say what is bound another way: a number in bits
// 16-23 (0-5 the views of a stage, 7-12 its constant buffers, 13 the vertex streams) and 2
// in bits 24-27 for samplers. The stages and the entries are the same.
void STDMETHODCALLTYPE set_fast_resources_earliest(void *self, const UINT *table, const UINT *end) {
    std::vector<UINT> later(table, table && end > table ? end : table);
    for (std::size_t at = 0; at < later.size(); at += 1 + (later[at] & 0xff) * 4) {
        const UINT header = later[at], number = (header >> 16) & 0xff;
        const bool sampler = ((header >> 24) & 0xf) == 2;
        UINT stage = 15, kind = 0; // nothing known: skipped
        if (sampler || number < 6)
            stage = number, kind = sampler ? 2 : 0;
        else if (number >= 7 && number <= 13)
            stage = number - 7, kind = 1;
        later[at] = (header & 0xffff) | stage << 16 | kind << 28;
    }
    set_fast_resources(self, later.data(), later.data() + later.size());
}
// SetFastResourcesFromBatch_Debug (213): resources as the packets the title would have put
// in the console's ring itself. Each is a word that says how many words follow and where in
// the GPU's table of bindings they go, then the descriptors of the objects, which here name
// our objects (descriptors.cpp). The table has a part per stage: 20 constant buffers of 16
// bytes, 128 views of 32 and 16 samplers of 16; the vertex buffers come after the stages.
void STDMETHODCALLTYPE set_fast_resources_from_batch(void *self, const UINT *batch, UINT bytes) {
    auto *const context = static_cast<ID3D11DeviceContext *>(unwrap(self));
    using View = ID3D11ShaderResourceView;
    using Buffer = ID3D11Buffer;
    using Sampler = ID3D11SamplerState;
    using Context = ID3D11DeviceContext;
    using Latest = ID3D11DeviceContext1;
    using SetViews = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, View *const *);
    using SetBuffers = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, Buffer *const *);
    using SetBuffers1 =
        void (STDMETHODCALLTYPE Latest::*)(UINT, UINT, Buffer *const *, const UINT *, const UINT *);
    using SetSamplers = void (STDMETHODCALLTYPE Context::*)(UINT, UINT, Sampler *const *);
    struct Stage {
        UINT base;
        SetViews views;
        SetBuffers constants;
        SetBuffers1 constants1;
        SetSamplers samplers;
        bool pixel;
    };
    // by where their part of the table starts
    static const Stage stages[] = {
        {0x0, &Context::CSSetShaderResources, &Context::CSSetConstantBuffers,
         &Latest::CSSetConstantBuffers1, &Context::CSSetSamplers, false},
        {0x1c40, &Context::VSSetShaderResources, &Context::VSSetConstantBuffers,
         &Latest::VSSetConstantBuffers1, &Context::VSSetSamplers, false},
        {0x2fb0, &Context::HSSetShaderResources, &Context::HSSetConstantBuffers,
         &Latest::HSSetConstantBuffers1, &Context::HSSetSamplers, false},
        {0x4320, &Context::DSSetShaderResources, &Context::DSSetConstantBuffers,
         &Latest::DSSetConstantBuffers1, &Context::DSSetSamplers, false},
        {0x5690, &Context::GSSetShaderResources, &Context::GSSetConstantBuffers,
         &Latest::GSSetConstantBuffers1, &Context::GSSetSamplers, false},
        {0x6a00, &Context::PSSetShaderResources, &Context::PSSetConstantBuffers,
         &Latest::PSSetConstantBuffers1, &Context::PSSetSamplers, true}};
    constexpr UINT vertex_buffers = 0x7d70, views_at = 0x140, samplers_at = 0x1140,
                   samplers_end = 0x1240;
    Latest *latest = nullptr;
    context->QueryInterface(&latest);
    const auto *at = batch;
    const auto *const end = batch + bytes / 4;
    while (at && at < end) {
        const UINT header = *at++, count = (header >> 16) + 1, place = header & 0xffff;
        if (count > static_cast<UINT>(end - at))
            break;
        const auto *const words = at;
        at += count;
        if (place >= vertex_buffers) {
            for (UINT i = 0; i + 4 <= count; i += 4) {
                const UINT slot = (place - vertex_buffers + i * 4) / 16;
                UINT offset = 0;
                auto *const buffer = described_buffer(words + i, offset);
                const UINT stride = (words[i + 1] >> 16) & 0x3fff;
                if (buffer) {
                    context->IASetVertexBuffers(slot, 1, &buffer, &stride, &offset);
                } else {
                    const auto address = (std::uintptr_t{words[i + 1] & 0xffff} << 32) | words[i];
                    UINT raw_bytes = words[i + 2];
                    if (raw_bytes == 0 || raw_bytes > 65536u)
                        raw_bytes = 65536u;
                    if (address && readable_memory(address, 4)) {
                        UINT copy_len = raw_bytes;
                        while (copy_len > 4 && !readable_memory(address, copy_len))
                            copy_len /= 2;
                        if (readable_memory(address, copy_len)) {
                            const UINT cap = std::max(copy_len, 4096u);
                            ID3D11Buffer *slice = nullptr;
                            {
                                const std::lock_guard lock(cb_mutex);
                                auto &entry = slice_cbs[{context, 7u, slot}];
                                if (!entry.first || entry.second < cap) {
                                    if (entry.first)
                                        entry.first->Release();
                                    entry = {nullptr, 0};
                                    ID3D11Device *dev = nullptr;
                                    context->GetDevice(&dev);
                                    const D3D11_BUFFER_DESC bd{cap,
                                                               D3D11_USAGE_DYNAMIC,
                                                               D3D11_BIND_VERTEX_BUFFER,
                                                               D3D11_CPU_ACCESS_WRITE,
                                                               0,
                                                               0};
                                    if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                                        entry.second = cap;
                                    dev->Release();
                                }
                                slice = entry.first;
                            }
                            if (slice) {
                                D3D11_MAPPED_SUBRESOURCE mp{};
                                if (SUCCEEDED(
                                        context->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                                    std::memcpy(mp.pData, reinterpret_cast<const void *>(address),
                                                copy_len);
                                    context->Unmap(slice, 0);
                                }
                                const UINT zero_off = 0;
                                context->IASetVertexBuffers(slot, 1, &slice, &stride, &zero_off);
                            }
                        }
                    }
                }
            }
            continue;
        }
        const Stage *stage = &stages[0];
        for (const auto &candidate : stages)
            if (place >= candidate.base)
                stage = &candidate;
        const UINT within = place - stage->base;
        if (within < views_at) {
            const UINT stage_idx = static_cast<UINT>(stage - &stages[0]);
            for (UINT i = 0; i + 4 <= count; i += 4) {
                const UINT slot = (within + i * 4) / 16;
                const auto address = (std::uintptr_t{words[i + 1] & 0xffff} << 32) | words[i];
                UINT offset = 0;
                auto *const buffer = described_buffer(words + i, offset);
                if ((!buffer || offset % 256 != 0) && address && readable_memory(address, 16)) {
                    UINT copy_len = words[i + 2] ? std::min(words[i + 2], 65536u) : 4096u;
                    while (copy_len > 16 && !readable_memory(address, copy_len))
                        copy_len /= 2;
                    const UINT aligned = (std::max(copy_len, 256u) + 255u) & ~255u;
                    ID3D11Buffer *slice = nullptr;
                    {
                        const std::lock_guard lock(cb_mutex);
                        auto &entry = slice_cbs[{context, stage_idx, slot}];
                        if (!entry.first || entry.second < aligned) {
                            if (entry.first)
                                entry.first->Release();
                            entry = {nullptr, 0};
                            ID3D11Device *dev = nullptr;
                            context->GetDevice(&dev);
                            const D3D11_BUFFER_DESC bd{aligned,
                                                       D3D11_USAGE_DYNAMIC,
                                                       D3D11_BIND_CONSTANT_BUFFER,
                                                       D3D11_CPU_ACCESS_WRITE,
                                                       0,
                                                       0};
                            if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                                entry.second = aligned;
                            dev->Release();
                        }
                        slice = entry.first;
                    }
                    if (slice) {
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(
                                context->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                            std::memset(mapped.pData, 0, aligned);
                            std::memcpy(mapped.pData, reinterpret_cast<const void *>(address),
                                        copy_len);
                            context->Unmap(slice, 0);
                        }
                        (context->*stage->constants)(slot, 1, &slice);
                        continue;
                    }
                }
                if (!buffer)
                    continue;
                if (offset && latest) {
                    D3D11_BUFFER_DESC desc;
                    buffer->GetDesc(&desc);
                    const UINT first = offset / 16,
                               constants =
                                   std::min(4096u, (desc.ByteWidth / 16 - first + 15) / 16 * 16);
                    (latest->*stage->constants1)(slot, 1, &buffer, &first, &constants);
                } else {
                    (context->*stage->constants)(slot, 1, &buffer);
                }
            }
        } else if (within < samplers_at) {
            for (UINT i = 0; i + 8 <= count; i += 8) {
                const UINT slot = (within - views_at + i * 4) / 32;
                auto *view = described_view(words + i);
                if (!view)
                    continue;
                if (stage->pixel)
                    keep_pixel_view(self, slot, view);
                (context->*stage->views)(slot, 1, &view);
            }
        } else if (within < samplers_end) {
            for (UINT i = 0; i + 4 <= count; i += 4) {
                auto *sampler = described_sampler(words + i);
                if (sampler)
                    (context->*stage->samplers)((within - samplers_at + i * 4) / 16, 1, &sampler);
            }
        }
    }
    if (latest)
        latest->Release();
}

// The context's command buffer, which titles write GPU packets into themselves: the write
// pointer at 0x50 and its end at 0x58. There is no GPU to read them here, so they go to a
// scratch buffer of the context's that MakeCeSpace hands out again whenever it is full.
void *STDMETHODCALLTYPE make_ce_space(void *self) {
    std::byte *buffer;
    {
        const std::lock_guard lock(scratch_mutex);
        auto &owned = scratch[self];
        if (!owned)
            owned = std::make_unique<std::byte[]>(scratch_bytes);
        buffer = owned.get();
    }
    auto *const words = static_cast<std::byte **>(self);
    if (words[command_write] && words[command_write] > buffer)
        apply_descriptors(static_cast<ID3D11DeviceContext *>(unwrap(self)), buffer,
                          words[command_write]);
    words[command_write] = buffer;
    words[command_end] = buffer + scratch_bytes - 4096; // the biased limit
    words[command_end + 1] = buffer + scratch_bytes;
    return buffer;
}
void STDMETHODCALLTYPE clear_render_target_x(void *self, void *view, UINT, const FLOAT *color) {
    static_cast<ID3D11DeviceContext *>(unwrap(self))
        ->ClearRenderTargetView(static_cast<ID3D11RenderTargetView *>(unwrap(view)), color);
}
std::atomic<UINT64> context_fences{0};
UINT64 STDMETHODCALLTYPE insert_fence(void *, UINT) { return ++context_fences; }
// the GPU writes the value once the work before it is done, which here it already is
void STDMETHODCALLTYPE write_value_end_of_pipe(void *, void *destination, UINT value, UINT) {
    if (destination)
        std::memcpy(destination, &value, sizeof value);
}
void STDMETHODCALLTYPE context_copy_memory(void *, void *destination, const void *source,
                                           SIZE_T size) {
    std::memmove(destination, source, size);
}
void STDMETHODCALLTYPE context_fill_memory(void *, void *destination, SIZE_T size, UINT value) {
    auto *const words = static_cast<UINT *>(destination);
    for (SIZE_T i = 0; i < size / 4; ++i)
        words[i] = value;
}

// XXSetShader through the in-object table: the shader alone, no class instances
template <class Shader, void (STDMETHODCALLTYPE ID3D11DeviceContext::*Set)(
                            Shader *, ID3D11ClassInstance *const *, UINT)>
void STDMETHODCALLTYPE set_shader(void *self, void *shader) {
    if constexpr (std::is_same_v<Shader, ID3D11GeometryShader>) {
        const std::lock_guard lock(rect_gs_mutex);
        rect_gs_bound[self] = false;
    } else if constexpr (std::is_same_v<Shader, ID3D11VertexShader>) {
        std::memcpy(static_cast<char *>(self) + state::vertex_shader, &shader, sizeof shader);
        const auto d = state::read<std::uint32_t>(self, state::dirty) & ~0x10u;
        std::memcpy(static_cast<char *>(self) + state::dirty, &d, sizeof d);
    } else if constexpr (std::is_same_v<Shader, ID3D11PixelShader>) {
        std::memcpy(static_cast<char *>(self) + state::pixel_shader, &shader, sizeof shader);
        const auto d = state::read<std::uint32_t>(self, state::dirty) & ~0x120u;
        std::memcpy(static_cast<char *>(self) + state::dirty, &d, sizeof d);
    }
    (static_cast<ID3D11DeviceContext *>(unwrap(self))->*Set)(static_cast<Shader *>(unwrap(shader)),
                                                             nullptr, 0);
}

struct TexShadow {
    std::vector<std::byte> bytes;
    UINT row_pitch = 0, slice_pitch = 0;
    bool host_mapped = false;
    void *host_ptr = nullptr;
    UINT host_pitch = 0; // of the host's map, which Unmap copies the rows out to
};
std::mutex tex_map_mutex;
std::map<std::pair<ID3D11Resource *, UINT>, TexShadow> tex_shadows;
std::map<std::tuple<ID3D11DeviceContext *, ID3D11Resource *, UINT>, bool> tex_active_maps;

struct TexFormatInfo {
    UINT unit_bytes = 0;
    bool block = false;
};

TexFormatInfo tex_format_info(DXGI_FORMAT fmt) {
    if ((fmt >= DXGI_FORMAT_BC1_TYPELESS && fmt <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
        (fmt >= DXGI_FORMAT_BC4_TYPELESS && fmt <= DXGI_FORMAT_BC4_SNORM))
        return {8, true};
    if ((fmt >= DXGI_FORMAT_BC2_TYPELESS && fmt <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (fmt >= DXGI_FORMAT_BC5_TYPELESS && fmt <= DXGI_FORMAT_BC5_SNORM) ||
        (fmt >= DXGI_FORMAT_BC6H_TYPELESS && fmt <= DXGI_FORMAT_BC7_UNORM_SRGB))
        return {16, true};
    if (fmt >= DXGI_FORMAT_R32G32B32A32_TYPELESS && fmt <= DXGI_FORMAT_R32G32B32A32_SINT)
        return {16, false};
    if (fmt >= DXGI_FORMAT_R32G32B32_TYPELESS && fmt <= DXGI_FORMAT_R32G32B32_SINT)
        return {12, false};
    if ((fmt >= DXGI_FORMAT_R16G16B16A16_TYPELESS && fmt <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) ||
        fmt == DXGI_FORMAT_Y416)
        return {8, false};
    if ((fmt >= DXGI_FORMAT_R10G10B10A2_TYPELESS && fmt <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) ||
        (fmt >= DXGI_FORMAT_B8G8R8A8_UNORM && fmt <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB))
        return {4, false};
    if ((fmt >= DXGI_FORMAT_R8G8_TYPELESS && fmt <= DXGI_FORMAT_R16_SINT) ||
        fmt == DXGI_FORMAT_B5G6R5_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM ||
        fmt == DXGI_FORMAT_B4G4R4A4_UNORM)
        return {2, false};
    if (fmt >= DXGI_FORMAT_R8_TYPELESS && fmt <= DXGI_FORMAT_A8_UNORM)
        return {1, false};
    return {};
}

void seed_tex_shadow(ID3D11Texture2D *created, const D3D11_TEXTURE2D_DESC &host,
                     const D3D11_SUBRESOURCE_DATA *initial) {
    if (!created || !initial)
        return;
    const auto finfo = tex_format_info(host.Format);
    if (!finfo.unit_bytes)
        return;
    const UINT mips = std::max(host.MipLevels, 1u);
    const UINT slices = std::max(host.ArraySize, 1u);
    const std::lock_guard lock(tex_map_mutex);
    for (UINT s = 0; s < slices; ++s) {
        for (UINT m = 0; m < mips; ++m) {
            const UINT sub = s * mips + m;
            const auto &src = initial[sub];
            if (!src.pSysMem)
                continue;
            const UINT w = std::max(host.Width >> m, 1u), h = std::max(host.Height >> m, 1u);
            const UINT ux = finfo.block ? (w + 3u) / 4u : w;
            const UINT uy = finfo.block ? (h + 3u) / 4u : h;
            const UINT row_bytes = ux * finfo.unit_bytes;
            const UINT src_pitch = src.SysMemPitch ? src.SysMemPitch : row_bytes;
            auto &sh = tex_shadows[{created, sub}];
            sh.row_pitch = row_bytes;
            sh.slice_pitch = row_bytes * uy;
            sh.bytes.assign(sh.slice_pitch, std::byte{0});
            for (UINT r = 0; r < uy; ++r)
                std::memcpy(sh.bytes.data() + std::size_t{r} * row_bytes,
                            static_cast<const std::byte *>(src.pSysMem) +
                                std::size_t{r} * src_pitch,
                            std::min(row_bytes, src_pitch));
        }
    }
}

HRESULT STDMETHODCALLTYPE context_map(void *self, void *resource, UINT subresource,
                                      D3D11_MAP map_type, UINT flags,
                                      D3D11_MAPPED_SUBRESOURCE *mapped) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *const res = static_cast<ID3D11Resource *>(unwrap(resource));
    modules::placement_host_use(res);
    report_stranger(resource, "Map");
    if (res && mapped) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        res->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            auto *const tex = static_cast<ID3D11Texture2D *>(res);
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            const UINT mip = subresource % std::max(td.MipLevels, 1u);
            const UINT w = std::max(td.Width >> mip, 1u), h = std::max(td.Height >> mip, 1u);
            const auto finfo = tex_format_info(td.Format);
            const UINT units_x = finfo.block ? (w + 3u) / 4u : w;
            const UINT units_y = finfo.block ? (h + 3u) / 4u : h;
            if (finfo.unit_bytes > 0 && td.SampleDesc.Count <= 1 &&
                (td.Usage == D3D11_USAGE_DYNAMIC || td.Usage == D3D11_USAGE_DEFAULT) &&
                map_type != D3D11_MAP_READ) {
                if (td.Usage == D3D11_USAGE_DYNAMIC) {
                    const auto hr =
                        ctx->Map(res, subresource,
                                 map_type == D3D11_MAP_WRITE ? D3D11_MAP_WRITE_DISCARD : map_type,
                                 flags, mapped);
                    if (SUCCEEDED(hr) && mapped->pData) {
                        const std::lock_guard lock(tex_map_mutex);
                        auto &sh = tex_shadows[{res, subresource}];
                        // The title's rows follow each other with nothing between them,
                        // whatever the host's pitch is. Burnout Paradise copies its video
                        // frames in without reading the pitch it is given: 1920 bytes a row,
                        // where the host's rows were 2048 apart (streaks, and a green band
                        // for the rows it never reached).
                        const UINT pitch = units_x * finfo.unit_bytes;
                        const std::size_t total = std::size_t{pitch} * units_y;
                        if (sh.bytes.size() != total) {
                            const auto prev = std::move(sh.bytes);
                            const UINT prev_pitch = sh.row_pitch;
                            sh.bytes.assign(total, std::byte{0});
                            if (!prev.empty() && prev_pitch > 0) {
                                const UINT copy_row = std::min(prev_pitch, pitch);
                                const std::size_t prev_rows = prev.size() / prev_pitch;
                                for (UINT r = 0; r < std::min<UINT>(units_y, prev_rows); ++r)
                                    std::memcpy(sh.bytes.data() + std::size_t{r} * pitch,
                                                prev.data() + std::size_t{r} * prev_pitch,
                                                copy_row);
                            }
                            sh.row_pitch = pitch;
                            sh.slice_pitch = static_cast<UINT>(total);
                        }
                        // The title writes into the shadow, which keeps what the texture
                        // had (a console map does not discard), and Unmap copies it out once.
                        // The host's pointer is only ever written, never read: a discard map
                        // is write-combined memory on many drivers (DXVK's always is), where
                        // reading a full frame back took most of a second per map.
                        sh.host_mapped = true;
                        sh.host_ptr = mapped->pData;
                        sh.host_pitch = mapped->RowPitch;
                        mapped->pData = sh.bytes.data();
                        mapped->RowPitch = sh.row_pitch;
                        mapped->DepthPitch = sh.slice_pitch;
                        tex_active_maps[{ctx, res, subresource}] = true;
                        return hr;
                    }
                } else {
                    const std::lock_guard lock(tex_map_mutex);
                    auto &sh = tex_shadows[{res, subresource}];
                    const UINT pitch = (units_x * finfo.unit_bytes + 255u) & ~255u;
                    const std::size_t total = std::size_t{pitch} * units_y;
                    if (sh.bytes.size() != total) {
                        sh.bytes.assign(total, std::byte{0});
                        sh.row_pitch = pitch;
                        sh.slice_pitch = static_cast<UINT>(total);
                    }
                    sh.host_mapped = false;
                    sh.host_ptr = nullptr;
                    mapped->pData = sh.bytes.data();
                    mapped->RowPitch = sh.row_pitch;
                    mapped->DepthPitch = sh.slice_pitch;
                    tex_active_maps[{ctx, res, subresource}] = false;
                    return S_OK;
                }
            }
        }
    }
    const auto hr = ctx->Map(res, subresource, map_type, flags, mapped);
    if (SUCCEEDED(hr) && mapped && mapped->pData && subresource == 0) {
        const std::lock_guard lock(cb_mutex);
        if (const auto shadow = cb_shadows.find(static_cast<ID3D11Buffer *>(res));
            shadow != cb_shadows.end()) {
            auto &map = cb_mapped[{ctx, res}];
            map.host = mapped->pData;
            map.reads = map_type == D3D11_MAP_READ || map_type == D3D11_MAP_READ_WRITE;
            if (!map.reads) {
                map.staging = shadow->second.bytes;
                mapped->pData = map.staging.data();
            }
        }
    }
    return hr;
}
void STDMETHODCALLTYPE context_unmap(void *self, void *resource, UINT subresource) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *const res = static_cast<ID3D11Resource *>(unwrap(resource));
    modules::placement_host_use(res);
    {
        std::vector<std::byte> upload_copy;
        UINT up_row = 0, up_slice = 0;
        bool was_tex = false, host_mapped = false;
        {
            const std::lock_guard lock(tex_map_mutex);
            if (const auto act = tex_active_maps.find({ctx, res, subresource});
                act != tex_active_maps.end()) {
                was_tex = true;
                host_mapped = act->second;
                tex_active_maps.erase(act);
                if (auto it = tex_shadows.find({res, subresource}); it != tex_shadows.end()) {
                    if (host_mapped && it->second.host_ptr) {
                        const auto &shadow = it->second;
                        const UINT row = shadow.row_pitch;
                        for (std::size_t at = 0, to = 0; row && at + row <= shadow.bytes.size();
                             at += row, to += shadow.host_pitch)
                            std::memcpy(static_cast<std::byte *>(shadow.host_ptr) + to,
                                        shadow.bytes.data() + at, std::min(row, shadow.host_pitch));
                        it->second.host_ptr = nullptr;
                    } else if (!host_mapped) {
                        upload_copy = it->second.bytes;
                        up_row = it->second.row_pitch;
                        up_slice = it->second.slice_pitch;
                    }
                }
            }
        }
        if (was_tex) {
            if (host_mapped)
                ctx->Unmap(res, subresource);
            else if (!upload_copy.empty())
                ctx->UpdateSubresource(res, subresource, nullptr, upload_copy.data(), up_row,
                                       up_slice);
            return;
        }
    }
    if (subresource == 0) {
        const std::lock_guard lock(cb_mutex);
        if (const auto m = cb_mapped.find({ctx, res}); m != cb_mapped.end() && m->second.host) {
            auto &map = m->second;
            if (const auto s = cb_shadows.find(static_cast<ID3D11Buffer *>(res));
                s != cb_shadows.end()) {
                auto &shadow = s->second;
                const auto bytes = std::min<std::size_t>(shadow.orig_size, shadow.bytes.size());
                if (map.reads) {
                    std::memcpy(shadow.bytes.data(), map.host, bytes);
                } else {
                    const auto written = std::min(bytes, map.staging.size());
                    std::memcpy(map.host, map.staging.data(), written);
                    std::memcpy(shadow.bytes.data(), map.staging.data(), written);
                }
            }
            // (the entry stays, for its memory: this context maps the buffer again)
            map.host = nullptr;
        }
    }
    ctx->Unmap(res, subresource);
}
void update_cb_shadow_and_gpu(ID3D11DeviceContext *ctx, ID3D11Resource *res, UINT subresource,
                              const D3D11_BOX *box, const void *data, UINT row_pitch,
                              UINT depth_pitch, UINT flags, bool v1) {
    modules::placement_host_use(res);
    if (res && data && subresource == 0) {
        std::vector<std::byte> copy;
        {
            const std::lock_guard lock(cb_mutex);
            if (auto it = cb_shadows.find(static_cast<ID3D11Buffer *>(res));
                it != cb_shadows.end()) {
                auto &shadow = it->second;
                if (box) {
                    if (box->left < shadow.bytes.size() && box->right > box->left) {
                        const auto len = std::min<std::size_t>(box->right - box->left,
                                                               shadow.bytes.size() - box->left);
                        std::memcpy(shadow.bytes.data() + box->left, data, len);
                    }
                } else {
                    std::memcpy(shadow.bytes.data(), data,
                                std::min<std::size_t>(shadow.orig_size, shadow.bytes.size()));
                }
                copy = shadow.bytes;
            }
        }
        if (!copy.empty()) {
            ctx->UpdateSubresource(res, 0, nullptr, copy.data(), 0, 0);
            return;
        }
    }
    if (v1) {
        if (ID3D11DeviceContext1 *c1 = nullptr; SUCCEEDED(ctx->QueryInterface(&c1))) {
            c1->UpdateSubresource1(res, subresource, box, data, row_pitch, depth_pitch, flags);
            c1->Release();
            return;
        }
    }
    ctx->UpdateSubresource(res, subresource, box, data, row_pitch, depth_pitch);
}
void STDMETHODCALLTYPE context_update_subresource(void *self, void *dst, UINT sub,
                                                  const D3D11_BOX *box, const void *data,
                                                  UINT row_pitch, UINT depth_pitch) {
    update_cb_shadow_and_gpu(static_cast<ID3D11DeviceContext *>(unwrap(self)),
                             static_cast<ID3D11Resource *>(unwrap(dst)), sub, box, data, row_pitch,
                             depth_pitch, 0, false);
}
void STDMETHODCALLTYPE context_update_subresource1(void *self, void *dst, UINT sub,
                                                   const D3D11_BOX *box, const void *data,
                                                   UINT row_pitch, UINT depth_pitch, UINT flags) {
    update_cb_shadow_and_gpu(static_cast<ID3D11DeviceContext *>(unwrap(self)),
                             static_cast<ID3D11Resource *>(unwrap(dst)), sub, box, data, row_pitch,
                             depth_pitch, flags, true);
}
template <UINT Stage>
void STDMETHODCALLTYPE context_set_cb1(void *self, UINT start_slot, UINT num_buffers,
                                       void *const *buffers, const UINT *first_constant,
                                       const UINT *num_constants) {
    if (!num_buffers || num_buffers > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)
        return;
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    ID3D11DeviceContext1 *c1 = nullptr;
    if (FAILED(ctx->QueryInterface(&c1)))
        return;
    ID3D11Buffer *host_bufs[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    UINT host_first[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    UINT host_count[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
    for (UINT i = 0; i < num_buffers; ++i) {
        auto *const buf = buffers ? static_cast<ID3D11Buffer *>(unwrap(buffers[i])) : nullptr;
        modules::placement_host_use(buf);
        const UINT fc = first_constant ? first_constant[i] : 0;
        const UINT nc = num_constants ? num_constants[i] : 4096;
        if (!buf) {
            host_bufs[i] = nullptr;
            host_first[i] = 0;
            host_count[i] = 4096;
            continue;
        }
        if (fc % 16 == 0) {
            host_bufs[i] = buf;
            host_first[i] = fc;
            host_count[i] = std::min(4096u, (std::max(nc, 1u) + 15u) & ~15u);
            continue;
        }
        const UINT byte_off = fc * 16, byte_len = std::max(nc, 1u) * 16;
        const UINT aligned_bytes = std::min(65536u, (std::max(byte_len, 256u) + 255u) & ~255u);
        ID3D11Buffer *slice = nullptr;
        std::vector<std::byte> sub(aligned_bytes);
        {
            const std::lock_guard lock(cb_mutex);
            if (const auto s = cb_shadows.find(buf);
                s != cb_shadows.end() && byte_off < s->second.bytes.size()) {
                std::memcpy(sub.data(), s->second.bytes.data() + byte_off,
                            std::min<std::size_t>(byte_len, s->second.bytes.size() - byte_off));
            }
            auto &entry = slice_cbs[{ctx, Stage, start_slot + i}];
            if (!entry.first || entry.second < aligned_bytes) {
                if (entry.first)
                    entry.first->Release();
                entry = {nullptr, 0};
                ID3D11Device *dev = nullptr;
                ctx->GetDevice(&dev);
                const D3D11_BUFFER_DESC bd{aligned_bytes,
                                           D3D11_USAGE_DYNAMIC,
                                           D3D11_BIND_CONSTANT_BUFFER,
                                           D3D11_CPU_ACCESS_WRITE,
                                           0,
                                           0};
                if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                    entry.second = aligned_bytes;
                dev->Release();
            }
            slice = entry.first;
        }
        if (slice) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memcpy(mapped.pData, sub.data(), aligned_bytes);
                ctx->Unmap(slice, 0);
            }
            host_bufs[i] = slice;
            host_first[i] = 0;
            host_count[i] = aligned_bytes / 16;
        } else {
            host_bufs[i] = buf;
            host_first[i] = fc & ~15u;
            host_count[i] = std::min(4096u, (nc + 31u) & ~15u);
        }
    }
    using Set1 = void (STDMETHODCALLTYPE ID3D11DeviceContext1::*)(UINT, UINT, ID3D11Buffer *const *,
                                                                  const UINT *, const UINT *);
    constexpr Set1 setters[] = {
        &ID3D11DeviceContext1::VSSetConstantBuffers1, &ID3D11DeviceContext1::HSSetConstantBuffers1,
        &ID3D11DeviceContext1::DSSetConstantBuffers1, &ID3D11DeviceContext1::GSSetConstantBuffers1,
        &ID3D11DeviceContext1::PSSetConstantBuffers1, &ID3D11DeviceContext1::CSSetConstantBuffers1};
    (c1->*setters[Stage])(start_slot, num_buffers, host_bufs, host_first, host_count);
    c1->Release();
}

template <UINT Stage>
void STDMETHODCALLTYPE set_placed_cb(void *self, UINT slot, void *buffer, void *address) {
    auto *const ctx = static_cast<ID3D11DeviceContext *>(unwrap(self));
    auto *const host = static_cast<ID3D11Buffer *>(unwrap(buffer));
    modules::placement_host_use(host);
    if (!address) {
        using Set =
            void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11Buffer *const *);
        constexpr Set plain[] = {
            &ID3D11DeviceContext::VSSetConstantBuffers, &ID3D11DeviceContext::HSSetConstantBuffers,
            &ID3D11DeviceContext::DSSetConstantBuffers, &ID3D11DeviceContext::GSSetConstantBuffers,
            &ID3D11DeviceContext::PSSetConstantBuffers, &ID3D11DeviceContext::CSSetConstantBuffers};
        (ctx->*plain[Stage])(slot, 1, &host);
        return;
    }
    D3D11_BUFFER_DESC desc{};
    if (host)
        host->GetDesc(&desc);
    UINT offset = 0;
    const auto addr = reinterpret_cast<std::uintptr_t>(address);
    const bool inside = host && buffer_offset(host, addr, offset);
    ID3D11DeviceContext1 *c1 = nullptr;
    if (FAILED(ctx->QueryInterface(&c1)))
        return;
    using Set1 = void (STDMETHODCALLTYPE ID3D11DeviceContext1::*)(UINT, UINT, ID3D11Buffer *const *,
                                                                  const UINT *, const UINT *);
    constexpr Set1 setters[] = {
        &ID3D11DeviceContext1::VSSetConstantBuffers1, &ID3D11DeviceContext1::HSSetConstantBuffers1,
        &ID3D11DeviceContext1::DSSetConstantBuffers1, &ID3D11DeviceContext1::GSSetConstantBuffers1,
        &ID3D11DeviceContext1::PSSetConstantBuffers1, &ID3D11DeviceContext1::CSSetConstantBuffers1};
    if (inside && offset % 256 == 0) {
        const UINT fc = offset / 16;
        const UINT nc = std::min(4096u, ((desc.ByteWidth - offset) / 16 + 15u) & ~15u);
        (c1->*setters[Stage])(slot, 1, &host, &fc, &nc);
        c1->Release();
        return;
    }
    const UINT avail =
        host ? (inside && desc.ByteWidth > offset ? desc.ByteWidth - offset : desc.ByteWidth)
             : 4096u;
    UINT copy_len = std::min(avail ? avail : 4096u, 4096u);
    while (copy_len > 16 && !readable_memory(addr, copy_len))
        copy_len /= 2;
    const UINT aligned_bytes = (std::max(copy_len, 256u) + 255u) & ~255u;
    ID3D11Buffer *slice = nullptr;
    {
        const std::lock_guard lock(cb_mutex);
        auto &entry = slice_cbs[{ctx, Stage, slot}];
        if (!entry.first || entry.second < aligned_bytes) {
            if (entry.first)
                entry.first->Release();
            entry = {nullptr, 0};
            ID3D11Device *dev = nullptr;
            ctx->GetDevice(&dev);
            const D3D11_BUFFER_DESC bd{aligned_bytes,
                                       D3D11_USAGE_DYNAMIC,
                                       D3D11_BIND_CONSTANT_BUFFER,
                                       D3D11_CPU_ACCESS_WRITE,
                                       0,
                                       0};
            if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &entry.first)))
                entry.second = aligned_bytes;
            dev->Release();
        }
        slice = entry.first;
    }
    if (slice && readable_memory(addr, copy_len)) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(slice, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memset(mapped.pData, 0, aligned_bytes);
            std::memcpy(mapped.pData, address, copy_len);
            ctx->Unmap(slice, 0);
        }
        const UINT fc = 0, nc = aligned_bytes / 16;
        (c1->*setters[Stage])(slot, 1, &slice, &fc, &nc);
    } else if (host) {
        const UINT fc = inside ? (offset / 16) & ~15u : 0u;
        const UINT nc = std::min(4096u, (desc.ByteWidth / 16 + 15u) & ~15u);
        (c1->*setters[Stage])(slot, 1, &host, &fc, &nc);
    }
    c1->Release();
}

// Desktop slot of every ID3D11DeviceContext1 method, with what its arguments are.
std::array<Method, 134> context_methods() {
    std::array<Method, 134> methods{};
    const auto set = [&](std::size_t slot, std::initializer_list<Fix> fixes = {}) {
        methods[slot] = forward(slot, fixes);
    };
    set(3, {out(1, Kind::device)});
    for (std::size_t slot = 4; slot <= 6; ++slot)
        set(slot);
    // per stage: constant buffers, shader resources, samplers (start, count, array)
    for (std::size_t slot : {7, 16, 22, 62, 66, 71, 8, 25, 31, 59, 63, 67, 10, 26, 32, 61, 65, 70})
        set(slot, {in_array(3, 2)});
    for (std::size_t slot : {9, 11, 23, 60, 64, 69}) // shader, class instances
        set(slot, {in(1), in_array(2, 3)});
    for (std::size_t slot : {12, 13, 20, 21, 24, 38, 41, 44, 45, 110, 111, 112, 113})
        set(slot); // draws, topology, viewports, scissors, ClearState, Flush
    for (std::size_t slot : {12, 13, 20, 21, 38})
        methods[slot].draws = true;
    methods[14] = custom(&context_map);
    methods[15] = custom(&context_unmap);
    set(17, {in(1)}); // IASetInputLayout
    set(18, {in_array(3, 2)});
    set(19, {in(1)});
    for (std::size_t slot : {27, 28, 29, 30}) // Begin, End, GetData, SetPredication
        set(slot, {in(1)});
    set(33, {in_array(2, 1), in(3)}); // OMSetRenderTargets
    set(34, {in_array(2, 1), in(3), in_array(6, 5)});
    set(35, {in(1)});
    set(36, {in(1)});
    set(37, {in_array(2, 1)});
    for (std::size_t slot : {39, 40, 42, 43}) // indirect draws, RSSetState
        set(slot, {in(1)});
    methods[39].draws = methods[40].draws = true;
    set(46, {in(1), in(6)}); // CopySubresourceRegion
    set(47, {in(1), in(2)}); // CopyResource
    methods[48] = custom(&context_update_subresource);
    set(49, {in(1), in(3)});
    for (std::size_t slot : {50, 51, 52, 54}) // clears, GenerateMips
        set(slot, {in(1)});
    methods[53] = custom(&clear_depth_stencil);
    methods[55] = custom(&set_min_lod);
    methods[56] = custom(&get_min_lod);
    set(57, {in(1), in(3)}); // ResolveSubresource
    methods[58] = custom(&execute_command_list);
    set(68, {in_array(3, 2)});
    // what is bound, per stage: constant buffers, shader resources, samplers, shader
    for (std::size_t slot : {72, 77, 81, 100, 104, 109, 125, 126, 127, 128, 129, 130})
        set(slot, {out_array(3, 2, Kind::buffer)});
    for (std::size_t slot : {73, 84, 87, 97, 101, 105, 106})
        set(slot, {out_array(3, 2, Kind::view)});
    for (std::size_t slot : {75, 85, 88, 99, 103, 108})
        set(slot, {out_array(3, 2, Kind::state)});
    for (std::size_t slot : {74, 76, 82, 98, 102, 107})
        set(slot, {out(1, Kind::child)});
    set(78, {out(1, Kind::child)});                             // IAGetInputLayout
    set(79, {out_array(3, 2, Kind::buffer)});                   // IAGetVertexBuffers
    set(80, {out(1, Kind::buffer)});                            // IAGetIndexBuffer
    set(83);                                                    // IAGetPrimitiveTopology
    set(86, {out(1, Kind::state)});                             // GetPredication
    set(89, {out_array(2, 1, Kind::view), out(3, Kind::view)}); // OMGetRenderTargets
    set(90, {out_array(2, 1, Kind::view), out(3, Kind::view), out_array(6, 5, Kind::view)});
    set(91, {out(1, Kind::state)});
    set(92, {out(1, Kind::state)});
    set(93, {out_array(2, 1, Kind::buffer)}); // SOGetTargets
    set(94, {out(1, Kind::state)});
    set(95);
    set(96);
    methods[114] = custom(&finish_command_list); // FinishCommandList
    set(115, {in(1), in(6)});
    methods[116] = custom(&context_update_subresource1);
    set(117, {in(1)});
    set(118, {in(1)});
    methods[119] = custom(&context_set_cb1<0>);
    methods[120] = custom(&context_set_cb1<1>);
    methods[121] = custom(&context_set_cb1<2>);
    methods[122] = custom(&context_set_cb1<3>);
    methods[123] = custom(&context_set_cb1<4>);
    methods[124] = custom(&context_set_cb1<5>);
    set(132, {in(1)});
    set(133, {in(1)});
    return methods;
}
// The context has its methods twice: in the vtable, two slots later than on the desktop
// like every device child, and as pointers inside the object, which is how titles call
// most of them. That table is in desktop
// order with VSSetConstantBuffers (desktop 7) at 131, desktop + 124, and has no
// IASetPrimitiveTopology (24; the topology is state), so from 25 on it is desktop + 123.
// Its shader setters take the shader alone.
Layout context() {
    constexpr std::size_t object_table = 124;
    Layout result{"context", object_slots};
    device_child(result);
    const auto methods = context_methods();
    for (std::size_t host = 7; host < methods.size(); ++host)
        result.vtable[host + 2] = methods[host];
    for (std::size_t host = 3; host < methods.size(); ++host)
        if (host != 24)
            result.object[host + object_table - (host >= 25)] = methods[host];
    using Context = ID3D11DeviceContext;
    result.object[9 + object_table] = custom(&set_shader<ID3D11PixelShader, &Context::PSSetShader>);
    result.object[11 + object_table] =
        custom(&set_shader<ID3D11VertexShader, &Context::VSSetShader>);
    result.object[23 + object_table] =
        custom(&set_shader<ID3D11GeometryShader, &Context::GSSetShader>);
    result.object[60 + 123] = custom(&set_shader<ID3D11HullShader, &Context::HSSetShader>);
    result.object[64 + 123] = custom(&set_shader<ID3D11DomainShader, &Context::DSSetShader>);
    result.object[69 + 123] = custom(&set_shader<ID3D11ComputeShader, &Context::CSSetShader>);
    // ID3D11DeviceContextX's own methods (OS 6.2.11396 order), in the
    // vtable and in the object at the vtable slot + 124: PIX, counters, caches, fences,
    // limits and hints have no effect here
    const auto console = [&](std::size_t slot, Method method) {
        result.vtable[slot] = method;
        result.object[slot + 124] = method;
    };
    for (std::size_t slot = 141; slot <= 154; ++slot) // PIX..InsertWaitUntilIdle
        console(slot, {Method::ignore});
    console(155, custom(&insert_fence));
    console(156, {Method::ignore}); // InsertWaitOnFence
    // Remap...Inheritance: which bindings a command list takes over from the context that
    // runs it. Lists take over nothing here, so there is nothing to remap.
    console(157, custom(&remap_rt_inheritance));
    for (std::size_t slot = 158; slot <= 160; ++slot)
        console(slot, {Method::ignore});
    // Set{Fast,Placement}{ConstantBuffer,ShaderResource,Sampler} per stage from 161, in the
    // order PS, VS, GS, CS, HS, DS
    using Buffer = ID3D11Buffer;
    using View = ID3D11ShaderResourceView;
    using Sampler = ID3D11SamplerState;
    const Method fast[] = {custom(&set_one<Buffer, &Context::PSSetConstantBuffers>),
                           custom(&set_one<View, &Context::PSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::PSSetSamplers>),
                           custom(&set_one<Buffer, &Context::VSSetConstantBuffers>),
                           custom(&set_one<View, &Context::VSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::VSSetSamplers>),
                           custom(&set_one<Buffer, &Context::GSSetConstantBuffers>),
                           custom(&set_one<View, &Context::GSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::GSSetSamplers>),
                           custom(&set_one<Buffer, &Context::CSSetConstantBuffers>),
                           custom(&set_one<View, &Context::CSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::CSSetSamplers>),
                           custom(&set_one<Buffer, &Context::HSSetConstantBuffers>),
                           custom(&set_one<View, &Context::HSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::HSSetSamplers>),
                           custom(&set_one<Buffer, &Context::DSSetConstantBuffers>),
                           custom(&set_one<View, &Context::DSSetShaderResources>),
                           custom(&set_one<Sampler, &Context::DSSetSamplers>),
                           custom(&set_fast_vertex_buffer),
                           custom(&set_fast_index_buffer),
                           custom(&set_placed_cb<4>),
                           custom(&set_placed<View, &Context::PSSetShaderResources>),
                           custom(&set_placed_cb<0>),
                           custom(&set_placed<View, &Context::VSSetShaderResources>),
                           custom(&set_placed_cb<3>),
                           custom(&set_placed<View, &Context::GSSetShaderResources>),
                           custom(&set_placed_cb<5>),
                           custom(&set_placed<View, &Context::CSSetShaderResources>),
                           custom(&set_placed_cb<1>),
                           custom(&set_placed<View, &Context::HSSetShaderResources>),
                           custom(&set_placed_cb<2>),
                           custom(&set_placed<View, &Context::DSSetShaderResources>),
                           custom(&set_placed_vertex_buffer),
                           custom(&set_placed_index_buffer)};
    for (std::size_t i = 0; i < std::size(fast); ++i)
        console(161 + i, fast[i]);
    console(195, {Method::ignore});                   // HSSetTessellationParameters
    for (std::size_t slot = 196; slot <= 208; ++slot) // automatic flush..OMSetSampleMask
        console(slot, {Method::ignore});
    console(209, custom(&make_ce_space));
    console(210, custom(&set_fast_resources));
    console(213, custom(&set_fast_resources_from_batch));
    console(214, {Method::ignore}); // CSPlaceUnorderedAccessView
    console(215, custom(&write_value_end_of_pipe));
    console(216, custom(&context_copy_memory));
    console(217, custom(&context_fill_memory));
    for (std::size_t slot : {220, 221, 222, 224, 225}) // thread traces, wait on present
        console(slot, {Method::ignore});
    console(226, custom(&clear_render_target_x));
    // nothing is compressed here: GetResourceCompression(X) say none, decompressing is done
    for (std::size_t slot = 227; slot <= 230; ++slot)
        console(slot, {Method::ignore});
    console(252, {Method::ignore});
    result.object[8 + object_table] = custom(&set_shader_resource<&Context::PSSetShaderResources>);
    result.object[19 + object_table] = custom(&set_index_buffer);
    result.object[12 + object_table] = custom(&draw_indexed);
    result.object[20 + object_table] = custom(&draw_indexed_instanced);
    result.object[21 + object_table] = custom(&draw_instanced);
    result.apply_state = &apply_context_state;
    result.object[25 + 123] = custom(&set_shader_resource<&Context::VSSetShaderResources>);
    result.object[31 + 123] = custom(&set_shader_resource<&Context::GSSetShaderResources>);
    result.object[59 + 123] = custom(&set_shader_resource<&Context::HSSetShaderResources>);
    result.object[63 + 123] = custom(&set_shader_resource<&Context::DSSetShaderResources>);
    result.object[67 + 123] = custom(&set_shader_resource<&Context::CSSetShaderResources>);
    return result;
}
// The layouts of the first development kits (SDK versions below 2.0). Device
// children have one console method after ID3D11DeviceChild's, not two, so their own methods
// are one slot earlier; the context's table inside the object starts one pointer earlier;
// IDXGIObject has one more method, at 5, and the swap chain's own are one slot later.
Layout early_layout(const Layout &later, Kind kind) {
    auto result = later;
    if (kind == Kind::device)
        return result;
    if (kind == Kind::swap_chain) {
        for (std::size_t slot = 29; slot > 5; --slot)
            result.vtable[slot] = result.vtable[slot - 1];
        result.vtable[5] = Method{Method::ignore};
        return result;
    }
    for (std::size_t slot = 8; slot + 1 < result.vtable.size(); ++slot)
        result.vtable[slot] = result.vtable[slot + 1];
    // what a resource has at 11 there is not known to be GetDescriptor, which writes a lot
    if (kind == Kind::buffer || kind == Kind::texture1d || kind == Kind::texture2d ||
        kind == Kind::texture3d || kind == Kind::resource)
        result.vtable[11] = {};
    if (kind != Kind::context)
        return result;
    // the console's own methods (later slot 141 on) are three pointers earlier: two of them
    // are not there yet. IASetPlacementIndexBuffer and the command buffer's two methods are
    // where titles call them that way.
    constexpr std::size_t console = 141 + 124;
    result.table = later.table - 1;
    for (std::size_t index = 3; index + 3 < result.object.size(); ++index)
        result.object[index] = later.object[index + (index + 3 >= console ? 3 : 1)];
    // XXSetShaderResources takes the desktop's arguments there (start, count, views)
    const auto methods = context_methods();
    result.object[8 + 123] = methods[8];
    result.object[20 + 123] = methods[20];
    result.object[21 + 123] = methods[21];
    for (std::size_t host : {25, 31, 59, 63, 67})
        result.object[host + 122] = methods[host];
    return result;
}
// The first of those kits (SDK 1.5, seen in one title): the context's table inside the
// object is the desktop's vtable as it is, primitive topology included, from word 54, and
// its methods take the desktop's arguments.
// The kit before (SDK 1.4) has that table right after the object's first words, from word
// 5, and no flag is known for it.
Layout earliest_layout(const Layout &later, Kind kind, std::size_t table) {
    auto result = early_layout(later, kind);
    // no ID3D11Device2 yet: the console's own methods follow ID3D11Device1's
    if (kind == Kind::device)
        for (std::size_t slot = 51; slot + 4 < result.vtable.size(); ++slot)
            result.vtable[slot] = later.vtable[slot + 4];
    if (kind == Kind::buffer || kind == Kind::texture1d || kind == Kind::texture2d ||
        kind == Kind::texture3d)
        result.vtable[11] = forward(10); // GetDesc
    if (kind != Kind::context)
        return result;
    result.object = {};
    result.table = table;
    const auto methods = context_methods();
    for (std::size_t host = 3; host < methods.size(); ++host)
        result.object[host + result.table] = methods[host];
    // the console's own follow the desktop's last (133) at once: 77 words before the later
    // kits', going by OMSetDepthStencilStateX, MakeCeSpace and SetFastResources_Debug
    const std::size_t console = 134 + table, earlier = 131 - table;
    for (std::size_t index = console; index + earlier < later.object.size(); ++index)
        result.object[index] = later.object[index + earlier];
    result.object[210 + 124 - earlier] = custom(&set_fast_resources_earliest);
    // no state is left in the object by this kit's headers, and its flag is where the later
    // ones keep theirs of what changed
    result.out_of_line = table == 54 ? 0x168 : 0;
    result.apply_state = [](void *self) {
        auto *const host = static_cast<ID3D11DeviceContext *>(unwrap(self));
        upload_placements(host);
        restore_pixel_views(self);
        probe_draw(host);
    };
    return result;
}
const Layout &layout_of_later(Kind kind);
// The launch kit, whose interfaces are still the desktop's: device children have no console
// method after ID3D11DeviceChild's, resources none before their own, and the device has no
// SetPrivateDataInterfaceGraphics. What the console added follows the desktop's methods.
Layout launch_layout(const Layout &later, Kind kind) {
    auto result = later;
    if (kind == Kind::swap_chain || kind == Kind::dma || kind == Kind::compute)
        return result;
    // the console's own methods alone, from the third: CreateDmaEngineContext is the device's
    // first there (GetImmediateContextX is not there yet), the PIX events the context's
    if (kind == Kind::device_x || kind == Kind::context_x) {
        const auto &whole = layout_of_later(kind == Kind::device_x ? Kind::device : Kind::context);
        const std::size_t first = kind == Kind::device_x ? 56 : 141;
        result = Layout{kind == Kind::device_x ? "device (console methods)"
                                               : "context (console methods)"};
        for (std::size_t slot = 3; slot + first - 3 < whole.vtable.size(); ++slot)
            result.vtable[slot] = whole.vtable[slot + first - 3];
        return result;
    }
    if (kind == Kind::device) {
        for (std::size_t slot = 37; slot + 1 < result.vtable.size(); ++slot)
            result.vtable[slot] = later.vtable[slot + 1];
        return result;
    }
    const bool memory = kind == Kind::buffer || kind == Kind::texture1d ||
                        kind == Kind::texture2d || kind == Kind::texture3d ||
                        kind == Kind::resource;
    for (std::size_t slot = 7; slot + 3 < result.vtable.size(); ++slot)
        result.vtable[slot] = later.vtable[slot + (memory && slot >= 10 ? 3 : 2)];
    return result;
}
// 0 later kits, 1 the first ones, 2 the launch kit, 3 the first of the first ones
std::atomic<int> kit_layout{0};
} // namespace

namespace {
const Layout *later_layouts = nullptr;
const Layout &layout_of_later(Kind kind) { return later_layouts[static_cast<std::size_t>(kind)]; }
} // namespace

const Layout &layout(Kind kind) {
    static const Layout layouts[] = {
        device(),
        context(),
        swap_chain(),
        resource("buffer", 10),
        resource("texture 1D", 10),
        resource("texture 2D", 10),
        resource("texture 3D", 10),
        resource("resource", 9),
        view(),
        [] {
            auto state = child("state", 8);
            state.vtable[10] = custom(&state_desc_x);
            state.words = child_words;
            return state;
        }(),
        [] {
            auto dc = child("device child", 6);
            dc.vtable[9] = {Method::ignore};
            return dc;
        }(),
        dma(),
        compute(),
        Layout{"device (console methods)"},
        Layout{"context (console methods)"},
    };
    static const auto early = [] {
        std::array<Layout, std::size(layouts)> result;
        for (std::size_t kind = 0; kind < result.size(); ++kind)
            result[kind] = early_layout(layouts[kind], static_cast<Kind>(kind));
        return result;
    }();
    static const auto launch = [] {
        later_layouts = layouts;
        std::array<Layout, std::size(layouts)> result;
        for (std::size_t kind = 0; kind < result.size(); ++kind)
            result[kind] = launch_layout(layouts[kind], static_cast<Kind>(kind));
        return result;
    }();
    static const auto earliest = [] {
        std::array<Layout, std::size(layouts)> result;
        for (std::size_t kind = 0; kind < result.size(); ++kind)
            result[kind] = earliest_layout(layouts[kind], static_cast<Kind>(kind), 54);
        return result;
    }();
    static const auto before = [] {
        std::array<Layout, std::size(layouts)> result;
        for (std::size_t kind = 0; kind < result.size(); ++kind)
            result[kind] = earliest_layout(layouts[kind], static_cast<Kind>(kind), 5);
        return result;
    }();
    const auto *const kit = kit_layout == 2   ? launch.data()
                            : kit_layout == 3 ? earliest.data()
                            : kit_layout == 4 ? before.data()
                            : kit_layout == 1 ? early.data()
                                              : layouts;
    return kit[static_cast<std::size_t>(kind)];
}
void first_development_kits(bool yes, bool launch, int earliest) {
    kit_layout = !yes ? 0 : launch ? 2 : earliest ? 2 + earliest : 1;
}
bool first_development_kits() { return kit_layout != 0; }
bool launch_kit() { return kit_layout == 2; }

// Console-only interface IDs, as the system's d3d11_x.dll exports them. Titles use the
// "performance" ones as the device and the context themselves.
constexpr GUID device_2{
    0x9d06dffa, 0xd1e5, 0x4d07, {0x83, 0xa8, 0x1b, 0xb1, 0x23, 0xf2, 0xf8, 0x41}};
constexpr GUID device_x{
    0x177700f9, 0x876a, 0x4436, {0xb3, 0x68, 0x36, 0xa6, 0x04, 0xf8, 0x2c, 0xef}};
constexpr GUID performance_device_x{
    0x88671610, 0x712e, 0x4f1e, {0x84, 0xab, 0x01, 0xb5, 0x94, 0x8b, 0xd3, 0x73}};
constexpr GUID context_2{
    0x420d5b32, 0xb90c, 0x4da4, {0xbe, 0xf0, 0x35, 0x9f, 0x6a, 0x24, 0xa8, 0x3a}};
constexpr GUID context_x{
    0x48800095, 0x7134, 0x4be7, {0x91, 0x86, 0xb8, 0x6b, 0xec, 0xb2, 0x64, 0x77}};
constexpr GUID performance_context_x{
    0x9458fe06, 0xc78d, 0x47f7, {0x96, 0xa0, 0xec, 0x7b, 0x72, 0x7b, 0xe1, 0xe9}};

bool kind_of(const GUID &iid, Kind &kind) {
    if (iid == __uuidof(ID3D11Texture2D))
        kind = Kind::texture2d;
    else if (iid == __uuidof(ID3D11Texture1D))
        kind = Kind::texture1d;
    else if (iid == __uuidof(ID3D11Texture3D))
        kind = Kind::texture3d;
    else if (iid == __uuidof(ID3D11Buffer))
        kind = Kind::buffer;
    else if (iid == __uuidof(ID3D11Resource))
        kind = Kind::resource;
    else if (iid == __uuidof(ID3D11Device) || iid == __uuidof(ID3D11Device1) || iid == device_2 ||
             iid == device_x || iid == performance_device_x)
        kind = Kind::device;
    else if (iid == __uuidof(ID3D11DeviceContext) || iid == __uuidof(ID3D11DeviceContext1) ||
             iid == context_2 || iid == context_x || iid == performance_context_x)
        kind = Kind::context;
    else if (iid == __uuidof(IDXGISwapChain) || iid == __uuidof(IDXGISwapChain1))
        kind = Kind::swap_chain;
    else if (iid == __uuidof(ID3D11VertexShader) || iid == __uuidof(ID3D11PixelShader) ||
             iid == __uuidof(ID3D11GeometryShader) || iid == __uuidof(ID3D11HullShader) ||
             iid == __uuidof(ID3D11DomainShader) || iid == __uuidof(ID3D11ComputeShader) ||
             iid == __uuidof(ID3D11InputLayout))
        kind = Kind::child;
    else if (iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11ShaderResourceView) ||
             iid == __uuidof(ID3D11RenderTargetView) || iid == __uuidof(ID3D11DepthStencilView) ||
             iid == __uuidof(ID3D11UnorderedAccessView))
        kind = Kind::view;
    else if (iid == __uuidof(ID3D11BlendState) || iid == __uuidof(ID3D11BlendState1) ||
             iid == __uuidof(ID3D11DepthStencilState) || iid == __uuidof(ID3D11RasterizerState) ||
             iid == __uuidof(ID3D11RasterizerState1) || iid == __uuidof(ID3D11SamplerState) ||
             iid == __uuidof(ID3D11ClassLinkage) || iid == __uuidof(ID3D11Asynchronous) ||
             iid == __uuidof(ID3D11Query) || iid == __uuidof(ID3D11Predicate) ||
             iid == __uuidof(ID3D11Counter) || iid == __uuidof(ID3D11CommandList))
        kind = Kind::state;
    else
        return false;
    return true;
}
} // namespace xv::runtime::durango::d3d11x
