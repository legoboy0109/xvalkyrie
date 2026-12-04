#include "runtime/common/runtime.hpp"
#include "runtime/libs/xmem/xmem.hpp"
#include "runtime/libs/xmem/xmem_placement.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>
#include <windows.h>

#include <psapi.h> // after windows.h

// Physical pages: a 16 GiB section mapped in 64 KiB views over placeholders.
namespace xv::runtime::modules {
namespace {
constexpr DWORD mem_large_pages = 0x20000000;
constexpr DWORD mem_4mb_pages = 0x80000000;
constexpr DWORD page_sizes = mem_large_pages | mem_4mb_pages;
constexpr std::uintptr_t page = 1 << 16;
constexpr std::uint64_t physical_size = 16ull << 30;
// A title is told of a page by the number of its first 4 KiB frame, as the console does: one
// keeps such numbers without their low four bits (shifted left by 4 before
// XMemMapPhysicalPagesScatter).
constexpr ULONG_PTR frames = page >> 12;
constexpr DWORD allocation_types =
    MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN | MEM_WRITE_WATCH | MEM_RESET_UNDO;
constexpr DWORD protections = 0xff | PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE;
DWORD host_protect(DWORD protect, DWORD type = MEM_COMMIT) {
    DWORD masked = protect & protections;
    if ((masked & 0xff) == 0)
        masked |= (type == MEM_RESERVE) ? PAGE_NOACCESS : PAGE_READWRITE;
    return masked;
}

struct Mapping {
    ULONG_PTR page;
    bool owned; // taken by a plain commit
};
// large or 4 MiB pages: one placeholder per 64 KiB
struct DedicatedSection {
    HANDLE handle = nullptr;
    std::uint64_t size = 0;
    std::uint64_t id = 0;
    std::size_t live_pages = 0;
    bool unmapped_any = false;
    std::multimap<std::uint64_t, std::uintptr_t> mapped_at; // offset -> va
};
struct PromotedPage {
    std::uintptr_t section_base = 0;
    std::uint64_t offset = 0;
};
struct Reservation {
    std::uintptr_t size = 0;
    std::map<std::uintptr_t, std::uintptr_t> placeholders; // start -> bytes
    std::map<std::uintptr_t, std::uintptr_t> os_views;     // start -> bytes
    std::map<std::uintptr_t, Mapping> views;
    std::map<std::uintptr_t, PromotedPage> promoted;
    std::map<std::uintptr_t, std::pair<std::uintptr_t, DWORD>> lazy_commits;
};
struct Physical {
    std::mutex mutex;
    HANDLE section =
        CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_READ | FILE_MAP_WRITE,
                           PAGE_READWRITE, SEC_RESERVE, physical_size, nullptr, nullptr, 0);
    std::uint64_t next_id = 1;
    // the first page is never given out: its number, 0, is none to a title
    std::vector<bool> used = [] {
        std::vector<bool> taken(physical_size / page);
        taken[0] = true;
        return taken;
    }();
    std::vector<bool> dirty = std::vector<bool>(physical_size / page);
    std::uintptr_t next_free = 1;
    std::map<std::uintptr_t, Reservation> reservations;
    std::map<std::uintptr_t, DedicatedSection> dedicated;
    // XV_MEM_CHECK: where each page is mapped, to tell of one that is at two addresses or
    // is given back while it is still mapped
    bool check = std::getenv("XV_MEM_CHECK");
    std::multimap<ULONG_PTR, std::uintptr_t> where;
    int told = 0;
    std::multimap<ULONG_PTR, std::uintptr_t> mapped_at; // where each page is mapped
    std::uint8_t *view = nullptr; // the whole section, made when the host first needs it
};
std::mutex release_mutex;
std::vector<std::function<void(std::uint64_t)>> release_callbacks;
void notify_released(const std::vector<std::uint64_t> &ids) {
    if (ids.empty())
        return;
    std::vector<std::function<void(std::uint64_t)>> copy;
    {
        const std::lock_guard lock(release_mutex);
        copy = release_callbacks;
    }
    for (const auto id : ids)
        for (const auto &cb : copy)
            cb(id);
}
Physical &physical() {
    static Physical state;
    return state;
}
Reservation *reservation_at(Physical &state, std::uintptr_t address, std::uintptr_t *base) {
    auto entry = state.reservations.upper_bound(address);
    if (entry == state.reservations.begin())
        return nullptr;
    --entry;
    if (address - entry->first >= entry->second.size)
        return nullptr;
    *base = entry->first;
    return &entry->second;
}
bool take_pages(Physical &state, std::uintptr_t count, std::uintptr_t run, ULONG_PTR *pages) {
    if (!count)
        return true;
    std::uintptr_t taken = 0;
    const auto total = state.used.size();
    const auto start_hint = std::clamp<std::uintptr_t>(state.next_free, 1, total);
    for (int pass = 0; pass < 2 && taken < count; ++pass) {
        std::uintptr_t i = pass == 0 ? start_hint : 1;
        const std::uintptr_t limit =
            pass == 0 ? total : std::min<std::uintptr_t>(total, start_hint + run - 1);
        while (i + run <= limit && taken < count) {
            std::uintptr_t free = 0;
            while (free < run && !state.used[i + free])
                ++free;
            if (free < run) {
                i += free + 1;
                continue;
            }
            for (std::uintptr_t j = 0; j < run; ++j) {
                state.used[i + j] = true;
                pages[taken++] = i + j;
            }
            i += run;
            state.next_free = i < total ? i : 1;
        }
    }
    if (taken == count)
        return true;
    for (std::uintptr_t j = 0; j < taken; ++j) {
        state.used[pages[j]] = false;
        state.next_free = std::min<std::uintptr_t>(state.next_free, pages[j]);
    }
    return false;
}
// the page a title names by the number of its first frame, where there is one
bool page_of(const Physical &state, ULONG_PTR frame, ULONG_PTR *number) {
    *number = frame / frames;
    return *number < state.used.size();
}
void discard_unmapped_view_span(Physical &state, ULONG_PTR first, std::size_t count) {
    if (!count || !state.view)
        return;
    const auto err = GetLastError();
    DiscardVirtualMemory(state.view + first * page, count * page);
    SetLastError(err);
}
void release_pages(Physical &state, const ULONG_PTR *numbers, std::size_t count) {
    ULONG_PTR discard_start = 0;
    std::size_t discard_len = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto number = numbers[i];
        if (state.check && state.where.contains(number) && state.told++ < 200) {
            std::fprintf(stderr, "[Memory] page %llu is given back while mapped at %llx%c",
                         static_cast<unsigned long long>(number),
                         static_cast<unsigned long long>(state.where.find(number)->second), 10);
            std::fflush(stderr);
        }
        if (!state.mapped_at.contains(number) && state.view) {
            if (discard_len && number == discard_start + discard_len) {
                ++discard_len;
            } else {
                discard_unmapped_view_span(state, discard_start, discard_len);
                discard_start = number;
                discard_len = 1;
            }
        } else {
            discard_unmapped_view_span(state, discard_start, discard_len);
            discard_len = 0;
        }
        state.used[number] = false;
        state.dirty[number] = true;
        state.next_free = std::min<std::uintptr_t>(state.next_free, number);
    }
    discard_unmapped_view_span(state, discard_start, discard_len);
}
void release_page(Physical &state, ULONG_PTR number) { release_pages(state, &number, 1); }

std::atomic<int> promoting_count{0};
std::once_flag promote_veh_installed;
LONG WINAPI promoted_fault_handler(EXCEPTION_POINTERS *info);
void ensure_remap_veh() {
    std::call_once(promote_veh_installed,
                   [] { AddVectoredExceptionHandler(1, promoted_fault_handler); });
}

struct SavedProtection {
    std::uintptr_t address;
    std::size_t bytes;
    DWORD protect;
};
std::vector<SavedProtection> query_non_rw_protections(std::uintptr_t start, std::uintptr_t end) {
    std::vector<SavedProtection> saved;
    for (auto cur = start; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void *>(cur), &mbi, sizeof mbi))
            break;
        const auto reg_end =
            std::min(end, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
        if (mbi.State == MEM_COMMIT &&
            ((mbi.Protect & 0xff) != PAGE_READWRITE || (mbi.Protect & PAGE_GUARD))) {
            if (!saved.empty() && saved.back().address + saved.back().bytes == cur &&
                saved.back().protect == mbi.Protect)
                saved.back().bytes += reg_end - cur;
            else
                saved.push_back({cur, reg_end - cur, mbi.Protect});
        }
        cur = reg_end > cur ? reg_end : cur + 4096;
    }
    return saved;
}
void restore_protections(const std::vector<SavedProtection> &saved, std::uintptr_t clip_start,
                         std::uintptr_t clip_end) {
    for (const auto &s : saved) {
        const auto from = std::max(s.address, clip_start);
        const auto to = std::min(s.address + s.bytes, clip_end);
        if (from < to) {
            DWORD prev = 0;
            VirtualProtect(reinterpret_cast<void *>(from), to - from, s.protect, &prev);
        }
    }
}
bool protect_committed_span(std::uintptr_t start, std::uintptr_t end, DWORD protection,
                            DWORD *first_previous = nullptr) {
    bool set_first = false;
    std::uintptr_t span_start = 0, span_end = 0;
    void *span_alloc = nullptr;
    bool span_differs = false;
    const auto flush = [&]() -> bool {
        if (!span_start)
            return true;
        if (!span_differs) {
            if (first_previous && !set_first) {
                *first_previous = protection;
                set_first = true;
            }
            span_start = span_end = 0;
            span_alloc = nullptr;
            return true;
        }
        DWORD prev = 0;
        const bool ok = VirtualProtect(reinterpret_cast<void *>(span_start), span_end - span_start,
                                       protection, &prev) != 0;
        if (first_previous && !set_first) {
            *first_previous = prev;
            set_first = true;
        }
        span_start = span_end = 0;
        span_alloc = nullptr;
        span_differs = false;
        return ok;
    };
    for (auto at = start; at < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info)) {
            flush();
            return false;
        }
        const auto reg_end =
            std::min(end, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
        if (info.State != MEM_COMMIT) {
            if (!flush())
                return false;
            at = reg_end > at ? reg_end : at + 4096;
            continue;
        }
        if (span_start && info.AllocationBase == span_alloc && span_end == at) {
            span_end = reg_end;
        } else {
            if (!flush())
                return false;
            span_start = at;
            span_end = reg_end;
            span_alloc = info.AllocationBase;
        }
        if (info.Protect != protection)
            span_differs = true;
        at = reg_end > at ? reg_end : at + 4096;
    }
    return flush();
}

