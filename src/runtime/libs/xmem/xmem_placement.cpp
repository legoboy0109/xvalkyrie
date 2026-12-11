#include "runtime/libs/xmem/xmem_placement.hpp"
#include "backends/graphics/backend.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/xg_x/xg_x.hpp"
#include "runtime/libs/xmem/xmem.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execution>
#include <intrin.h>
#include <map>
#include <mutex>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
struct Placement {
    ID3D11Resource *resource; // one reference of ours, or null for a Direct3D 12 one
    std::uintptr_t start, end;
    bool dirty;
    UINT tile_mode, pitch;
    ID3D12Resource *d3d12 = nullptr; // one reference of ours
    D3D12_RESOURCE_DESC desc{};
    bool series = false;          // laid out as the Series console's xg_xs.dll says, from `layout`
    D3D12_RESOURCE_DESC layout{}; // the description the title gave, with its swizzle mode
    // its memory is read-only, so that a write is seen; one already writable is not made so
    // again: the title's storage queues write a placement's memory a page at a time
    mutable bool guarded = false;
    std::uint64_t uploaded_at = 0, uploads = 0;
    // the frame a Direct3D 11 texture was last uploaded in (see upload_placements)
    std::uint64_t uploaded_frame = ~std::uint64_t{0};
    // A constant buffer bound out of this memory itself (placement_read_directly): no copy of
    // it is kept in the host's buffer, so it is neither watched nor uploaded. `host_used`
    // once the host's buffer was used after all, which ends that for good.
    bool direct = false, host_used = false;
    bool looked = false;   // waiting for its memory, and looked at once since (take_d3d12_uploads)
    bool streamed = false; // written since its upload by the host for the title, not by the title
    // A big buffer is watched and uploaded a chunk at a time: a title that rewrites a few
    // kilobytes of a 100 MB buffer each frame (Burnout Paradise's) would otherwise have all of
    // it copied each frame. Empty for a placement taken whole; else one flag per chunk, set
    // while the chunk is written since its upload and so not guarded.
    std::vector<std::uint8_t> chunks;
};
// where each Direct3D 11 resource's placement starts: asked at every fast bind of a constant
// buffer, thousands of times a frame, which a walk through all the placements is too slow for
std::unordered_map<ID3D11Resource *, std::uintptr_t> starts;
// How many placements are read directly: placement_host_use is asked at every use of a host
// object, and has nothing to look up while there is none.
std::atomic<unsigned> direct_placements{0};
void release(Placement &placement) {
    if (placement.direct) {
        placement.direct = false;
        --direct_placements;
    }
    if (placement.resource) {
        if (const auto known = starts.find(placement.resource);
            known != starts.end() && known->second == placement.start)
            starts.erase(known);
        placement.resource->Release();
    }
    if (placement.d3d12)
        placement.d3d12->Release();
}
// Taken again by the fault handler when code of ours writes to a placement's memory while
// it holds it
std::recursive_mutex mutex;
std::map<std::uintptr_t, Placement> placements; // by start
std::vector<std::uintptr_t> dirty;              // starts of the ones written since uploaded
std::uintptr_t largest = 0;
PVOID handler = nullptr;

constexpr std::uintptr_t page = 4096;
std::uintptr_t page_down(std::uintptr_t address) { return address & ~(page - 1); }
std::uintptr_t page_up(std::uintptr_t address) { return (address + page - 1) & ~(page - 1); }
// region by region: VirtualProtect fails for a range over more than one allocation, and the
// title's physical memory is mapped as many views
void protect(std::uintptr_t start, std::uintptr_t end, DWORD protection) {
    const auto first = page_down(start), last = page_up(end);
    std::uintptr_t span_start = 0, span_end = 0;
    void *span_alloc = nullptr;
    bool span_differs = false;
    const auto flush = [&] {
        if (span_start && span_differs) {
            DWORD previous = 0;
            VirtualProtect(reinterpret_cast<void *>(span_start), span_end - span_start, protection,
                           &previous);
        }
        span_start = span_end = 0;
        span_alloc = nullptr;
        span_differs = false;
    };
    for (auto at = first; at < last;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info)) {
            flush();
            return;
        }
        const auto region_end =
            std::min(last, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
        if (info.State != MEM_COMMIT) {
            flush();
            at = region_end > at ? region_end : at + page;
            continue;
        }
        if (span_start && info.AllocationBase == span_alloc && span_end == at) {
            span_end = region_end;
        } else {
            flush();
            span_start = at;
            span_end = region_end;
            span_alloc = info.AllocationBase;
        }
        if (info.Protect != protection)
            span_differs = true;
        at = region_end > at ? region_end : at + page;
    }
    flush();
}
// the placement's memory at every address the title sees it at: a physical page may be mapped
// at several, and a write through any of them is one to the placement
void protect(const Placement &placement, DWORD protection) {
    placement.guarded = protection == PAGE_READONLY;
    protect(placement.start, placement.end, protection);
    for (const auto &[start, end] : other_views(placement.start, placement.end))
        protect(start, end, protection);
}
// Chunks start on a page, so that no page is shared by two of them: one made writable would
// leave the other unwatched.
constexpr std::uintptr_t chunk_bytes = 64 * 1024;
std::uintptr_t chunk_base(const Placement &placement) { return page_down(placement.start); }
void protect_chunk(const Placement &placement, std::size_t chunk, DWORD protection) {
    const auto first = std::max(placement.start, chunk_base(placement) + chunk * chunk_bytes);
    const auto last = std::min(placement.end, chunk_base(placement) + (chunk + 1) * chunk_bytes);
    protect(first, last, protection);
    for (const auto &[start, end] : other_views(first, last))
        protect(start, end, protection);
}
// the chunks that hold [first, last) are written: set free to be written
void mark_chunks(Placement &placement, std::uintptr_t first, std::uintptr_t last) {
    first = std::max(first, placement.start);
    last = std::min(last, placement.end);
    if (first >= last)
        return;
    for (auto chunk = (first - chunk_base(placement)) / chunk_bytes;
         chunk <= (last - 1 - chunk_base(placement)) / chunk_bytes; ++chunk)
        if (!placement.chunks[chunk]) {
            placement.chunks[chunk] = 1;
            protect_chunk(placement, chunk, PAGE_READWRITE);
        }
}
// memory the host is writing for the title (see TitleWrite), at each address it is seen at:
// its placements are guarded again when it is done
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> writing;
bool being_written(const Placement &placement) {
    const auto first = page_down(placement.start), last = page_up(placement.end);
    return std::any_of(writing.begin(), writing.end(), [&](const auto &range) {
        return range.first < last && range.second > first;
    });
}
void guard(const Placement &placement) {
    if (!placement.direct && !being_written(placement))
        protect(placement, PAGE_READONLY);
}
bool writable(std::uintptr_t address) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof info) &&
           (info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
}

// the first write to a placement's memory since its last upload
LONG CALLBACK written(EXCEPTION_POINTERS *exception) {
    const auto *record = exception->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 ||
        record->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto address = static_cast<std::uintptr_t>(record->ExceptionInformation[1]);
    const std::lock_guard lock(mutex);
    bool ours = false;
    // the ones whose pages hold the address: they start at most `largest` before it
    const auto mark = [&](std::uintptr_t written) {
        for (auto at = placements.upper_bound(page_up(written + 1)); at != placements.begin();) {
            auto &placement = (--at)->second;
            if (page_down(placement.start) + largest + page < written)
                break;
            if (written >= page_down(placement.start) && written < page_up(placement.end)) {
                ours = true;
                // one read directly shares this page with a watched one: only made writable
                if (placement.direct)
                    continue;
                if (!placement.dirty)
                    dirty.push_back(placement.start);
                placement.dirty = true;
                placement.streamed = false;
                if (placement.chunks.empty())
                    protect(placement, PAGE_READWRITE);
                else
                    mark_chunks(placement, written, written + 1);
            }
        }
    };
    mark(address);
    // or a placement's memory seen at another address of its physical page
    if (!ours)
        for (const auto &[start, end] : other_views(address, address + 1))
            mark(start);
    // going on is only right if the write can now happen; otherwise it faults again forever
    if (ours && !writable(address))
        protect(address, address + 1, PAGE_READWRITE);
    // A page another thread opened between the fault and this handler (its placement let go
    // of, or written by it first) takes the write now: it is made again, not a crash.
    return writable(address) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

UINT row_bytes(UINT width, DXGI_FORMAT format) {
    const auto size = format_size(static_cast<std::uint32_t>(format));
    width = std::max(width, 1u);
    return size.blocks ? (width + 3) / 4 * size.bytes : width * size.bytes;
}
UINT rows(UINT height, DXGI_FORMAT format) {
    height = std::max(height, 1u);
    return format_size(static_cast<std::uint32_t>(format)).blocks ? (height + 3) / 4 : height;
}
// the subresources of a 2D texture in XG's linear layout: per array slice, mips in order
std::size_t texture_layout(const D3D11_TEXTURE2D_DESC &desc, std::uintptr_t address,
                           D3D11_SUBRESOURCE_DATA *data, UINT count, UINT linear_pitch = 0) {
    const UINT mips = std::max(desc.MipLevels, 1u);
    const auto fsize = format_size(static_cast<std::uint32_t>(desc.Format));
    std::size_t offset = 0;
    for (UINT slice = 0; slice < std::max(desc.ArraySize, 1u); ++slice)
        for (UINT mip = 0; mip < mips; ++mip) {
            auto pitch = row_bytes(desc.Width >> mip, desc.Format);
            if (mip == 0 && linear_pitch >= desc.Width && !fsize.blocks)
                pitch = linear_pitch * fsize.bytes;
            const auto bytes = std::size_t{pitch} * rows(desc.Height >> mip, desc.Format);
            if (const auto index = slice * mips + mip; data && index < count)
                data[index] = {reinterpret_cast<const void *>(address + offset), pitch,
                               static_cast<UINT>(bytes)};
            offset += bytes;
        }
    return offset;
}
std::size_t resource_bytes(ID3D11Resource *resource) {
    D3D11_RESOURCE_DIMENSION dimension;
    resource->GetType(&dimension);
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC desc;
        static_cast<ID3D11Buffer *>(resource)->GetDesc(&desc);
        return desc.ByteWidth;
    }
    if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC desc;
        static_cast<ID3D11Texture2D *>(resource)->GetDesc(&desc);
        return texture_layout(desc, 0, nullptr, 0);
    }
    return 0;
}
bool readable(std::uintptr_t start, std::size_t bytes) {
    materialize_title_memory(start, bytes);
    for (auto at = page_down(start); at < start + bytes;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info) ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return false;
        at = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}