bool prepare_placeholder(Reservation &reservation, std::uintptr_t target, std::uintptr_t bytes) {
    auto first_it = reservation.placeholders.upper_bound(target);
    if (first_it == reservation.placeholders.begin())
        return false;
    --first_it;
    if (target < first_it->first || first_it->first + first_it->second <= target)
        return false;
    const auto p_start = first_it->first;
    auto last_it = first_it;
    auto p_end = first_it->first + first_it->second;
    std::size_t piece_count = 1;
    while (p_end < target + bytes) {
        const auto next_it = std::next(last_it);
        if (next_it == reservation.placeholders.end() || next_it->first != p_end)
            return false;
        last_it = next_it;
        p_end += last_it->second;
        ++piece_count;
    }
    if (piece_count > 1) {
        if (!VirtualFree(reinterpret_cast<void *>(p_start), p_end - p_start,
                         MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
            return false;
        reservation.placeholders.erase(first_it, std::next(last_it));
        reservation.placeholders[p_start] = p_end - p_start;
    }
    if (p_start == target && p_end == target + bytes)
        return true;
    if (!VirtualFree(reinterpret_cast<void *>(target), bytes,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        return false;
    reservation.placeholders.erase(p_start);
    if (p_start < target)
        reservation.placeholders[p_start] = target - p_start;
    reservation.placeholders[target] = bytes;
    if (target + bytes < p_end)
        reservation.placeholders[target + bytes] = p_end - (target + bytes);
    return true;
}

bool remap_subview(Physical &state, Reservation &reservation, std::uintptr_t sub_start,
                   std::uintptr_t sub_end, const std::vector<SavedProtection> &saved) {
    const auto sub_bytes = sub_end - sub_start;
    if (!prepare_placeholder(reservation, sub_start, sub_bytes))
        return false;
    HANDLE handle = state.section;
    ULONG64 file_offset = 0;
    bool commit_needed = false;
    if (const auto prom = reservation.promoted.find(sub_start);
        prom != reservation.promoted.end()) {
        const auto ded = state.dedicated.find(prom->second.section_base);
        if (ded == state.dedicated.end())
            return false;
        handle = ded->second.handle;
        file_offset = prom->second.offset;
    } else {
        const auto v = reservation.views.find(sub_start);
        if (v == reservation.views.end())
            return false;
        file_offset = static_cast<ULONG64>(v->second.page) * page;
        commit_needed = true;
    }
    auto *const at = reinterpret_cast<void *>(sub_start);
    if (!MapViewOfFile3(handle, nullptr, at, file_offset, sub_bytes, MEM_REPLACE_PLACEHOLDER,
                        PAGE_READWRITE, nullptr, 0))
        return false;
    reservation.placeholders.erase(sub_start);
    reservation.os_views[sub_start] = sub_bytes;
    if (commit_needed)
        VirtualAlloc(at, sub_bytes, MEM_COMMIT, PAGE_READWRITE);
    restore_protections(saved, sub_start, sub_end);
    return true;
}

void unmap_range(Physical &state, Reservation &reservation, std::uintptr_t range_start,
                 std::uintptr_t range_end, std::vector<std::uint64_t> *released = nullptr) {
    if (range_start >= range_end)
        return;
    auto os_it = reservation.os_views.upper_bound(range_start);
    if (os_it != reservation.os_views.begin())
        --os_it;
    while (os_it != reservation.os_views.end() && os_it->first < range_end) {
        const auto v_start = os_it->first;
        const auto v_size = os_it->second;
        const auto v_end = v_start + v_size;
        if (v_end <= range_start) {
            ++os_it;
            continue;
        }
        const auto next_os = std::next(os_it);
        if (v_start >= range_start && v_end <= range_end) {
            UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<void *>(v_start),
                             MEM_PRESERVE_PLACEHOLDER);
            reservation.os_views.erase(os_it);
            reservation.placeholders[v_start] = v_size;
        } else {
            ensure_remap_veh();
            const auto u_start = std::max(v_start, range_start);
            const auto u_end = std::min(v_end, range_end);
            std::vector<SavedProtection> saved;
            if (v_start < u_start) {
                auto left = query_non_rw_protections(v_start, u_start);
                saved.insert(saved.end(), left.begin(), left.end());
            }
            if (u_end < v_end) {
                auto right = query_non_rw_protections(u_end, v_end);
                saved.insert(saved.end(), right.begin(), right.end());
            }
            promoting_count.fetch_add(1, std::memory_order_release);
            UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<void *>(v_start),
                             MEM_PRESERVE_PLACEHOLDER);
            reservation.os_views.erase(os_it);
            reservation.placeholders[v_start] = v_size;
            if (v_start < u_start)
                remap_subview(state, reservation, v_start, u_start, saved);
            if (u_end < v_end)
                remap_subview(state, reservation, u_end, v_end, saved);
            promoting_count.fetch_sub(1, std::memory_order_release);
        }
        os_it = next_os;
    }
    for (auto prom = reservation.promoted.lower_bound(range_start);
         prom != reservation.promoted.end() && prom->first < range_end;) {
        const auto va = prom->first;
        const auto info = prom->second;
        if (const auto d = state.dedicated.find(info.section_base); d != state.dedicated.end()) {
            d->second.unmapped_any = true;
            for (auto [at, stop] = d->second.mapped_at.equal_range(info.offset); at != stop; ++at) {
                if (at->second == va) {
                    d->second.mapped_at.erase(at);
                    break;
                }
            }
            if (d->second.live_pages > 0 && --d->second.live_pages == 0) {
                if (released)
                    released->push_back(d->second.id);
                CloseHandle(d->second.handle);
                state.dedicated.erase(d);
            }
        }
        prom = reservation.promoted.erase(prom);
    }
    std::vector<ULONG_PTR> to_release;
    for (auto view = reservation.views.lower_bound(range_start);
         view != reservation.views.end() && view->first < range_end;) {
        const auto address = view->first;
        const auto page_num = view->second.page;
        const bool owned = view->second.owned;
        for (auto [at, stop] = state.mapped_at.equal_range(page_num); at != stop; ++at) {
            if (at->second == address) {
                state.mapped_at.erase(at);
                break;
            }
        }
        if (state.check) {
            const auto [first, last] = state.where.equal_range(page_num);
            for (auto entry = first; entry != last; ++entry) {
                if (entry->second == address) {
                    state.where.erase(entry);
                    break;
                }
            }
        }
        if (owned)
            to_release.push_back(page_num);
        view = reservation.views.erase(view);
    }
    if (!to_release.empty())
        release_pages(state, to_release.data(), to_release.size());
}

void unmap(Physical &state, Reservation &reservation, std::uintptr_t address,
           std::vector<std::uint64_t> *released = nullptr) {
    unmap_range(state, reservation, address, address + page, released);
}

// the title's memory mapped or committed since take_newly_mapped, a page's run at a time
std::mutex newly_mutex;
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> newly;
void note_mapped(std::uintptr_t start, std::uintptr_t end) {
    const std::lock_guard lock(newly_mutex);
    if (!newly.empty() && newly.back().second == start)
        newly.back().second = end;
    else
        newly.emplace_back(start, end);
    // one that nothing takes is kept as all it spans
    if (newly.size() > 65536) {
        std::uintptr_t first = ~std::uintptr_t{0}, last = 0;
        for (const auto &[from, to] : newly)
            first = std::min(first, from), last = std::max(last, to);
        newly.assign(1, {first, last});
    }
}

void erase_lazy_range(Reservation &res, std::uintptr_t r0, std::uintptr_t r1) {
    if (r0 >= r1 || res.lazy_commits.empty())
        return;
    auto it = res.lazy_commits.upper_bound(r0);
    if (it != res.lazy_commits.begin())
        --it;
    while (it != res.lazy_commits.end() && it->first < r1) {
        const auto s = it->first, e = it->second.first;
        const auto prot = it->second.second;
        auto next = std::next(it);
        if (e > r0) {
            res.lazy_commits.erase(it);
            if (s < r0)
                res.lazy_commits[s] = {r0, prot};
            if (e > r1)
                res.lazy_commits[r1] = {e, prot};
        }
        it = next;
    }
}

bool map_run(Physical &state, Reservation &reservation, std::uintptr_t address,
             ULONG_PTR first_number, std::size_t count, DWORD protect, bool owned,
             std::vector<std::uint64_t> *released = nullptr) {
    if (!count)
        return true;
    const auto run_bytes = count * page;
    erase_lazy_range(reservation, address, address + run_bytes);
    unmap_range(state, reservation, address, address + run_bytes, released);
    if (!prepare_placeholder(reservation, address, run_bytes))
        return false;
    auto *const at = reinterpret_cast<void *>(address);
    if (!MapViewOfFile3(state.section, nullptr, at, static_cast<ULONG64>(first_number) * page,
                        run_bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0))
        return false;
    if (!VirtualAlloc(at, run_bytes, MEM_COMMIT, PAGE_READWRITE)) {
        UnmapViewOfFile2(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER);
        return false;
    }
    reservation.placeholders.erase(address);
    reservation.os_views[address] = run_bytes;
    if (owned) {
        std::size_t zero_start = 0, zero_len = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (state.dirty[first_number + i]) {
                if (!zero_len)
                    zero_start = i;
                ++zero_len;
                state.dirty[first_number + i] = false;
            } else if (zero_len) {
                std::memset(reinterpret_cast<void *>(address + zero_start * page), 0,
                            zero_len * page);
                zero_len = 0;
            }
        }
        if (zero_len)
            std::memset(reinterpret_cast<void *>(address + zero_start * page), 0, zero_len * page);
    }
    DWORD previous = 0;
    const auto host_prot = host_protect(protect);
    if (host_prot != PAGE_READWRITE)
        VirtualProtect(at, run_bytes, host_prot, &previous);
    for (std::size_t i = 0; i < count; ++i) {
        const auto va = address + i * page;
        const auto number = first_number + i;
        reservation.views[va] = {number, owned};
        if (state.check) {
            if (state.where.contains(number) && state.told++ < 200) {
                std::fprintf(stderr, "[Memory] page %llu is mapped at %llx while it is at %llx%c",
                             static_cast<unsigned long long>(number),
                             static_cast<unsigned long long>(va),
                             static_cast<unsigned long long>(state.where.find(number)->second), 10);
                std::fflush(stderr);
            }
            state.where.emplace(number, va);
        }
        state.mapped_at.emplace(number, va);
    }
    note_mapped(address, address + run_bytes);
    return true;
}

bool map(Physical &state, Reservation &reservation, std::uintptr_t address, ULONG_PTR number,
         DWORD protect, bool owned, std::vector<std::uint64_t> *released = nullptr) {
    return map_run(state, reservation, address, number, 1, protect, owned, released);
}

// The console's addresses have 40 bits, and a title may count on it: its GPU takes no more (a
// library of the console's turns down an acceleration structure above them). What a title is
// given where it names no address is below 1 TiB, as there.
MEM_ADDRESS_REQUIREMENTS console_range(const void *address, std::uintptr_t alignment = 0) {
    MEM_ADDRESS_REQUIREMENTS requirements{};
    if (!address) {
        requirements.Alignment = alignment;
        requirements.HighestEndingAddress = reinterpret_cast<void *>((1ull << 40) - 1);
    }
    return requirements;
}
void *reserve(void *address, std::uintptr_t size, DWORD type) {
    auto &state = physical();
    size = (size + page - 1) & ~(page - 1);
    auto requirements = console_range(address, type & mem_4mb_pages ? 4u << 20 : 0);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    // over a placeholder the title made and split itself, the placeholder is the reservation
    auto *const base =
        type & MEM_REPLACE_PLACEHOLDER
            ? address
            : VirtualAlloc2(GetCurrentProcess(), address, size,
                            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &parameter, 1);
    if (!base)
        return nullptr;
    const auto start = reinterpret_cast<std::uintptr_t>(base);
    Reservation made{size};
    if (type & MEM_REPLACE_PLACEHOLDER) {
        for (auto at = start; at < start + size;) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info) ||
                info.State != MEM_RESERVE)
                return nullptr;
            const auto piece_end = std::min(
                start + size, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
            made.placeholders[at] = piece_end - at;
            at = piece_end;
        }
    } else {
        made.placeholders[start] = size;
    }
    const std::lock_guard lock(state.mutex);
    state.reservations[start] = std::move(made);
    return base;
}
// memory the title asked for and is not given, the first few times: a title that does not
// get it often stops at a check of its own far from the call
void tell_short(const char *what, std::uintptr_t bytes) {
    if (static std::atomic<int> told{0}; told++ < 8) {
        const auto error = GetLastError();
        std::fprintf(stderr, "[Runtime] %s of %llu bytes failed: %lu\n", what,
                     static_cast<unsigned long long>(bytes), error);
        std::fflush(stderr);
        SetLastError(error);
    }
}
bool commit(std::uintptr_t address, std::uintptr_t size, DWORD protect) {
    auto &state = physical();
    std::vector<std::uint64_t> released;
    bool ok = true;
    {
        const std::lock_guard lock(state.mutex);
        std::uintptr_t base = 0;
        auto *const reservation = reservation_at(state, address, &base);
        if (!reservation)
            return false;
        const auto first_va = address & ~(page - 1);
        const auto end =
            ((std::min(address + size, base + reservation->size) + page - 1) & ~(page - 1));
        const auto host_prot = host_protect(protect);
        for (auto at = first_va; at < end;) {
            const bool mapped =
                reservation->views.contains(at) || reservation->promoted.contains(at);
            auto run_end = at + page;
            while (run_end < end && (reservation->views.contains(run_end) ||
                                     reservation->promoted.contains(run_end)) == mapped)
                run_end += page;
            if (mapped) {
                protect_committed_span(at, run_end, host_prot);
                note_mapped(at, run_end);
                at = run_end;
                continue;
            }
            const auto run_count = static_cast<std::size_t>((run_end - at) / page);
            std::vector<ULONG_PTR> numbers(run_count);
            if (!take_pages(state, run_count, 1, numbers.data())) {
                tell_short("a commit of physical pages", size);
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                ok = false;
                break;
            }
            for (std::size_t idx = 0; idx < run_count;) {
                std::size_t sub = 1;
                while (idx + sub < run_count && numbers[idx + sub] == numbers[idx] + sub)
                    ++sub;
                if (!map_run(state, *reservation, at + idx * page, numbers[idx], sub, protect, true,
                             &released)) {
                    release_pages(state, numbers.data() + idx, run_count - idx);
                    tell_short("a commit of physical pages", size);
                    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                    ok = false;
                    break;
                }
                idx += sub;
            }
            if (!ok)
                break;
            at = run_end;
        }
    }
    notify_released(released);
    return ok;
}