// XG_TEXTURE2D_DESC and the two XGTextureAddressComputer vtables of the console's xg_x.dll:
// CopyFromSubresource is at 6 in the older one, at 9 in the newer, which has the resource
// size at 3 where the older has the offset of a mip (0 for the first)
struct XgTexture2D {
    UINT width, height, mips, array_size, format, sample_count, sample_quality, usage, bind_flags,
        cpu_access, misc_flags, esram_offset, esram_usage, tile_mode, pitch;
};
// The pitch the title gave a tiled texture is its linear row pitch in bytes, which the tiling
// ignores on the console; the console's XG takes it for a width in elements instead and sizes
// the texture four times too big (Burnout Paradise: 256x256 RGBA8 at pitch 1024 is 1 MB),
// so that reading it runs off the title's memory. A tiled texture's XG gets no pitch.
using CreateComputer = HRESULT(WINAPI *)(const XgTexture2D *, void **);
using Copy = HRESULT(WINAPI *)(void *, void *, UINT, UINT, const void *, UINT, UINT);
CreateComputer console_xg() {
    static const auto create = reinterpret_cast<CreateComputer>(
        detail::system_export("xg_x.dll", "XGCreateTexture2DComputer"));
    return create;
}
// The console's computer for a texture. The first kits' description has one word about
// ESRAM where later ones have two, so the tile mode and the pitch are a word earlier there:
// which it is shows in whether the library takes the description.
HRESULT make_computer(const XgTexture2D &xg, void **computer) {
    const auto create = console_xg();
    if (!create)
        return E_NOTIMPL;
    static std::atomic<int> layout{0}; // 1 the later one, 2 the first kits', 0 not known yet
    auto earlier = xg;
    earlier.esram_usage = xg.tile_mode;
    earlier.tile_mode = xg.pitch;
    auto made = create(layout == 2 ? &earlier : &xg, computer);
    if (SUCCEEDED(made) && layout == 0)
        layout = 1;
    else if (FAILED(made) && layout == 0 && SUCCEEDED(made = create(&earlier, computer)))
        layout = 2;
    return made;
}
bool is_code(const void *address) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(address, &info, sizeof info) && info.State == MEM_COMMIT &&
           (info.Protect &
            (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}
// One subresource out of its tiling, row after row. Later computers copy it themselves. The
// first kits' one ends with the method that says where an element (a pixel, or a block of
// a compressed format) is: the elements of a row lie together eight at a time, the width of
// the smallest tile. SEH only, no objects to unwind here.
bool copy_out(void *computer, void *destination, UINT mip, UINT slice, UINT mips,
              const void *source, UINT row_pitch, UINT slice_pitch, UINT element) {
    using Where = std::int64_t(WINAPI *)(void *, UINT, UINT, UINT64, UINT, UINT, UINT);
    auto *const vtable = *static_cast<void ***>(computer);
    XV_TRY {
        if (is_code(vtable[6])) {
            const auto first =
                reinterpret_cast<std::uint64_t(WINAPI *)(void *, UINT, UINT)>(vtable[3]);
            const auto copy = reinterpret_cast<Copy>(vtable[first(computer, 0, 0) ? 9 : 6]);
            return SUCCEEDED(
                copy(computer, destination, 0, slice * mips + mip, source, row_pitch, slice_pitch));
        }
        const auto where = reinterpret_cast<Where>(vtable[4]);
        const UINT width = row_pitch / element, height = slice_pitch / row_pitch;
        const auto start = where(computer, 0, mip, 0, 0, slice, 0);
        const UINT run =
            width >= 8 && where(computer, 0, mip, 7, 0, slice, 0) == start + 7 * element ? 8 : 1;
        for (UINT y = 0; y < height; ++y)
            for (UINT x = 0; x < width; x += run) {
                const auto at = where(computer, 0, mip, x, y, slice, 0);
                if (at < 0)
                    return false;
                std::memcpy(static_cast<std::uint8_t *>(destination) + std::size_t{y} * row_pitch +
                                std::size_t{x} * element,
                            static_cast<const std::uint8_t *>(source) + at,
                            std::size_t{std::min(run, width - x)} * element);
            }
        return true;
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool detile(ID3D11DeviceContext *context, ID3D11Texture2D *texture,
            const D3D11_TEXTURE2D_DESC &desc, const Placement &placement) {
    const XgTexture2D xg{desc.Width,
                         desc.Height,
                         desc.MipLevels,
                         desc.ArraySize,
                         static_cast<UINT>(desc.Format),
                         desc.SampleDesc.Count,
                         desc.SampleDesc.Quality,
                         static_cast<UINT>(desc.Usage),
                         desc.BindFlags,
                         desc.CPUAccessFlags,
                         desc.MiscFlags,
                         0,
                         0,
                         placement.tile_mode,
                         0}; // none: see above
    void *computer = nullptr;
    if (const auto made = make_computer(xg, &computer); FAILED(made) || !computer) {
        if (static std::atomic<bool> told{false}; made != E_NOTIMPL && !told.exchange(true))
            std::fprintf(stderr,
                         "[Runtime] the console's XG makes nothing of %ux%u mips %u array %u "
                         "format %u tile mode %u pitch %u: 0x%08lx\n",
                         xg.width, xg.height, xg.mips, xg.array_size, xg.format, xg.tile_mode,
                         xg.pitch, static_cast<unsigned long>(made));
        return false;
    }
    auto *const vtable = *static_cast<void ***>(computer);
    const UINT mips = std::max(desc.MipLevels, 1u);
    const UINT element = format_size(static_cast<std::uint32_t>(desc.Format)).bytes;
    std::vector<std::byte> linear;
    bool ok = true;
    for (UINT slice = 0; slice < std::max(desc.ArraySize, 1u) && ok; ++slice)
        for (UINT mip = 0; mip < mips && ok; ++mip) {
            const auto pitch = row_bytes(desc.Width >> mip, desc.Format);
            const auto bytes = pitch * rows(desc.Height >> mip, desc.Format);
            linear.resize(bytes);
            const auto index = slice * mips + mip;
            ok = copy_out(computer, linear.data(), mip, slice, mips,
                          reinterpret_cast<const void *>(placement.start), pitch, bytes, element);
            if (ok)
                context->UpdateSubresource(texture, index, nullptr, linear.data(), pitch, bytes);
        }
    reinterpret_cast<ULONG(WINAPI *)(void *)>(vtable[1])(computer);
    return ok;
}
// the chunks of a big buffer written since its last upload, a run of them at a time
void upload_chunks(ID3D11DeviceContext *context, Placement &placement) {
    const auto base = chunk_base(placement);
    for (std::size_t chunk = 0; chunk < placement.chunks.size();) {
        if (!placement.chunks[chunk]) {
            ++chunk;
            continue;
        }
        auto end = chunk;
        while (end < placement.chunks.size() && placement.chunks[end])
            placement.chunks[end++] = 0;
        // guarded before it is read, as a whole placement is
        const auto first = std::max(placement.start, base + chunk * chunk_bytes);
        const auto last = std::min(placement.end, base + end * chunk_bytes);
        for (auto again = chunk; again < end; ++again)
            protect_chunk(placement, again, PAGE_READONLY);
        const D3D11_BOX box{static_cast<UINT>(first - placement.start), 0, 0,
                            static_cast<UINT>(last - placement.start),  1, 1};
        context->UpdateSubresource(placement.resource, 0, &box,
                                   reinterpret_cast<const void *>(first), 0, 0);
        chunk = end;
    }
}
void upload(ID3D11DeviceContext *context, const Placement &placement) {
    auto *const resource = placement.resource;
    D3D11_RESOURCE_DIMENSION dimension;
    resource->GetType(&dimension);
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC desc;
        static_cast<ID3D11Buffer *>(resource)->GetDesc(&desc);
        if (desc.Usage == D3D11_USAGE_DYNAMIC) {
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(context->Map(resource, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memcpy(mapped.pData, reinterpret_cast<const void *>(placement.start),
                            desc.ByteWidth);
                context->Unmap(resource, 0);
            }
        } else if (desc.Usage == D3D11_USAGE_DEFAULT) {
            context->UpdateSubresource(resource, 0, nullptr,
                                       reinterpret_cast<const void *>(placement.start), 0, 0);
        }
        return;
    }
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return;
    D3D11_TEXTURE2D_DESC desc;
    static_cast<ID3D11Texture2D *>(resource)->GetDesc(&desc);
    if (desc.Usage != D3D11_USAGE_DEFAULT || desc.SampleDesc.Count > 1)
        return;
    if (placement.tile_mode > 1) {
        static std::atomic<bool> reported{false};
        if (!detile(context, static_cast<ID3D11Texture2D *>(resource), desc, placement) &&
            !reported.exchange(true))
            std::fprintf(stderr,
                         "[Runtime] a texture in tile mode %u, and no xg_x.dll of the console "
                         "to read it: it stays as it is\n",
                         placement.tile_mode);
        return;
    }
    std::vector<D3D11_SUBRESOURCE_DATA> data(std::size_t{std::max(desc.MipLevels, 1u)} *
                                             std::max(desc.ArraySize, 1u));
    texture_layout(desc, placement.start, data.data(), static_cast<UINT>(data.size()),
                   placement.pitch);
    for (UINT index = 0; index < data.size(); ++index)
        context->UpdateSubresource(resource, index, nullptr, data[index].pSysMem,
                                   data[index].SysMemPitch, data[index].SysMemSlicePitch);
}
} // namespace

std::size_t tiled_texture_bytes(ID3D11Texture2D *texture, UINT tile_mode, UINT pitch) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const XgTexture2D xg{desc.Width,
                         desc.Height,
                         desc.MipLevels,
                         desc.ArraySize,
                         static_cast<UINT>(desc.Format),
                         desc.SampleDesc.Count,
                         desc.SampleDesc.Quality,
                         static_cast<UINT>(desc.Usage),
                         desc.BindFlags,
                         desc.CPUAccessFlags,
                         desc.MiscFlags,
                         0,
                         0,
                         tile_mode,
                         0}; // none: see above
    void *computer = nullptr;
    if (FAILED(make_computer(xg, &computer)) || !computer)
        return 0;
    std::size_t size = 0;
    auto *const vtable = *static_cast<void ***>(computer);
    XV_TRY {
        if (is_code(vtable[6])) {
            const auto first =
                reinterpret_cast<std::uint64_t(WINAPI *)(void *, UINT, UINT)>(vtable[3]);
            const auto got = first(computer, 0, 0);
            if (got)
                size = static_cast<std::size_t>(got);
        }
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) {}
    reinterpret_cast<ULONG(WINAPI *)(void *)>(vtable[1])(computer);
    return size;
}

void track_placement(ID3D11Resource *resource, const void *address, UINT tile_mode, UINT pitch) {
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    auto bytes = resource ? resource_bytes(resource) : 0;
    if (resource && tile_mode > 1) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            const auto tiled =
                tiled_texture_bytes(static_cast<ID3D11Texture2D *>(resource), tile_mode, pitch);
            if (tiled && readable(start, tiled))
                bytes = tiled;
        }
    }
    if (!address || !bytes || !readable(start, bytes))
        return;
    const std::lock_guard lock(mutex);
    if (!handler)
        handler = AddVectoredExceptionHandler(1, &written);
    for (auto it = placements.begin(); it != placements.end();) {
        if (it->first == start || it->second.resource == resource) {
            protect(it->second, PAGE_READWRITE);
            release(it->second);
            it = placements.erase(it);
        } else {
            ++it;
        }
    }
    resource->AddRef();
    largest = std::max<std::uintptr_t>(largest, bytes);
    // a tiled texture was created from its memory as if it were linear: read it properly
    // before its first use
    const auto &placement =
        placements[start] = {resource, start, start + bytes, tile_mode > 1, tile_mode, pitch};
    starts[resource] = start;
    if (placement.dirty)
        dirty.push_back(start);
    // a big buffer the host takes parts of. Burnout Paradise's is a 100 MB constant buffer
    // (D3D11's runtime refuses a box for one; the host here, DXVK, does not)
    constexpr std::size_t chunked_from = 4u << 20;
    if (resource && bytes >= chunked_from && tile_mode <= 1) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        D3D11_BUFFER_DESC buffer{};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            static_cast<ID3D11Buffer *>(resource)->GetDesc(&buffer);
            if (buffer.Usage == D3D11_USAGE_DEFAULT)
                placements[start].chunks.assign(
                    (page_up(start + bytes) - page_down(start) + chunk_bytes - 1) / chunk_bytes, 0);
        }
    }
    guard(placements[start]);
}

bool placement_data(const D3D11_TEXTURE2D_DESC &desc, const void *address,
                    D3D11_SUBRESOURCE_DATA *data, UINT count) {
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    return address && desc.SampleDesc.Count <= 1 &&
           readable(start, texture_layout(desc, start, data, count));
}

namespace {
// [address, address + bytes) and where else its physical pages are seen
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> seen_at(const void *address,
                                                               std::size_t bytes) {
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    auto ranges = other_views(start, start + bytes);
    ranges.emplace_back(start, start + bytes);
    return ranges;
}
// the placements in those ranges, dirty and unguarded
void unguard(const std::vector<std::pair<std::uintptr_t, std::uintptr_t>> &ranges) {
    for (const auto &[first, last] : ranges)
        for (auto at = placements.lower_bound(last); at != placements.begin();) {
            auto &placement = (--at)->second;
            if (placement.start + largest < first)
                break;
            if (placement.end <= first || placement.start >= last || placement.direct)
                continue;
            if (!placement.dirty)
                dirty.push_back(placement.start), placement.streamed = true;
            placement.dirty = true;
            if (!placement.chunks.empty())
                mark_chunks(placement, first, last);
            else if (placement.guarded)
                protect(placement, PAGE_READWRITE);
        }
}
} // namespace

void prepare_title_write(const void *address, std::size_t bytes) {
    if (!address || !bytes)
        return;
    const auto ranges = seen_at(address, bytes);
    const std::lock_guard lock(mutex);
    unguard(ranges);
}
TitleWrite::TitleWrite(const void *address, std::size_t bytes) {
    if (!address || !bytes)
        return;
    ranges_ = seen_at(address, bytes);
    const std::lock_guard lock(mutex);
    writing.insert(writing.end(), ranges_.begin(), ranges_.end());
    unguard(ranges_);
}
TitleWrite::~TitleWrite() {
    if (ranges_.empty())
        return;
    const std::lock_guard lock(mutex);
    for (const auto &range : ranges_)
        if (const auto found = std::find(writing.begin(), writing.end(), range);
            found != writing.end())
            writing.erase(found);
    // uploaded from what was written, all of it
    unguard(ranges_);
}