bool commit(std::uintptr_t address, std::uintptr_t size, DWORD protect);

struct PrivateDemandArena {
    std::uintptr_t end = 0;
    DWORD host_prot = PAGE_READWRITE;
};
std::mutex private_arena_mutex;
std::map<std::uintptr_t, PrivateDemandArena> private_arenas;

bool demand_commit_at(std::uintptr_t start, std::size_t bytes, bool from_fault = false) {
    if (!bytes)
        return false;
    static std::mutex mat_mutex;
    const std::lock_guard mat_lock(mat_mutex);
    constexpr std::uintptr_t chunk = 2ull << 20;
    bool any = false;
    {
        const std::lock_guard lock(private_arena_mutex);
        auto it = private_arenas.upper_bound(start);
        if (it != private_arenas.begin())
            --it;
        while (it != private_arenas.end() && it->first < start + bytes) {
            const auto abase = it->first, aend = it->second.end;
            const auto prot = it->second.host_prot;
            ++it;
            if (aend <= start)
                continue;
            const auto c0 =
                std::max(abase, abase + ((std::max(start, abase) - abase) & ~(chunk - 1)));
            const auto c1 = std::min(
                aend, ((std::min(start + bytes, aend) - abase + chunk - 1) & ~(chunk - 1)) + abase);
            if (c1 > c0 && VirtualAlloc(reinterpret_cast<void *>(c0), c1 - c0, MEM_COMMIT, prot)) {
                note_mapped(c0, c1);
                any = true;
            }
        }
    }
    struct Span {
        std::uintptr_t s, e;
        DWORD prot;
    };
    std::vector<Span> todo;
    bool already_committed = false;
    {
        auto &state = physical();
        const std::lock_guard lock(state.mutex);
        const auto q0 = start & ~(page - 1);
        const auto q1 = (start + bytes + page - 1) & ~(page - 1);
        if (from_fault) {
            std::uintptr_t base = 0;
            if (auto *const res = reservation_at(state, q0, &base))
                if (res->views.contains(q0) || res->promoted.contains(q0))
                    already_committed = true;
        }
        for (auto cur = q0; cur < q1;) {
            std::uintptr_t base = 0;
            auto *const res = reservation_at(state, cur, &base);
            if (!res || res->lazy_commits.empty()) {
                cur += page;
                continue;
            }
            auto it = res->lazy_commits.upper_bound(cur);
            if (it != res->lazy_commits.begin() && std::prev(it)->second.first > cur)
                --it;
            if (it == res->lazy_commits.end() || it->first >= q1)
                break;
            if (it->first > cur) {
                cur = it->first;
                continue;
            }
            const auto ls = it->first, le = it->second.first;
            const auto prot = it->second.second;
            const auto cs = std::max(ls, base + ((cur - base) & ~(chunk - 1)));
            const auto ce = std::min(le, std::max(cs + chunk, std::min(le, q1)));
            erase_lazy_range(*res, cs, ce);
            todo.push_back({cs, ce, prot});
            cur = ce;
        }
    }
    for (const auto &sp : todo)
        any |= commit(sp.s, sp.e - sp.s, sp.prot);
    if (!any && from_fault && already_committed) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void *>(start), &mbi, sizeof mbi) &&
            mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_READWRITE))
            return true;
    }
    return any;
}

void ensure_demand_commit_veh() {
    static std::once_flag once;
    std::call_once(once, [] {
        AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS *info) -> LONG {
            const auto *rec = info->ExceptionRecord;
            if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2)
                return EXCEPTION_CONTINUE_SEARCH;
            const auto fault_va = static_cast<std::uintptr_t>(rec->ExceptionInformation[1]);
            if (fault_va >= 0x10000 && demand_commit_at(fault_va, 1, true))
                return EXCEPTION_CONTINUE_EXECUTION;
            return EXCEPTION_CONTINUE_SEARCH;
        });
    });
}

void *WINAPI virtual_alloc_ex(HANDLE process, void *address, SIZE_T size, DWORD type,
                              DWORD protect) {
    // XV_MEM_TRACE: what a title asks of VirtualAlloc
    if (static std::atomic<int> shown{0}; std::getenv("XV_MEM_TRACE") && shown++ < 40000) {
        std::fprintf(stderr, "[Runtime] VirtualAlloc(%p, 0x%zx, type 0x%lx, protect 0x%lx)\n",
                     address, static_cast<std::size_t>(size), type, protect);
        std::fflush(stderr);
    }
    const bool own = GetProcessId(process) == GetCurrentProcessId();
    auto requirements = console_range(address);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    if (own) {
        if (type & MEM_RESERVE && type & page_sizes) {
            auto *const base = reserve(address, size, type);
            if (base && type & MEM_COMMIT) {
                if (!address && size >= (64ull << 20)) {
                    ensure_demand_commit_veh();
                    auto &state = physical();
                    const std::lock_guard lock(state.mutex);
                    std::uintptr_t rbase = 0;
                    if (auto *const res =
                            reservation_at(state, reinterpret_cast<std::uintptr_t>(base), &rbase)) {
                        const auto bva = reinterpret_cast<std::uintptr_t>(base);
                        res->lazy_commits[bva] = {bva + size, protect};
                        return base;
                    }
                }
                if (!commit(reinterpret_cast<std::uintptr_t>(base), size, protect))
                    return nullptr;
            }
            return base;
        }
        if (type & MEM_COMMIT && commit(reinterpret_cast<std::uintptr_t>(address), size, protect))
            return address;
        // a placeholder, which the title splits with VirtualFree and reserves piece by piece
        if (type & MEM_RESERVE_PLACEHOLDER)
            return VirtualAlloc2(process, address, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                 PAGE_NOACCESS, &parameter, 1);
    }
    const auto host_prot = host_protect(protect, type & allocation_types);
    if (own && !address && (type & MEM_RESERVE) && (type & MEM_COMMIT) &&
        !(type & (MEM_WRITE_WATCH | MEM_RESET | MEM_RESET_UNDO)) && size >= (64ull << 20)) {
        if (void *res_mem =
                VirtualAlloc2(process, nullptr, size, MEM_RESERVE, PAGE_NOACCESS, &parameter, 1)) {
            ensure_demand_commit_veh();
            const auto bva = reinterpret_cast<std::uintptr_t>(res_mem);
            const std::lock_guard lock(private_arena_mutex);
            private_arenas[bva] = {bva + size, host_protect(protect)};
            return res_mem;
        }
    }
    auto *result = own && !address ? VirtualAlloc2(process, nullptr, size, type & allocation_types,
                                                   host_prot, &parameter, 1)
                                   : nullptr;
    if (!result)
        result = VirtualAllocEx(process, address, size, type & allocation_types, host_prot);
    if (result && type & MEM_COMMIT)
        note_mapped(reinterpret_cast<std::uintptr_t>(result),
                    reinterpret_cast<std::uintptr_t>(result) + size);
    if (!result && type & MEM_COMMIT && GetLastError() == ERROR_COMMITMENT_LIMIT)
        tell_short("VirtualAlloc", size);
    if (!result && (type & ~(allocation_types | page_sizes) || protect & ~protections)) {
        const auto error = GetLastError();
        std::fprintf(stderr,
                     "[Runtime] VirtualAlloc of %zu bytes, type 0x%lx protect 0x%lx failed: %lu\n",
                     static_cast<std::size_t>(size), type, protect, error);
        std::fflush(stderr);
        SetLastError(error);
    }
    return result;
}
void *WINAPI virtual_alloc(void *address, SIZE_T size, DWORD type, DWORD protect) {
    return virtual_alloc_ex(GetCurrentProcess(), address, size, type, protect);
}
BOOL WINAPI virtual_free_ex(HANDLE process, void *address, SIZE_T size, DWORD type) {
    if (GetProcessId(process) == GetCurrentProcessId()) {
        std::vector<std::uint64_t> released;
        bool handled = false;
        BOOL ok = TRUE;
        {
            auto &state = physical();
            const std::lock_guard lock(state.mutex);
            const auto at = reinterpret_cast<std::uintptr_t>(address);
            std::uintptr_t base = 0;
            if (auto *const reservation = reservation_at(state, at, &base)) {
                handled = true;
                const bool release = (type & MEM_RELEASE) != 0;
                if (release && (at != base || size != 0)) {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    ok = FALSE;
                } else if (!release && !size) {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    ok = FALSE;
                } else {
                    const auto first_va = release ? base : (at & ~(page - 1));
                    const auto end = release ? base + reservation->size
                                             : std::min(base + reservation->size,
                                                        (at + size + page - 1) & ~(page - 1));
                    erase_lazy_range(*reservation, first_va, end);
                    unmap_range(state, *reservation, first_va, end, &released);
                    if (release) {
                        if (reservation->placeholders.size() > 1)
                            VirtualFree(reinterpret_cast<void *>(base), reservation->size,
                                        MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
                        VirtualFree(reinterpret_cast<void *>(base), 0, MEM_RELEASE);
                        state.reservations.erase(base);
                    }
                }
            }
        }
        notify_released(released);
        if (handled)
            return ok;
        if (type & MEM_RELEASE) {
            const std::lock_guard lock(private_arena_mutex);
            private_arenas.erase(reinterpret_cast<std::uintptr_t>(address));
        }
    }
    return VirtualFreeEx(process, address, size, type);
}
BOOL WINAPI virtual_free(void *address, SIZE_T size, DWORD type) {
    return virtual_free_ex(GetCurrentProcess(), address, size, type);
}
BOOL WINAPI virtual_protect(void *address, SIZE_T size, DWORD protect, DWORD *previous) {
    if (!previous || !size) {
        SetLastError(!previous ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    note_mapped(start, start + size);
    const auto host_prot = host_protect(protect);
    if (VirtualProtect(address, size, host_prot, previous))
        return TRUE;
    const auto first_4k = start & ~std::uintptr_t{4095};
    const auto end_4k = (start + size + 4095) & ~std::uintptr_t{4095};
    for (auto cur = first_4k; cur < end_4k;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(cur), &info, sizeof info) ||
            info.State != MEM_COMMIT) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return FALSE;
        }
        cur = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    }
    return protect_committed_span(first_4k, end_4k, host_prot, previous) ? TRUE : FALSE;
}