// where a resource's placement starts, 0 for one that has none
std::uintptr_t placement_address_of(ID3D11Resource *resource) {
    const std::lock_guard lock(mutex);
    const auto known = starts.find(resource);
    if (known == starts.end())
        return 0;
    const auto found = placements.find(known->second);
    return found != placements.end() && found->second.resource == resource ? known->second : 0;
}
bool placement_read_directly(ID3D11Resource *resource) {
    const std::lock_guard lock(mutex);
    const auto known = starts.find(resource);
    if (known == starts.end())
        return false;
    const auto found = placements.find(known->second);
    if (found == placements.end() || found->second.resource != resource)
        return false;
    auto &placement = found->second;
    if (placement.direct)
        return true;
    if (placement.host_used)
        return false;
    // only a buffer that can be nothing but a constant buffer: its uses are few, and
    // placement_host_use is told of each
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    D3D11_BUFFER_DESC desc{};
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        static_cast<ID3D11Buffer *>(resource)->GetDesc(&desc);
    if (desc.BindFlags != D3D11_BIND_CONSTANT_BUFFER) {
        placement.host_used = true;
        return false;
    }
    placement.direct = true;
    ++direct_placements;
    // written freely from now on: what is in the host's buffer is no longer looked at
    placement.dirty = false;
    std::fill(placement.chunks.begin(), placement.chunks.end(), std::uint8_t{1});
    protect(placement, PAGE_READWRITE);
    std::fprintf(stderr,
                 "[Runtime] a constant buffer of %zu KB is read out of the title's memory at "
                 "each bind: its memory is no longer watched\n",
                 static_cast<std::size_t>(placement.end - placement.start) >> 10);
    return true;
}
void placement_host_use(void *host_object) {
    if (!direct_placements.load(std::memory_order_relaxed))
        return;
    const std::lock_guard lock(mutex);
    const auto known = starts.find(static_cast<ID3D11Resource *>(host_object));
    if (known == starts.end())
        return;
    const auto found = placements.find(known->second);
    if (found == placements.end() || found->second.resource != host_object || !found->second.direct)
        return;
    auto &placement = found->second;
    placement.direct = false;
    placement.host_used = true;
    --direct_placements;
    // all of it may have been written while it was not watched: uploaded whole at the next
    // draw (every chunk is marked written), and watched again from there
    if (!placement.dirty)
        dirty.push_back(placement.start);
    placement.dirty = true;
    std::fprintf(stderr,
                 "[Runtime] that constant buffer is used by the host after all (%s): its "
                 "memory is watched again\n",
                 detail::guest_location(_ReturnAddress()).c_str());
}
bool readable_memory(std::uint64_t address, std::size_t bytes) {
    return readable(static_cast<std::uintptr_t>(address), bytes);
}

void upload_placements(ID3D11DeviceContext *context) {
    if (!context)
        return;
    ID3D11DeviceContext *immediate = nullptr;
    const auto ensure_immediate = [&]() -> ID3D11DeviceContext * {
        if (context->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED)
            return context;
        if (!immediate) {
            ID3D11Device *dev = nullptr;
            context->GetDevice(&dev);
            if (dev) {
                dev->GetImmediateContext(&immediate);
                dev->Release();
            }
        }
        return immediate ? immediate : context;
    };
    const std::lock_guard lock(mutex);
    std::vector<std::uintptr_t> kept;
    const auto frame = graphics::frames_presented();
    for (const auto start : dirty) {
        const auto found = placements.find(start);
        if (found == placements.end() || !found->second.dirty)
            continue;
        if (found->second.direct) {
            found->second.dirty = false;
            continue;
        }
        // uploaded by whoever submits Direct3D 12 work, or when the host is done writing it
        if (found->second.d3d12 || being_written(found->second)) {
            kept.push_back(start);
            continue;
        }
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        if (found->second.resource)
            found->second.resource->GetType(&dim);
        // A texture is taken once a frame at most. A title that streams its world in writes
        // a texture's memory a piece at a time while it goes on drawing (Burnout Paradise's
        // city): taken again at every draw, each texture was read out of its tiling
        // thousands of times, and a frame took seconds. The console's GPU reads the memory
        // whenever it gets to the draw, so nothing can count on a write between two draws
        // of a frame being seen by the second. It stays writable, unwatched, until then.
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            if (found->second.uploaded_frame == frame) {
                kept.push_back(start);
                continue;
            }
            found->second.uploaded_frame = frame;
        }
        // memory the title has let go of: what was in it is all the resource gets
        if (!readable(found->second.start, found->second.end - found->second.start)) {
            release(found->second);
            placements.erase(found);
            continue;
        }
        // watched again before it is read: a write while it is read is not missed, it makes
        // the placement dirty for the next upload
        found->second.dirty = false;
        if (!found->second.chunks.empty()) {
            upload_chunks(context, found->second);
            continue;
        }
        guard(found->second);
        upload(dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? ensure_immediate() : context,
               found->second);
    }
    dirty = std::move(kept);
    if (immediate)
        immediate->Release();
}
} // namespace xv::runtime::modules

namespace xv::runtime::modules {
namespace {
// XGComputeOptimalTileMode(dimension, format, width, height, array size, samples, bind flags,
// misc flags), by its code in the console's xg_x.dll: the tiling the console gives a texture
// whose description does not name one
using OptimalTileMode = UINT(WINAPI *)(UINT, UINT, UINT, UINT, UINT, UINT, UINT, UINT);
constexpr UINT bind_shader_resource = 8;
XgTexture2D xg_desc(const D3D12_RESOURCE_DESC &desc, UINT tile_mode) {
    return {static_cast<UINT>(desc.Width),
            desc.Height,
            desc.MipLevels,
            desc.DepthOrArraySize,
            static_cast<UINT>(desc.Format),
            desc.SampleDesc.Count,
            desc.SampleDesc.Quality,
            0,
            bind_shader_resource,
            0,
            0,
            0,
            0,
            tile_mode,
            0};
}
// The Series console's XG: a computer made from the resource description the title gave
// (XGCreateTextureComputer), whose methods are AddRef, Release, GetResourceLayout,
// GetResourceSizeBytes (3), ..., CopyIntoSubresource (8), CopyFromSubresource (9)
using CreateSeriesComputer = HRESULT(WINAPI *)(const D3D12_RESOURCE_DESC *, void **);
using SeriesCopy = HRESULT(WINAPI *)(void *, void *, UINT, UINT, UINT, const void *, UINT, UINT);
CreateSeriesComputer series_xg() {
    static const auto create = reinterpret_cast<CreateSeriesComputer>(
        detail::system_export("xg_xs.dll", "XGCreateTextureComputer"));
    return create;
}
bool series_copy_out(SeriesCopy copy, void *computer, void *destination, UINT subresource,
                     const void *source, UINT row_pitch, UINT slice_pitch) {
    XV_TRY {
        return SUCCEEDED(
            copy(computer, destination, 0, subresource, 0, source, row_pitch, slice_pitch));
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// the console's XG where the title's system folder has it, the layouts of ours otherwise
void *series_computer(const D3D12_RESOURCE_DESC &layout) {
    void *computer = nullptr;
    const auto create = series_xg();
    if (!create)
        return series_texture_computer(&layout);
    XV_TRY {
        if (!create || FAILED(create(&layout, &computer)))
            computer = nullptr;
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { computer = nullptr; }
    return computer;
}
std::uint64_t series_size(void *computer) {
    XV_TRY {
        return reinterpret_cast<std::uint64_t(WINAPI *)(void *)>(
            (*static_cast<void ***>(computer))[3])(computer);
    }
    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
void series_release(void *computer) {
    reinterpret_cast<ULONG(WINAPI *)(void *)>((*static_cast<void ***>(computer))[1])(computer);
}
bool series_subresources(const Placement &placement, PlacementUpload &upload) {
    const auto &desc = placement.desc;
    auto *const computer = series_computer(placement.layout);
    if (!computer)
        return false;
    const auto copy = reinterpret_cast<SeriesCopy>((*static_cast<void ***>(computer))[9]);
    const UINT mips = std::max<UINT>(desc.MipLevels, 1);
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT slices = volume ? 1 : std::max<UINT>(desc.DepthOrArraySize, 1);
    bool ok = true;
    for (UINT slice = 0; slice < slices && ok; ++slice)
        for (UINT mip = 0; mip < mips && ok; ++mip) {
            const auto pitch = row_bytes(static_cast<UINT>(desc.Width >> mip), desc.Format);
            const auto plane = std::size_t{pitch} * rows(desc.Height >> mip, desc.Format);
            const auto depth = volume ? std::max<UINT>(desc.DepthOrArraySize >> mip, 1) : 1;
            std::vector<std::byte> linear(plane * depth);
            ok = series_copy_out(copy, computer, linear.data(), slice * mips + mip,
                                 reinterpret_cast<const void *>(placement.start), pitch,
                                 static_cast<UINT>(plane));
            upload.subresources.push_back(std::move(linear));
            upload.pitches.push_back(pitch);
        }
    series_release(computer);
    return ok;
}
// what a texture's subresources hold, linear: through xg_x.dll for a tiling, as XG's linear
// layout otherwise
bool linear_subresources(const Placement &placement, PlacementUpload &upload) {
    if (placement.series)
        return series_subresources(placement, upload);
    const auto &desc = placement.desc;
    const UINT mips = std::max<UINT>(desc.MipLevels, 1),
               slices = std::max<UINT>(desc.DepthOrArraySize, 1);
    void *computer = nullptr;
    if (placement.tile_mode > 1 &&
        (FAILED(make_computer(xg_desc(desc, placement.tile_mode), &computer)) || !computer))
        return false;
    const UINT element = format_size(static_cast<std::uint32_t>(desc.Format)).bytes;
    bool ok = true;
    std::size_t offset = 0;
    for (UINT slice = 0; slice < slices && ok; ++slice)
        for (UINT mip = 0; mip < mips && ok; ++mip) {
            const auto pitch = row_bytes(static_cast<UINT>(desc.Width >> mip), desc.Format);
            const auto bytes = std::size_t{pitch} * rows(desc.Height >> mip, desc.Format);
            std::vector<std::byte> linear(bytes);
            if (computer)
                ok = copy_out(computer, linear.data(), mip, slice, mips,
                              reinterpret_cast<const void *>(placement.start), pitch,
                              static_cast<UINT>(bytes), element);
            else
                std::memcpy(linear.data(), reinterpret_cast<const void *>(placement.start + offset),
                            bytes);
            offset += bytes;
            upload.subresources.push_back(std::move(linear));
            upload.pitches.push_back(pitch);
        }
    if (computer)
        reinterpret_cast<ULONG(WINAPI *)(void *)>((*static_cast<void ***>(computer))[1])(computer);
    return ok;
}
// how many bytes of the title's memory a texture takes in its tiling
std::size_t placed_bytes(const D3D12_RESOURCE_DESC &desc, UINT tile_mode) {
    std::size_t linear = 0;
    const UINT mips = std::max<UINT>(desc.MipLevels, 1);
    for (UINT slice = 0; slice < std::max<UINT>(desc.DepthOrArraySize, 1); ++slice)
        for (UINT mip = 0; mip < mips; ++mip)
            linear += std::size_t{row_bytes(static_cast<UINT>(desc.Width >> mip), desc.Format)} *
                      rows(desc.Height >> mip, desc.Format);
    if (tile_mode <= 1)
        return linear;
    // a tiling pads to its tiles: the size XG computes for it, where the console's xg_x.dll
    // is the newer one that says (its first method after Release), the linear one otherwise
    void *computer = nullptr;
    if (FAILED(make_computer(xg_desc(desc, tile_mode), &computer)) || !computer)
        return linear;
    auto *const vtable = *static_cast<void ***>(computer);
    const auto size =
        reinterpret_cast<std::uint64_t(WINAPI *)(void *, UINT, UINT)>(vtable[3])(computer, 0, 0);
    reinterpret_cast<ULONG(WINAPI *)(void *)>(vtable[1])(computer);
    return size ? static_cast<std::size_t>(size) : linear;
}
} // namespace

std::vector<Placement> pending; // placed where there is no memory yet
// XV_D3D_TRACE, read once: placements are made all the time
bool tracing() {
    static const bool on = std::getenv("XV_D3D_TRACE") != nullptr;
    return on;
}
namespace {
UINT optimal_tile_mode(const D3D12_RESOURCE_DESC &desc) {
    static const auto optimal = reinterpret_cast<OptimalTileMode>(
        detail::system_export("xg_x.dll", "XGComputeOptimalTileMode"));
    return optimal ? optimal(3, static_cast<UINT>(desc.Format), static_cast<UINT>(desc.Width),
                             desc.Height, desc.DepthOrArraySize, desc.SampleDesc.Count,
                             bind_shader_resource, 0)
                   : 0;
}
} // namespace
std::size_t d3d12_placement_bytes(const D3D12_RESOURCE_DESC &desc) {
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1)
        return 0;
    return placed_bytes(desc, optimal_tile_mode(desc));
}
void track_placement(ID3D12Resource *resource, const void *address,
                     const D3D12_RESOURCE_DESC *layout, DXGI_FORMAT format, bool filled) {
    if (!resource || !address)
        return;
    auto desc = resource->GetDesc();
    // the texels are laid out in the title's memory as its format has them
    if (format != DXGI_FORMAT_UNKNOWN)
        desc.Format = format;
    // a Series title: the console's XG says how the texture lies in its memory, the one of
    // ours where the title's system folder has none (for a layout that names a swizzle mode)
    void *const own = layout && !series_xg() ? series_texture_computer(layout) : nullptr;
    if (own)
        series_release(own);
    if (layout && (series_xg() || own) && desc.SampleDesc.Count == 1 &&
        (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
         desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        auto *const computer = series_computer(*layout);
        const auto bytes = computer ? static_cast<std::size_t>(series_size(computer)) : 0;
        if (computer)
            series_release(computer);
        const auto start = reinterpret_cast<std::uintptr_t>(address);
        if (static std::atomic<int> shown{0}; tracing() && shown++ < 5)
            std::fprintf(stderr, "[Runtime] placement texture at %llx, layout 0x%x, %zu bytes%s\n",
                         static_cast<unsigned long long>(start), layout->Layout, bytes,
                         bytes && readable(start, bytes) ? "" : ", not readable");
        if (!bytes)
            return;
        const std::lock_guard lock(mutex);
        // a texture placed where one waited is in its place
        std::erase_if(pending, [&](Placement &waiting) {
            if (waiting.start != start)
                return false;
            release(waiting);
            return true;
        });
        // memory the title has not committed yet: looked at again whenever work is
        // submitted, and followed from when it is there
        if (!readable(start, bytes)) {
            resource->AddRef();
            Placement waiting{nullptr, start, start + bytes, true, 0, 0};
            waiting.d3d12 = resource;
            waiting.desc = desc;
            waiting.series = true;
            waiting.layout = *layout;
            pending.push_back(waiting);
            return;
        }
        if (!handler)
            handler = AddVectoredExceptionHandler(1, &written);
        if (const auto old = placements.find(start); old != placements.end()) {
            protect(old->second, PAGE_READWRITE);
            release(old->second);
            placements.erase(old);
        }
        resource->AddRef();
        largest = std::max<std::uintptr_t>(largest, bytes);
        auto &placement = placements[start] = {nullptr, start, start + bytes, filled, 0, 0};
        placement.d3d12 = resource;
        placement.desc = desc;
        placement.series = true;
        placement.layout = *layout;
        if (filled)
            dirty.push_back(start);
        guard(placement);
        return;
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1)
        return;
    const UINT tile_mode = optimal_tile_mode(desc);
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    const auto bytes = placed_bytes(desc, tile_mode);
    if (static std::atomic<int> shown{0}; tracing() && shown++ < 5)
        std::fprintf(stderr, "[Runtime] placement texture at %llx, tile mode %u, %zu bytes%s\n",
                     static_cast<unsigned long long>(start), tile_mode, bytes,
                     readable(start, bytes) ? "" : ", not all readable");
    if (!readable(start, bytes))
        return;
    const std::lock_guard lock(mutex);
    if (!handler)
        handler = AddVectoredExceptionHandler(1, &written);
    if (const auto old = placements.find(start); old != placements.end()) {
        protect(old->second, PAGE_READWRITE);
        release(old->second);
        placements.erase(old);
    }
    resource->AddRef();
    largest = std::max<std::uintptr_t>(largest, bytes);
    auto &placement = placements[start] = {nullptr, start, start + bytes, filled, tile_mode, 0};
    placement.d3d12 = resource;
    placement.desc = desc;
    if (filled)
        dirty.push_back(start);
    guard(placement);
}

namespace {
// A Direct3D 12 placement whose resource nothing but this has a reference to, and whose memory
// is gone or another placement's: the title has let go of it, and keeping it would keep the
// host's memory for it for as long as the title runs. While its memory is there, a view the
// title made of it may still be read, which on the console is of the memory.
bool let_go_of(const Placement &placement, bool taken) {
    if (!placement.d3d12)
        return false;
    placement.d3d12->AddRef();
    return placement.d3d12->Release() == 1 &&
           (taken || !readable(placement.start, placement.end - placement.start));
}
} // namespace

// The placements to upload are taken under the lock, and read out of their tiling after it,
// side by side: that takes long for many large textures, and the threads that write the title's
// memory (a title's storage queues) would all wait on it meanwhile.
std::vector<Placement> take_d3d12_placements();
std::vector<PlacementUpload> take_d3d12_uploads() {
    std::vector<PlacementUpload> uploads;
    auto taken = take_d3d12_placements();
    std::vector<PlacementUpload> read(taken.size());
    std::vector<char> ok(taken.size());
    std::vector<std::size_t> order(taken.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::for_each(std::execution::par, order.begin(), order.end(), [&](std::size_t n) {
        read[n] = {taken[n].d3d12, {}, {}, taken[n].desc.Format};
        ok[n] = linear_subresources(taken[n], read[n]);
    });
    for (std::size_t n = 0; n < read.size(); ++n)
        if (ok[n])
            uploads.push_back(std::move(read[n]));
        else
            taken[n].d3d12->Release();
    return uploads;
}
std::vector<Placement> take_d3d12_placements() {
    std::vector<Placement> uploads;
    const std::lock_guard lock(mutex);
    // every so many submissions, the placements the title has let go of
    if (static unsigned submissions = 0; ++submissions % 64 == 0) {
        std::uintptr_t before = 0; // the end of those before
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> freed;
        for (auto at = placements.begin(); at != placements.end();) {
            const auto next = std::next(at);
            const bool taken = before > at->second.start ||
                               (next != placements.end() && next->first < at->second.end);
            before = std::max(before, at->second.end);
            if (!let_go_of(at->second, taken)) {
                at = next;
                continue;
            }
            protect(at->second, PAGE_READWRITE);
            if (taken)
                freed.emplace_back(at->second.start, at->second.end);
            release(at->second);
            at = placements.erase(at);
        }
        // memory another placement has is guarded again for it, unless written since
        for (const auto &[first, last] : freed)
            for (auto at = placements.lower_bound(last); at != placements.begin();) {
                auto &placement = (--at)->second;
                if (placement.start + largest < first)
                    break;
                if (placement.end > first && !placement.dirty)
                    guard(placement);
            }
        std::erase_if(pending, [](Placement &waiting) {
            if (!let_go_of(waiting, false))
                return false;
            release(waiting);
            return true;
        });
    }
    // Those waiting for memory are looked at again where the title has mapped some since, and
    // once when they are new: there are thousands, and a look at memory is a call to the host.
    auto mapped = take_newly_mapped();
    std::sort(mapped.begin(), mapped.end());
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> merged;
    for (const auto &range : mapped)
        if (!merged.empty() && range.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, range.second);
        else
            merged.push_back(range);
    const auto touched = [&](const Placement &waiting) {
        const auto after = std::upper_bound(merged.begin(), merged.end(),
                                            std::pair{waiting.start, ~std::uintptr_t{0}});
        return (after != merged.begin() && std::prev(after)->second > waiting.start) ||
               (after != merged.end() && after->first < waiting.end);
    };
    std::erase_if(pending, [&](Placement &waiting) {
        const bool look = !waiting.looked || touched(waiting);
        waiting.looked = true;
        if (!look || !readable(waiting.start, waiting.end - waiting.start))
            return false;
        if (!handler)
            handler = AddVectoredExceptionHandler(1, &written);
        if (const auto old = placements.find(waiting.start); old != placements.end()) {
            protect(old->second, PAGE_READWRITE);
            release(old->second);
            placements.erase(old);
        }
        largest = std::max<std::uintptr_t>(largest, waiting.end - waiting.start);
        placements[waiting.start] = waiting;
        dirty.push_back(waiting.start);
        return true;
    });
    std::vector<std::uintptr_t> kept;
    for (const auto start : dirty) {
        const auto found = placements.find(start);
        if (found == placements.end() || !found->second.dirty)
            continue;
        auto &placement = found->second;
        // One uploaded a moment ago waits a little: the title's storage queues write a texture
        // a piece at a time over several submissions, and each upload is of all of it.
        // What the title writes itself (a video's frames) is not held back.
        constexpr std::uint64_t again_after = 250; // ms
        if (!placement.d3d12 || being_written(placement) ||
            (placement.streamed && placement.uploads &&
             GetTickCount64() - placement.uploaded_at < again_after)) {
            kept.push_back(start);
            continue;
        }
        // memory whose pages the title has unmapped: a texture of a heap it maps pages into
        // waits for them again, one of memory it has let go of is done with
        if (!readable(placement.start, placement.end - placement.start)) {
            // what is still mapped of it is the title's to write again: nothing here would
            // take a fault on its guard any more
            if (placement.guarded)
                protect(placement, PAGE_READWRITE);
            if (placement.series)
                pending.push_back(placement);
            else
                release(placement);
            placements.erase(found);
            continue;
        }
        // watched again before it is read: a write while it is read is not missed, it makes
        // the placement dirty for the next upload
        placement.dirty = false;
        guard(placement);
        ++placement.uploads;
        placement.uploaded_at = GetTickCount64();
        placement.d3d12->AddRef();
        uploads.push_back(placement);
    }
    dirty = std::move(kept);
    return uploads;
}
void forget_placements() {
    const std::lock_guard lock(mutex);
    for (auto &[start, placement] : placements) {
        protect(placement, PAGE_READWRITE);
        release(placement);
    }
    placements.clear();
    for (auto &waiting : pending)
        release(waiting);
    pending.clear();
    dirty.clear();
    largest = 0;
    if (handler)
        RemoveVectoredExceptionHandler(handler);
    handler = nullptr;
}
} // namespace xv::runtime::modules