BOOL WINAPI allocate_title_physical_pages(HANDLE, DWORD type, ULONG_PTR *count, ULONG_PTR *pages) {
    const auto sizes = type & page_sizes;
    if (!count || !pages || !sizes || sizes == page_sizes ||
        (type & mem_4mb_pages && *count & 63)) {
        if (count)
            *count = 0;
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto &state = physical();
    const std::lock_guard lock(state.mutex);
    if (!take_pages(state, *count, type & mem_4mb_pages ? 64 : 1, pages)) {
        tell_short("an allocation of physical pages", *count * page);
        *count = 0;
        SetLastError(ERROR_OUTOFMEMORY);
        return FALSE;
    }
    for (ULONG_PTR i = 0; i < *count; ++i)
        pages[i] *= frames;
    return TRUE;
}
BOOL WINAPI free_title_physical_pages(HANDLE, ULONG_PTR count, ULONG_PTR *pages) {
    if (count && !pages) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto &state = physical();
    const std::lock_guard lock(state.mutex);
    std::vector<ULONG_PTR> numbers;
    numbers.reserve(count);
    for (ULONG_PTR i = 0; i < count; ++i)
        if (pages[i] && pages[i] / frames < state.used.size())
            numbers.push_back(pages[i] / frames);
    if (!numbers.empty())
        release_pages(state, numbers.data(), numbers.size());
    return TRUE;
}
void *WINAPI map_title_physical_pages(void *address, ULONG_PTR count, DWORD type, DWORD protect,
                                      ULONG_PTR *pages) {
    const auto sizes = type & page_sizes;
    if (!pages || !sizes || sizes == page_sizes || (type & mem_4mb_pages && count & 63) ||
        reinterpret_cast<std::uintptr_t>(address) & (page - 1)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    auto &state = physical();
    if (!address && !(address = reserve(nullptr, count * page, type)))
        return nullptr;
    std::vector<std::uint64_t> released;
    void *result = address;
    {
        const std::lock_guard lock(state.mutex);
        const auto start = reinterpret_cast<std::uintptr_t>(address);
        std::uintptr_t base = 0;
        auto *const reservation = reservation_at(state, start, &base);
        if (!reservation || start + count * page > base + reservation->size) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
        for (ULONG_PTR i = 0; i < count; ++i) {
            if (pages[i] && pages[i] / frames >= state.used.size()) {
                tell_short("a mapping of physical pages", count * page);
                SetLastError(ERROR_INVALID_PARAMETER);
                return nullptr;
            }
        }
        for (ULONG_PTR i = 0; i < count;) {
            if (!pages[i]) {
                ULONG_PTR sub = 1;
                while (i + sub < count && !pages[i + sub])
                    ++sub;
                unmap_range(state, *reservation, start + i * page, start + (i + sub) * page,
                            &released);
                i += sub;
                continue;
            }
            const auto first_num = pages[i] / frames;
            ULONG_PTR sub = 1;
            while (i + sub < count && pages[i + sub] && pages[i + sub] / frames == first_num + sub)
                ++sub;
            if (!map_run(state, *reservation, start + i * page, first_num, sub, protect, false,
                         &released)) {
                tell_short("a mapping of physical pages", count * page);
                SetLastError(ERROR_INVALID_PARAMETER);
                result = nullptr;
                break;
            }
            i += sub;
        }
    }
    notify_released(released);
    return result;
}

// TOOLINGMEMORYSTATUS: none on retail
struct ToolingMemory {
    DWORD length, reserved;
    ULONGLONG total, available, peak, page_tables;
};
BOOL WINAPI tooling_memory_status(ToolingMemory *status) {
    if (!status || status->length < sizeof *status) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *status = {sizeof *status, 0, 0, 0, 0, 0};
    return TRUE;
}

// a fresh 64K-aligned region satisfies any attributes
void *WINAPI xmem_alloc_default(SIZE_T size, ULONGLONG) {
    auto *const memory =
        virtual_alloc(nullptr, size ? size : 1, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        tell_short("XMemAlloc", size);
    return memory;
}
void WINAPI xmem_free_default(void *address, ULONGLONG) {
    if (address)
        VirtualFree(address, 0, MEM_RELEASE);
}
using XMemAlloc = void *(WINAPI *)(SIZE_T, ULONGLONG);
using XMemFree = void(WINAPI *)(void *, ULONGLONG);
std::atomic<XMemAlloc> xmem_alloc_hook{&xmem_alloc_default};
std::atomic<XMemFree> xmem_free_hook{&xmem_free_default};
void *WINAPI xmem_alloc(SIZE_T size, ULONGLONG attributes) {
    return xmem_alloc_hook.load()(size, attributes);
}
void WINAPI xmem_free(void *address, ULONGLONG attributes) {
    xmem_free_hook.load()(address, attributes);
}
void WINAPI xmem_set_allocation_hooks(XMemAlloc alloc, XMemFree free) {
    xmem_alloc_hook = alloc ? alloc : &xmem_alloc_default;
    xmem_free_hook = alloc ? free : &xmem_free_default;
}
void WINAPI xmem_check_default_heaps() {}
BOOL WINAPI not_implemented() {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}
SIZE_T WINAPI xmem_get_allocation_hysteresis() {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return static_cast<SIZE_T>(-1);
}
HANDLE WINAPI xmem_get_auxiliary_title_memory() {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return nullptr;
}
void WINAPI xmem_release_auxiliary_title_memory(HANDLE) {}

} // namespace

void *commit_title_memory(void *address, std::size_t size) {
    return virtual_alloc(address, size, MEM_COMMIT, PAGE_READWRITE);
}

bool materialize_title_memory(std::uintptr_t address, std::size_t bytes) {
    return address && bytes && demand_commit_at(address, bytes, false);
}

void *allocate_aligned(std::size_t size, std::uint64_t alignment, void *address) {
    auto requirements = console_range(address, alignment <= page ? 0 : alignment);
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    if (!address && size >= (32ull << 20)) {
        if (void *res_mem = VirtualAlloc2(GetCurrentProcess(), nullptr, size, MEM_RESERVE,
                                          PAGE_NOACCESS, &parameter, 1)) {
            ensure_demand_commit_veh();
            const auto bva = reinterpret_cast<std::uintptr_t>(res_mem);
            const std::lock_guard lock(private_arena_mutex);
            private_arenas[bva] = {bva + size, PAGE_READWRITE};
            return res_mem;
        }
    }
    auto *const memory = VirtualAlloc2(GetCurrentProcess(), address, size, MEM_RESERVE | MEM_COMMIT,
                                       PAGE_READWRITE, &parameter, 1);
    if (!memory)
        tell_short("an allocation of graphics memory", size);
    return memory;
}

namespace {
HRESULT WINAPI d3d_allocate_graphics_memory(SIZE_T size, UINT64 alignment, UINT64 address, UINT,
                                            void **result) {
    if (!result || alignment > 0x20000)
        return E_INVALIDARG;
    *result = allocate_aligned(size, alignment, reinterpret_cast<void *>(address));
    return *result ? S_OK : E_OUTOFMEMORY;
}
HRESULT WINAPI d3d_free_graphics_memory(void *address) {
    {
        const std::lock_guard lock(private_arena_mutex);
        private_arenas.erase(reinterpret_cast<std::uintptr_t>(address));
    }
    return VirtualFree(address, 0, MEM_RELEASE) ? S_OK : E_INVALIDARG;
}

// xmem.dll, the GDK's names for the same memory. XMemVirtualAlloc is VirtualAlloc with
// attributes the host has no use for; the physical page functions take no process.
void *WINAPI xmem_virtual_alloc(void *address, SIZE_T size, DWORD type, ULONGLONG, DWORD protect) {
    return virtual_alloc(address, size, type, protect);
}
BOOL WINAPI xmem_allocate_physical_pages(ULONGLONG flags, ULONG_PTR *count, ULONG_PTR *pages) {
    const auto sizes = static_cast<DWORD>(flags) & page_sizes;
    return allocate_title_physical_pages(nullptr, sizes ? sizes : mem_large_pages, count, pages);
}
BOOL WINAPI xmem_free_physical_pages(ULONG_PTR count, ULONG_PTR *pages) {
    return free_title_physical_pages(nullptr, count, pages);
}
// the address comes back, which a title goes on to use; null is failure either way
void *WINAPI xmem_map_physical_pages(void *address, ULONG_PTR count, ULONG_PTR *pages) {
    return map_title_physical_pages(address, count, mem_large_pages, PAGE_READWRITE, pages);
}
// XMemMapPhysicalPagesScatter (xmem.h): each page at an address of its own; without pages,
// what is at those addresses is unmapped
BOOL WINAPI xmem_map_physical_pages_scatter(void **addresses, ULONG_PTR count, ULONG_PTR *pages) {
    if (count && !addresses) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto &state = physical();
    std::vector<std::uint64_t> released;
    BOOL ok = TRUE;
    {
        const std::lock_guard lock(state.mutex);
        std::vector<Reservation *> res_of(count, nullptr);
        for (ULONG_PTR i = 0; i < count; ++i) {
            const auto at = reinterpret_cast<std::uintptr_t>(addresses[i]);
            std::uintptr_t base = 0;
            auto *const reservation = at & (page - 1) ? nullptr : reservation_at(state, at, &base);
            if (!reservation) {
                SetLastError(ERROR_INVALID_ADDRESS);
                return FALSE;
            }
            if (pages && pages[i] && pages[i] / frames >= state.used.size()) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            res_of[i] = reservation;
        }
        for (ULONG_PTR i = 0; i < count;) {
            const auto start_at = reinterpret_cast<std::uintptr_t>(addresses[i]);
            auto *const reservation = res_of[i];
            if (!pages || !pages[i]) {
                ULONG_PTR sub = 1;
                while (i + sub < count && (!pages || !pages[i + sub]) &&
                       res_of[i + sub] == reservation &&
                       reinterpret_cast<std::uintptr_t>(addresses[i + sub]) ==
                           start_at + sub * page)
                    ++sub;
                unmap_range(state, *reservation, start_at, start_at + sub * page, &released);
                i += sub;
                continue;
            }
            const auto first_num = pages[i] / frames;
            ULONG_PTR sub = 1;
            while (i + sub < count && pages[i + sub] && res_of[i + sub] == reservation &&
                   reinterpret_cast<std::uintptr_t>(addresses[i + sub]) == start_at + sub * page &&
                   pages[i + sub] / frames == first_num + sub)
                ++sub;
            if (!map_run(state, *reservation, start_at, first_num, sub, PAGE_READWRITE, false,
                         &released)) {
                SetLastError(ERROR_INVALID_PARAMETER);
                ok = FALSE;
                break;
            }
            i += sub;
        }
    }
    notify_released(released);
    return ok;
}
// XMEM_BASIC_INFORMATION (xmem.h): what VirtualQuery says, then the attributes and the tag
// the memory was allocated with, which are not kept here
struct BasicInformation {
    void *base, *allocation_base;
    DWORD allocation_protect;
    SIZE_T region_size;
    DWORD state, protect, type;
    ULONGLONG flags;
    DWORD tag;
    char tag_name[4];
};
BOOL WINAPI xmem_virtual_query(HANDLE process, void *address, BasicInformation *information) {
    MEMORY_BASIC_INFORMATION host;
    if (!information || !VirtualQueryEx(process, address, &host, sizeof host)) {
        if (!information)
            SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *information = {host.BaseAddress,
                    host.AllocationBase,
                    host.AllocationProtect,
                    host.RegionSize,
                    host.State,
                    host.Protect,
                    host.Type,
                    0,
                    0,
                    {}};
    return TRUE;
}
// XMEM_WORKING_SET_STATISTICS: what a title may use, from what the host has
struct WorkingSet {
    SIZE_T game_limit, game_used, tools_limit, tools_used;
    UINT32 stack_used, game_allocated_physical_page_count;
    SIZE_T gpu_limit, gpu_used, tools_gpu_limit, tools_gpu_used;
    UINT32 kernel_pool_used, kernel_pool_limit;
    UINT32 direct_storage_used, frame_preserve_buffer_size;
    SIZE_T game_used_peak;
    UINT32 gpu_page_table_size, cpu_page_table_size;
    SIZE_T reserved[2];
};
static_assert(sizeof(WorkingSet) == 120);
BOOL WINAPI xmem_working_set_statistics(DWORD, WorkingSet *statistics) {
    if (!statistics) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MEMORYSTATUSEX host{sizeof host};
    PROCESS_MEMORY_COUNTERS_EX process{};
    process.cb = sizeof process;
    if (!GlobalMemoryStatusEx(&host) ||
        !K32GetProcessMemoryInfo(GetCurrentProcess(),
                                 reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&process),
                                 sizeof process))
        return FALSE;
    // What is used is what the title has taken, not what the rest of the host has: a title
    // sizes its pools and what it streams in by what is left of its limit.
    const SIZE_T limit = std::min<ULONGLONG>(title_memory(console_model()), host.ullTotalPhys);
    SIZE_T used = std::min<ULONGLONG>(process.PrivateUsage, limit);
    constexpr ULONGLONG host_commit_reserve = 4352ull << 20;
    if (host.ullTotalPageFile > (12ull << 30)) {
        const ULONGLONG host_headroom = host.ullAvailPageFile > host_commit_reserve
                                            ? host.ullAvailPageFile - host_commit_reserve
                                            : 0ull;
        if (limit - used > host_headroom)
            used = static_cast<SIZE_T>(limit - host_headroom);
    }
    const SIZE_T peak =
        std::min<ULONGLONG>(std::max<ULONGLONG>(process.PeakPagefileUsage, used), limit);
    *statistics = {};
    statistics->game_limit = limit;
    statistics->game_used = used;
    statistics->gpu_limit = limit;
    statistics->gpu_used = used;
    statistics->game_used_peak = std::max(used, peak);
    return TRUE;
}
BOOL WINAPI xmem_global_memory_status_ex(MEMORYSTATUSEX *out) {
    if (!out || out->dwLength != sizeof(MEMORYSTATUSEX)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    MEMORYSTATUSEX host{sizeof host};
    WorkingSet ws{};
    if (!GlobalMemoryStatusEx(&host) || !xmem_working_set_statistics(0, &ws))
        return FALSE;
    const ULONGLONG total = ws.game_limit ? ws.game_limit : title_memory(console_model());
    const ULONGLONG avail = total > ws.game_used ? total - ws.game_used : 0ull;
    *out = host;
    out->ullTotalPhys = total;
    out->ullAvailPhys = avail;
    out->ullTotalPageFile = total;
    out->ullAvailPageFile = avail;
    out->dwMemoryLoad =
        total ? static_cast<DWORD>(std::min<ULONGLONG>(((total - avail) * 100ull) / total, 100ull))
              : 0;
    return TRUE;
}
struct PhysicalMemoryLayout {
    ULONG_PTR lowest_page_number;
    ULONG_PTR lowest_page_number_gpu_optimal;
};
BOOL WINAPI xmem_physical_memory_layout(PhysicalMemoryLayout *layout) {
    if (!layout) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *layout = {frames, frames};
    return TRUE;
}
struct Win32HeapStatistics {
    SIZE_T segment_commit_size;
    SIZE_T large_alloc_commit_size;
    SIZE_T reserved[6];
};
static_assert(sizeof(Win32HeapStatistics) == 64);
BOOL WINAPI xmem_win32_heap_statistics(HANDLE heap, Win32HeapStatistics *statistics) {
    if (!heap || !statistics) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *statistics = {};
    return TRUE;
}
HANDLE WINAPI xmem_create_win32_heap(ULONGLONG flags, void *base_address) {
    if ((flags & 2) && !base_address) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    return HeapCreate(0, 0, 0);
}
void WINAPI xmem_set_win32_heap_tracking_hooks(void *, void *, void *) {}
void *WINAPI xmem_get_title_heap() { return GetProcessHeap(); }
BOOL WINAPI xmem_set_win32_heap_name(HANDLE, const char *, SIZE_T) { return TRUE; }
BOOL WINAPI xmem_get_win32_heap_name(HANDLE, char *buffer, SIZE_T size, SIZE_T *returned) {
    if (returned)
        *returned = 1;
    if (!buffer || !size) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    buffer[0] = '\0';
    return TRUE;
}
BOOL WINAPI no() { return FALSE; }
// XMemTransferMemory moves memory between the title's and the system's budgets, which the
// host does not keep apart
BOOL WINAPI xmem_transfer_memory(UINT, SIZE_T) { return TRUE; }
ULONGLONG WINAPI xmem_make_tag(UINT32 tag) { return ULONGLONG{tag} << 32; }

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
const ApiFunction functions[] = {
    {"VirtualAlloc", erase(virtual_alloc)},
    {"VirtualAllocEx", erase(virtual_alloc_ex)},
    {"VirtualFree", erase(virtual_free)},
    {"VirtualFreeEx", erase(virtual_free_ex)},
    {"VirtualProtect", erase(virtual_protect)},
    {"AllocateTitlePhysicalPages", erase(allocate_title_physical_pages)},
    {"FreeTitlePhysicalPages", erase(free_title_physical_pages)},
    {"MapTitlePhysicalPages", erase(map_title_physical_pages)},
    {"ToolingMemoryStatus", erase(tooling_memory_status)},
    {"XMemAllocDefault", erase(xmem_alloc_default)},
    {"XMemFreeDefault", erase(xmem_free_default)},
    {"XMemAlloc", erase(xmem_alloc)},
    {"XMemFree", erase(xmem_free)},
    {"XMemSetAllocationHooks", erase(xmem_set_allocation_hooks)},
    {"XMemCheckDefaultHeaps", erase(xmem_check_default_heaps)},
    {"XMemSetAllocationHysteresis", erase(not_implemented)},
    {"XMemGetAllocationHysteresis", erase(xmem_get_allocation_hysteresis)},
    {"XMemPreallocateFreeSpace", erase(not_implemented)},
    {"XMemGetAllocationStatistics", erase(not_implemented)},
    {"XMemGetAuxiliaryTitleMemory", erase(xmem_get_auxiliary_title_memory)},
    {"XMemReleaseAuxiliaryTitleMemory", erase(xmem_release_auxiliary_title_memory)}};
} // namespace

std::span<const ApiFunction> memory_functions() { return functions; }
HRESULT WINAPI allocate_graphics_memory(SIZE_T size, UINT64 alignment, UINT64 address, UINT flags,
                                        void **result) {
    return d3d_allocate_graphics_memory(size, alignment, address, flags, result);
}
HRESULT WINAPI free_graphics_memory(void *address) { return d3d_free_graphics_memory(address); }

namespace {
struct XMemOption {
    std::uint32_t option;
    std::uint64_t value;
};
static_assert(sizeof(XMemOption) == 16);
void WINAPI xmem_set_option(const XMemOption *) {}
} // namespace

void install_xmem(Registry &registry) {
    for (const auto &[name, function] : functions)
        if (std::string_view(name).starts_with("XMem") &&
            !std::string_view(name).ends_with("AuxiliaryTitleMemory") &&
            std::string_view(name) != "XMemCheckDefaultHeaps")
            registry.add("xmem.dll", name, function);
    const std::pair<const char *, void *> more[] = {
        {"XMemVirtualAlloc", erase(xmem_virtual_alloc)},
        {"XMemVirtualQuery", erase(xmem_virtual_query)},
        {"XMemAllocatePhysicalPages", erase(xmem_allocate_physical_pages)},
        {"XMemGetPhysicalMemoryLayout", erase(xmem_physical_memory_layout)},
        {"XMemFreePhysicalPages", erase(xmem_free_physical_pages)},
        {"XMemMapPhysicalPages", erase(xmem_map_physical_pages)},
        {"XMemMapPhysicalPagesScatter", erase(xmem_map_physical_pages_scatter)},
        {"XMemGetWorkingSetStatistics", erase(xmem_working_set_statistics)},
        {"XMemCreateWin32Heap", erase(xmem_create_win32_heap)},
        {"XMemSetWin32HeapTrackingHooks", erase(xmem_set_win32_heap_tracking_hooks)},
        {"XMemGetWin32HeapStatistics", erase(xmem_win32_heap_statistics)},
        {"XMemGetTitleHeap", erase(xmem_get_title_heap)},
        {"XMemSetWin32HeapName", erase(xmem_set_win32_heap_name)},
        {"XMemGetWin32HeapName", erase(xmem_get_win32_heap_name)},
        {"XMemIsToolsMemAvailable", erase(no)},
        {"XMemSetOption", erase(xmem_set_option)},
        {"XMemTransferMemory", erase(xmem_transfer_memory)},
        {"XMemMakeTag", erase(xmem_make_tag)}};
    for (const auto &[name, function] : more)
        registry.add("xmem.dll", name, function);
    // a GDK title asks the API sets for memory in the console's page sizes
    for (const auto *name :
         {"VirtualAlloc", "VirtualAllocEx", "VirtualFree", "VirtualFreeEx", "VirtualProtect"})
        for (const auto &[known, function] : functions)
            if (std::string_view(known) == name)
                registry.add_api(name, function);
    registry.add_api("GlobalMemoryStatusEx", erase(xmem_global_memory_status_ex));
}
bool copy_physical_pages(const ULONG_PTR *pages, std::size_t offset, std::uint8_t *data,
                         std::size_t size, bool write) {
    if (!size)
        return true;
    if (!pages || offset >= page)
        return false;
    auto &state = physical();
    const std::size_t page_count = (offset + size + page - 1) / page;
    std::vector<ULONG_PTR> numbers(page_count);
    std::vector<std::vector<std::uintptr_t>> mapped_vas(write ? page_count : 0);
    {
        const std::lock_guard lock(state.mutex);
        if (!state.section)
            return false;
        if (!state.view)
            state.view = static_cast<std::uint8_t *>(MapViewOfFile3(
                state.section, nullptr, nullptr, 0, physical_size, 0, PAGE_READWRITE, nullptr, 0));
        if (!state.view)
            return false;
        for (std::size_t index = 0; index < page_count; ++index) {
            ULONG_PTR number = 0;
            if (!page_of(state, pages[index], &number) || !state.used[number])
                return false;
            numbers[index] = number;
            if (write)
                for (auto [it, end] = state.mapped_at.equal_range(number); it != end; ++it)
                    mapped_vas[index].push_back(it->second);
        }
        for (std::size_t i = 0; i < page_count;) {
            std::size_t sub = 1;
            while (i + sub < page_count && numbers[i + sub] == numbers[i] + sub)
                ++sub;
            if (!VirtualAlloc(state.view + numbers[i] * page, sub * page, MEM_COMMIT,
                              PAGE_READWRITE))
                return false;
            i += sub;
        }
    }
    if (write) {
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> notify_spans;
        for (std::size_t index = 0, done = 0; done < size; ++index) {
            const auto first = index ? 0 : offset;
            const auto here = std::min<std::size_t>(size - done, page - first);
            for (const auto va : mapped_vas[index])
                notify_spans.emplace_back(va + first, va + first + here);
            done += here;
        }
        if (!notify_spans.empty()) {
            std::sort(notify_spans.begin(), notify_spans.end());
            std::size_t out = 0;
            for (std::size_t i = 1; i < notify_spans.size(); ++i) {
                if (notify_spans[i].first <= notify_spans[out].second)
                    notify_spans[out].second =
                        std::max(notify_spans[out].second, notify_spans[i].second);
                else
                    notify_spans[++out] = notify_spans[i];
            }
            notify_spans.resize(out + 1);
            for (const auto &[s, e] : notify_spans)
                prepare_title_write(reinterpret_cast<const void *>(s), e - s);
        }
    }
    for (std::size_t index = 0, done = 0; done < size;) {
        const auto first = index ? 0 : offset;
        std::size_t sub = 1;
        while (index + sub < page_count && numbers[index + sub] == numbers[index] + sub)
            ++sub;
        const auto span_cap = sub * page - first;
        const auto here = std::min<std::size_t>(size - done, span_cap);
        auto *const at = state.view + numbers[index] * page + first;
        if (write)
            std::memcpy(at, data + done, here);
        else
            std::memcpy(data + done, at, here);
        done += here;
        index += sub;
    }
    return true;
}
bool map_alias(std::uintptr_t to, std::uintptr_t from, std::uintptr_t size) {
    auto &state = physical();
    bool mapped = true;
    std::vector<std::uint64_t> released;
    {
        const std::lock_guard lock(state.mutex);
        const auto page_count = static_cast<std::size_t>(size / page);
        struct Step {
            std::uintptr_t va = 0;
            Reservation *target = nullptr;
            std::optional<ULONG_PTR> shown;
            bool skip = false;
        };
        std::vector<Step> steps(page_count);
        for (std::size_t idx = 0; idx < page_count; ++idx) {
            const auto offset = idx * page;
            const auto at = (to + offset) & ~(page - 1);
            std::uintptr_t base = 0;
            auto *const target = reservation_at(state, at, &base);
            steps[idx].va = at;
            steps[idx].target = target;
            if (!target) {
                mapped = false;
                continue;
            }
            if (from) {
                const auto source = (from + offset) & ~(page - 1);
                if (auto *const pool = reservation_at(state, source, &base))
                    if (const auto view = pool->views.find(source); view != pool->views.end())
                        steps[idx].shown = view->second.page;
            }
            if (!steps[idx].shown) {
                mapped = mapped && !from;
                continue;
            }
            if (const auto now = target->views.find(at);
                now != target->views.end() && now->second.page == *steps[idx].shown)
                steps[idx].skip = true;
        }
        for (std::size_t i = 0; i < page_count;) {
            if (!steps[i].target || steps[i].skip) {
                ++i;
                continue;
            }
            auto *const target = steps[i].target;
            const auto start_va = steps[i].va;
            if (!steps[i].shown) {
                std::size_t sub = 1;
                while (i + sub < page_count && steps[i + sub].target == target &&
                       !steps[i + sub].skip && !steps[i + sub].shown &&
                       steps[i + sub].va == start_va + sub * page)
                    ++sub;
                unmap_range(state, *target, start_va, start_va + sub * page, &released);
                i += sub;
                continue;
            }
            const auto first_num = *steps[i].shown;
            std::size_t sub = 1;
            while (i + sub < page_count && steps[i + sub].target == target &&
                   !steps[i + sub].skip && steps[i + sub].shown &&
                   *steps[i + sub].shown == first_num + sub &&
                   steps[i + sub].va == start_va + sub * page)
                ++sub;
            mapped = map_run(state, *target, start_va, first_num, sub, PAGE_READWRITE, false,
                             &released) &&
                     mapped;
            i += sub;
        }
    }
    notify_released(released);
    // what a texture placed there shows has changed
    prepare_title_write(reinterpret_cast<const void *>(to), size);
    return mapped;
}
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> take_newly_mapped() {
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> taken;
    const std::lock_guard lock(newly_mutex);
    taken.swap(newly);
    return taken;
}
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> other_views(std::uintptr_t start,
                                                                   std::uintptr_t end) {
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> views;
    if (start >= end)
        return views;
    auto &state = physical();
    {
        const std::lock_guard lock(state.mutex);
        for (auto at = start & ~(page - 1); at < end;) {
            auto res_it = state.reservations.upper_bound(at);
            if (res_it == state.reservations.begin() ||
                at - std::prev(res_it)->first >= std::prev(res_it)->second.size) {
                if (res_it == state.reservations.end())
                    break;
                at = res_it->first;
                continue;
            }
            --res_it;
            auto &reservation = res_it->second;
            const auto res_end = std::min(end, res_it->first + reservation.size);
            while (at < res_end) {
                if (const auto view = reservation.views.find(at); view != reservation.views.end()) {
                    const auto first = std::max(start, at), last = std::min(end, at + page);
                    for (auto [it, stop] = state.mapped_at.equal_range(view->second.page);
                         it != stop; ++it)
                        if (it->second != at)
                            views.emplace_back(it->second + (first - at), it->second + (last - at));
                    at += page;
                    continue;
                }
                if (const auto prom = reservation.promoted.find(at);
                    prom != reservation.promoted.end()) {
                    if (const auto ded = state.dedicated.find(prom->second.section_base);
                        ded != state.dedicated.end()) {
                        const auto first = std::max(start, at), last = std::min(end, at + page);
                        for (auto [it, stop] =
                                 ded->second.mapped_at.equal_range(prom->second.offset);
                             it != stop; ++it)
                            if (it->second != at)
                                views.emplace_back(it->second + (first - at),
                                                   it->second + (last - at));
                    }
                    at += page;
                    continue;
                }
                const auto next_v = reservation.views.upper_bound(at);
                const auto next_p = reservation.promoted.upper_bound(at);
                std::uintptr_t next_at = res_end;
                if (next_v != reservation.views.end())
                    next_at = std::min(next_at, next_v->first);
                if (next_p != reservation.promoted.end())
                    next_at = std::min(next_at, next_p->first);
                at = next_at;
            }
        }
    }
    if (views.size() > 1) {
        std::sort(views.begin(), views.end());
        std::size_t out = 0;
        for (std::size_t i = 1; i < views.size(); ++i) {
            if (views[i].first <= views[out].second)
                views[out].second = std::max(views[out].second, views[i].second);
            else
                views[++out] = views[i];
        }
        views.resize(out + 1);
    }
    return views;
}
namespace {
constexpr std::uint64_t promote_chunk = 2ull << 20;
LONG WINAPI promoted_fault_handler(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        info->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto op = info->ExceptionRecord->ExceptionInformation[0];
    const auto address =
        static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    if (op != 0 && op != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    auto &state = physical();
    bool known = false;
    {
        const std::lock_guard lock(state.mutex);
        std::uintptr_t base = 0;
        if (auto *const res = reservation_at(state, address, &base)) {
            const auto aligned = address & ~(page - 1);
            known = res->promoted.contains(aligned) || res->views.contains(aligned);
        }
    }
    if (!known)
        return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void *>(address), &mbi, sizeof mbi) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD))
        return EXCEPTION_CONTINUE_SEARCH;
    const DWORD p = mbi.Protect & 0xff;
    if (op == 0 &&
        (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
         p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (op == 1 && (p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE ||
                    p == PAGE_EXECUTE_WRITECOPY))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

bool promote_range(Physical &state, std::uintptr_t first, std::size_t count, bool allow_unmapped,
                   std::vector<std::uint64_t> *released = nullptr) {
    ensure_remap_veh();
    if (!count)
        return false;
    auto end = first + static_cast<std::uint64_t>(count) * page;
    if (const auto d = state.dedicated.upper_bound(first); d != state.dedicated.begin()) {
        const auto prev = std::prev(d);
        if (end <= prev->first + prev->second.size && !prev->second.unmapped_any)
            return true;
        if (first < prev->first + prev->second.size) {
            if (!allow_unmapped)
                return false;
            first = prev->first;
        }
    }
    if (const auto d = state.dedicated.upper_bound(end - 1); d != state.dedicated.begin()) {
        const auto last = std::prev(d);
        if (last->first < end && last->first + last->second.size > end) {
            if (!allow_unmapped)
                return false;
            end = last->first + last->second.size;
        }
    }
    count = static_cast<std::size_t>((end - first) / page);
    const auto total = static_cast<std::uint64_t>(count) * page;
    if (!count || total > (512ull << 20))
        return false;
    MEMORYSTATUSEX host_mem{sizeof host_mem};
    const ULONGLONG min_headroom =
        state.reservations.size() > 8 ? (4608ull << 20) : (1536ull << 20);
    if (GlobalMemoryStatusEx(&host_mem) && host_mem.ullAvailPageFile < total + min_headroom)
        return false;
    std::vector<Reservation *> page_res(count, nullptr);
    std::vector<ULONG_PTR> old_pages(count, 0);
    std::vector<bool> old_mapped(count, false);
    std::vector<bool> from_view(count, false);
    std::vector<bool> old_owned(count, false);
    std::vector<std::vector<std::uintptr_t>> external_aliases(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto va = first + i * page;
        std::uintptr_t rbase = 0;
        auto *const res = reservation_at(state, va, &rbase);
        if (!res)
            return false;
        page_res[i] = res;
        if (const auto v = res->views.find(va); v != res->views.end()) {
            old_mapped[i] = true;
            from_view[i] = true;
            old_pages[i] = v->second.page;
            old_owned[i] = v->second.owned;
            for (auto [it, stop] = state.mapped_at.equal_range(v->second.page); it != stop; ++it) {
                if (it->second == va)
                    continue;
                if (it->second >= first && it->second < end)
                    return false;
                external_aliases[i].push_back(it->second);
            }
        } else if (const auto prom = res->promoted.find(va); prom != res->promoted.end()) {
            old_mapped[i] = true;
            if (const auto ded = state.dedicated.find(prom->second.section_base);
                ded != state.dedicated.end()) {
                for (auto [it, stop] = ded->second.mapped_at.equal_range(prom->second.offset);
                     it != stop; ++it) {
                    if (it->second == va)
                        continue;
                    if (it->second >= first && it->second < end)
                        return false;
                    external_aliases[i].push_back(it->second);
                }
            }
        } else if (!allow_unmapped) {
            return false;
        }
    }
    HANDLE section = CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_ALL_ACCESS,
                                        PAGE_READWRITE, SEC_COMMIT, total, nullptr, nullptr, 0);
    if (!section)
        return false;
    auto *const dst_view = static_cast<std::uint8_t *>(
        MapViewOfFile3(section, nullptr, nullptr, 0, total, 0, PAGE_READWRITE, nullptr, 0));
    if (!dst_view) {
        CloseHandle(section);
        return false;
    }
    const auto saved_primary = query_non_rw_protections(first, end);
    std::vector<std::vector<SavedProtection>> saved_aliases(count);
    promoting_count.fetch_add(1, std::memory_order_release);
    protect_committed_span(first, end, PAGE_READONLY);
    for (std::size_t i = 0; i < count; ++i) {
        if (!old_mapped[i])
            continue;
        for (const auto alias_va : external_aliases[i]) {
            auto ap = query_non_rw_protections(alias_va, alias_va + page);
            saved_aliases[i].insert(saved_aliases[i].end(), ap.begin(), ap.end());
            DWORD prev = 0;
            VirtualProtect(reinterpret_cast<void *>(alias_va), page, PAGE_READONLY, &prev);
        }
    }
    for (std::size_t i = 0; i < count;) {
        if (!old_mapped[i]) {
            ++i;
            continue;
        }
        std::size_t sub = 1;
        while (i + sub < count && old_mapped[i + sub])
            ++sub;
        std::memcpy(dst_view + i * page, reinterpret_cast<const void *>(first + i * page),
                    sub * page);
        i += sub;
    }
    std::vector<ULONG_PTR> owned_to_release;
    for (std::size_t i = 0; i < count; ++i) {
        if (from_view[i] && old_owned[i]) {
            if (const auto v = page_res[i]->views.find(first + i * page);
                v != page_res[i]->views.end())
                v->second.owned = false;
            owned_to_release.push_back(old_pages[i]);
        }
    }
    for (std::size_t i = 0; i < count;) {
        auto *const res = page_res[i];
        std::size_t sub = 1;
        while (i + sub < count && page_res[i + sub] == res)
            ++sub;
        const auto span_start = first + i * page;
        const auto span_bytes = sub * page;
        unmap_range(state, *res, span_start, span_start + span_bytes, released);
        if (!prepare_placeholder(*res, span_start, span_bytes) ||
            !MapViewOfFile3(section, nullptr, reinterpret_cast<void *>(span_start),
                            static_cast<ULONG64>(i) * page, span_bytes, MEM_REPLACE_PLACEHOLDER,
                            PAGE_READWRITE, nullptr, 0)) {
            for (std::size_t k = 0; k < i + sub; ++k) {
                if (!old_mapped[k])
                    continue;
                const auto rva = first + k * page;
                if (from_view[k] &&
                    map(state, *page_res[k], rva, old_pages[k], PAGE_READWRITE, old_owned[k])) {
                    std::memcpy(reinterpret_cast<void *>(rva), dst_view + k * page, page);
                    if (old_owned[k])
                        std::erase(owned_to_release, old_pages[k]);
                }
            }
            restore_protections(saved_primary, first, span_start + span_bytes);
            promoting_count.fetch_sub(1, std::memory_order_release);
            UnmapViewOfFile(dst_view);
            CloseHandle(section);
            return false;
        }
        res->placeholders.erase(span_start);
        res->os_views[span_start] = span_bytes;
        restore_protections(saved_primary, span_start, span_start + span_bytes);
        i += sub;
    }
    DedicatedSection ded{section, total, state.next_id++, 0, false, {}};
    for (std::size_t i = 0; i < count; ++i) {
        const auto va = first + i * page;
        const auto off = static_cast<std::uint64_t>(i) * page;
        page_res[i]->promoted[va] = {first, off};
        ded.mapped_at.emplace(off, va);
        ++ded.live_pages;
        for (const auto alias_va : external_aliases[i]) {
            std::uintptr_t abase = 0;
            auto *const ares = reservation_at(state, alias_va, &abase);
            if (!ares)
                continue;
            unmap_range(state, *ares, alias_va, alias_va + page, released);
            if (prepare_placeholder(*ares, alias_va, page) &&
                MapViewOfFile3(section, nullptr, reinterpret_cast<void *>(alias_va), off, page,
                               MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
                ares->placeholders.erase(alias_va);
                ares->os_views[alias_va] = page;
                restore_protections(saved_aliases[i], alias_va, alias_va + page);
                ares->promoted[alias_va] = {first, off};
                ded.mapped_at.emplace(off, alias_va);
                ++ded.live_pages;
            }
        }
    }
    if (!owned_to_release.empty())
        release_pages(state, owned_to_release.data(), owned_to_release.size());
    UnmapViewOfFile(dst_view);
    state.dedicated[first] = std::move(ded);
    promoting_count.fetch_sub(1, std::memory_order_release);
    return true;
}

bool fill_promoted_span(Physical &state, Reservation &res, std::uintptr_t address,
                        SectionSpan &span) {
    const auto at = address & ~(page - 1);
    const auto prom = res.promoted.find(at);
    if (prom == res.promoted.end())
        return false;
    const auto entry = state.dedicated.find(prom->second.section_base);
    if (entry == state.dedicated.end())
        return false;
    span.section = entry->second.handle;
    span.section_size = entry->second.size;
    span.offset = prom->second.offset + (address - at);
    span.id = entry->second.id;
    if (!entry->second.unmapped_any && at >= entry->first &&
        at < entry->first + entry->second.size && prom->second.offset == at - entry->first) {
        span.contiguous = entry->second.size - span.offset;
        return true;
    }
    auto end_va = at + page;
    auto expected_off = prom->second.offset + page;
    const auto res_limit =
        res.promoted.empty() ? end_va : std::prev(res.promoted.end())->first + page;
    while (end_va < res_limit && expected_off < entry->second.size) {
        const auto next = res.promoted.find(end_va);
        if (next == res.promoted.end() || next->second.section_base != entry->first ||
            next->second.offset != expected_off)
            break;
        end_va += page;
        expected_off += page;
    }
    span.contiguous = end_va - address;
    return true;
}
} // namespace
bool title_memory_section(std::uintptr_t address, SectionSpan &span) {
    static const bool off = [] {
        const auto *const v = std::getenv("XV_NO_TITLE_HEAP");
        return v && *v && *v != '0';
    }();
    if (off || !address)
        return false;
    demand_commit_at(address, page, false);
    auto &state = physical();
    std::vector<std::uint64_t> released;
    bool ok = false;
    {
        const std::lock_guard lock(state.mutex);
        const auto at = address & ~(page - 1);
        std::uintptr_t base = 0;
        auto *const res = reservation_at(state, at, &base);
        if (!res)
            return false;
        if (fill_promoted_span(state, *res, address, span))
            return true;
        if (!res->views.contains(at))
            return false;
        const auto rel = (at - base) & ~(promote_chunk - 1);
        const auto win_start = base + rel;
        const auto win_end = std::min(base + res->size, win_start + promote_chunk);
        const auto win_guards = query_non_rw_protections(win_start, win_end);
        const auto page_guarded = [&](std::uintptr_t va) {
            return std::any_of(win_guards.begin(), win_guards.end(), [&](const auto &g) {
                return g.address < va + page && g.address + g.bytes > va;
            });
        };
        auto run_start = at;
        auto run_end = at + page;
        if (!page_guarded(at)) {
            while (run_start > win_start && res->views.contains(run_start - page) &&
                   !res->promoted.contains(run_start - page) && !page_guarded(run_start - page))
                run_start -= page;
            while (run_end < win_end && res->views.contains(run_end) &&
                   !res->promoted.contains(run_end) && !page_guarded(run_end))
                run_end += page;
        }
        const auto count = static_cast<std::size_t>((run_end - run_start) / page);
        if (promote_range(state, run_start, count, false, &released))
            ok = fill_promoted_span(state, *res, address, span);
    }
    notify_released(released);
    return ok;
}
bool consolidate_title_memory(std::uintptr_t address, std::uint64_t bytes) {
    if (!address || !bytes)
        return false;
    demand_commit_at(address, static_cast<std::size_t>(bytes), false);
    const auto first = address & ~(page - 1);
    const auto end = (address + bytes + page - 1) & ~(page - 1);
    const auto count = static_cast<std::size_t>((end - first) / page);
    if (count < 2)
        return false;
    auto &state = physical();
    std::vector<std::uint64_t> released;
    bool ok = false;
    {
        const std::lock_guard lock(state.mutex);
        const auto before = state.next_id;
        ok = promote_range(state, first, count, true, &released);
        if (ok && state.next_id != before) {
            const auto d = state.dedicated.upper_bound(first);
            const auto entry = d != state.dedicated.begin() ? std::prev(d) : state.dedicated.end();
            std::fprintf(
                stderr, "[Memory] consolidated %llx (%llu MiB) into dedicated section id=%llu\n",
                static_cast<unsigned long long>(first),
                static_cast<unsigned long long>((count * page) >> 20),
                entry != state.dedicated.end() ? static_cast<unsigned long long>(entry->second.id)
                                               : 0ull);
            std::fflush(stderr);
        }
    }
    notify_released(released);
    return ok;
}
void on_section_released(std::function<void(std::uint64_t id)> callback) {
    const std::lock_guard lock(release_mutex);
    release_callbacks.push_back(std::move(callback));
}
} // namespace xv::runtime::modules
