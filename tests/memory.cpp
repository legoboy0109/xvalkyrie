#include "runtime/common/runtime.hpp"
#include "runtime/libs/xmem/xmem.hpp"
#include <catch2/catch.hpp>
#include <windows.h>

// The console's physical pages as a title of the GDK reaches them, through xmem.dll.
namespace {
using namespace xv::runtime;

template <class Function> Function *xmem(const char *name) {
    static Registry registry = [] {
        Registry made;
        modules::install_xmem(made);
        return made;
    }();
    auto *const found = std::string_view(name).starts_with("XMem") ? registry.find("xmem.dll", name)
                                                                   : registry.find_api(name);
    REQUIRE(found);
    return reinterpret_cast<Function *>(found);
}
} // namespace

// A title keeps the numbers it is given without their low four bits and maps the pages by what
// is left. Each page still has to be a page of its own.
TEST_CASE("a physical page's number is that of its first 4 KiB frame") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16, count = 20;
    ULONG_PTR pages[count]{}, got = count;
    REQUIRE(xmem<BOOL WINAPI(ULONGLONG, ULONG_PTR *, ULONG_PTR *)>("XMemAllocatePhysicalPages")(
        0, &got, pages));
    REQUIRE(got == count);
    for (const auto number : pages)
        CHECK(number % 16 == 0);

    auto *const base = static_cast<std::uint8_t *>(
        xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc")(
            nullptr, count * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    REQUIRE(base);
    void *addresses[count];
    ULONG_PTR kept[count];
    for (std::size_t i = 0; i < count; ++i) {
        addresses[i] = base + i * page;
        kept[i] = pages[i] >> 4 << 4;
    }
    const auto scatter =
        xmem<BOOL WINAPI(void **, ULONG_PTR, ULONG_PTR *)>("XMemMapPhysicalPagesScatter");
    REQUIRE(scatter(addresses, count, kept));
    for (std::size_t i = 0; i < count; ++i)
        base[i * page] = static_cast<std::uint8_t>(i + 1);
    for (std::size_t i = 0; i < count; ++i)
        CHECK(base[i * page] == i + 1);

    CHECK(scatter(addresses, count, nullptr));
    CHECK(xmem<BOOL WINAPI(ULONG_PTR, ULONG_PTR *)>("XMemFreePhysicalPages")(count, pages));
    CHECK(xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree")(base, 0, MEM_RELEASE));
}

// A heap the GPU maps pages into shows the memory of the pool they are mapped in, writes either
// way included, and nothing once they are unmapped again.
TEST_CASE("pages mapped from a pool into a heap show the pool's memory") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16, count = 4;
    ULONG_PTR pages[count]{}, got = count;
    REQUIRE(xmem<BOOL WINAPI(ULONGLONG, ULONG_PTR *, ULONG_PTR *)>("XMemAllocatePhysicalPages")(
        0, &got, pages));
    const auto reserve = [] {
        return static_cast<std::uint8_t *>(
            xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc")(
                nullptr, count * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    };
    auto *const pool = reserve();
    auto *const heap = reserve();
    REQUIRE(pool);
    REQUIRE(heap);
    REQUIRE(xmem<void * WINAPI(void *, ULONG_PTR, ULONG_PTR *)>("XMemMapPhysicalPages")(
        pool, count - 1, pages));
    pool[page + 5] = 42;

    const auto at = [](const void *address) { return reinterpret_cast<std::uintptr_t>(address); };
    CHECK(modules::map_alias(at(heap), at(pool + page), 2 * page));
    CHECK(heap[5] == 42);
    heap[page] = 7;
    CHECK(pool[2 * page] == 7);
    CHECK(modules::other_views(at(pool + page), at(pool + page + 1)).size() == 1);
    // a page of the pool nothing is mapped at
    CHECK_FALSE(modules::map_alias(at(heap), at(pool + (count - 1) * page), page));

    CHECK(modules::map_alias(at(heap), 0, 2 * page));
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(heap, &info, sizeof info));
    CHECK(info.State != MEM_COMMIT);
    CHECK(modules::other_views(at(pool + page), at(pool + page + 1)).empty());

    const auto free = xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree");
    CHECK(free(heap, 0, MEM_RELEASE));
    CHECK(free(pool, 0, MEM_RELEASE));
    CHECK(xmem<BOOL WINAPI(ULONG_PTR, ULONG_PTR *)>("XMemFreePhysicalPages")(count, pages));
}

// Page number 0 is none: no page is given out with it, and mapping it at an address unmaps
// what is there, which a title does to clear addresses it lets go of.
TEST_CASE("page number 0 unmaps an address") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16, count = 2;
    ULONG_PTR pages[count]{}, got = count;
    REQUIRE(xmem<BOOL WINAPI(ULONGLONG, ULONG_PTR *, ULONG_PTR *)>("XMemAllocatePhysicalPages")(
        0, &got, pages));
    for (const auto number : pages)
        CHECK(number != 0);
    auto *const base = static_cast<std::uint8_t *>(
        xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc")(
            nullptr, count * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    REQUIRE(base);
    void *addresses[count] = {base, base + page};
    const auto scatter =
        xmem<BOOL WINAPI(void **, ULONG_PTR, ULONG_PTR *)>("XMemMapPhysicalPagesScatter");
    REQUIRE(scatter(addresses, count, pages));
    base[page] = 1;
    ULONG_PTR cleared[count] = {pages[0], 0};
    REQUIRE(scatter(addresses, count, cleared));
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(base + page, &info, sizeof info));
    CHECK(info.State != MEM_COMMIT);
    CHECK(scatter(addresses, count, nullptr));
    CHECK(xmem<BOOL WINAPI(ULONG_PTR, ULONG_PTR *)>("XMemFreePhysicalPages")(count, pages));
    CHECK(xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree")(base, 0, MEM_RELEASE));
}

TEST_CASE(
    "XMemGetWorkingSetStatistics initializes all 120 bytes and XMemSetOption takes a pointer") {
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
    WorkingSet stats;
    std::memset(&stats, 0xcc, sizeof stats);
    REQUIRE(xmem<BOOL WINAPI(DWORD, WorkingSet *)>("XMemGetWorkingSetStatistics")(0, &stats));
    CHECK(stats.game_limit > 0);
    CHECK(stats.game_used <= stats.game_limit);
    CHECK(stats.game_used_peak >= stats.game_used);
    CHECK(stats.kernel_pool_used == 0);
    CHECK(stats.direct_storage_used == 0);
    CHECK(stats.reserved[0] == 0);
    CHECK(stats.reserved[1] == 0);

    struct XMemOption {
        std::uint32_t option;
        std::uint64_t value;
    };
    static_assert(sizeof(XMemOption) == 16);
    const XMemOption opt{1, 1};
    xmem<void WINAPI(const XMemOption *)>("XMemSetOption")(&opt);

    void *graphics_nc = xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>(
        "XMemVirtualAlloc")(nullptr, 0x10000, MEM_RESERVE | MEM_COMMIT, 0, 0x40000);
    REQUIRE(graphics_nc != nullptr);
    static_cast<std::uint8_t *>(graphics_nc)[0] = 99;
    CHECK(static_cast<std::uint8_t *>(graphics_nc)[0] == 99);
    CHECK(xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree")(graphics_nc, 0, MEM_RELEASE));
}

TEST_CASE("large reservations split placeholders lazily and split multi-page views cleanly") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16;
    constexpr std::size_t reserve_bytes = 2ull << 30;
    const auto valloc =
        xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc");
    const auto vfree = xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree");

    auto *const base = static_cast<std::uint8_t *>(
        valloc(nullptr, reserve_bytes, MEM_RESERVE | large_pages, 0, PAGE_NOACCESS));
    REQUIRE(base);

    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(base, &info, sizeof info));
    CHECK(info.State == MEM_RESERVE);
    CHECK(info.RegionSize == reserve_bytes);

    constexpr std::size_t mid_offset = 512ull << 20;
    constexpr std::size_t commit_bytes = 4 * page;
    REQUIRE(valloc(base + mid_offset, commit_bytes, MEM_COMMIT, 0, PAGE_READWRITE) ==
            base + mid_offset);

    REQUIRE(VirtualQuery(base, &info, sizeof info));
    CHECK(info.State == MEM_RESERVE);
    CHECK(info.RegionSize == mid_offset);

    REQUIRE(VirtualQuery(base + mid_offset, &info, sizeof info));
    CHECK(info.State == MEM_COMMIT);
    CHECK(info.RegionSize == commit_bytes);

    REQUIRE(VirtualQuery(base + mid_offset + commit_bytes, &info, sizeof info));
    CHECK(info.State == MEM_RESERVE);
    CHECK(info.RegionSize == reserve_bytes - mid_offset - commit_bytes);

    for (std::size_t i = 0; i < 4; ++i)
        base[mid_offset + i * page + 17] = static_cast<std::uint8_t>(0xa0 + i);

    REQUIRE(vfree(base + mid_offset + page, page, MEM_DECOMMIT));
    CHECK(base[mid_offset + 17] == 0xa0);
    CHECK(base[mid_offset + 2 * page + 17] == 0xa2);
    CHECK(base[mid_offset + 3 * page + 17] == 0xa3);
    REQUIRE(VirtualQuery(base + mid_offset + page, &info, sizeof info));
    CHECK(info.State != MEM_COMMIT);

    REQUIRE(valloc(base + mid_offset, commit_bytes, MEM_COMMIT, 0, PAGE_READWRITE) ==
            base + mid_offset);
    CHECK(base[mid_offset + 17] == 0xa0);
    CHECK(base[mid_offset + page + 17] == 0);
    CHECK(base[mid_offset + 2 * page + 17] == 0xa2);

    REQUIRE(vfree(base, 0, MEM_RELEASE));
    REQUIRE(VirtualQuery(base, &info, sizeof info));
    CHECK(info.State == MEM_FREE);
}

TEST_CASE("contiguous scatter mappings, VirtualProtect across scatter views, and coalesced "
          "other_views") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16, count = 8;
    ULONG_PTR pages[count]{}, got = count;
    REQUIRE(xmem<BOOL WINAPI(ULONGLONG, ULONG_PTR *, ULONG_PTR *)>("XMemAllocatePhysicalPages")(
        0, &got, pages));
    REQUIRE(got == count);

    const auto valloc =
        xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc");
    const auto vfree = xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree");
    const auto vprot = xmem<BOOL WINAPI(void *, SIZE_T, DWORD, DWORD *)>("VirtualProtect");
    const auto scatter =
        xmem<BOOL WINAPI(void **, ULONG_PTR, ULONG_PTR *)>("XMemMapPhysicalPagesScatter");

    auto *const primary = static_cast<std::uint8_t *>(
        valloc(nullptr, count * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    auto *const alias = static_cast<std::uint8_t *>(
        valloc(nullptr, count * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    REQUIRE(primary);
    REQUIRE(alias);

    void *primary_addrs[count];
    for (std::size_t i = 0; i < count; ++i)
        primary_addrs[i] = primary + i * page;
    REQUIRE(scatter(primary_addrs, count, pages));

    bool all_consecutive = true;
    for (std::size_t i = 1; i < count; ++i)
        all_consecutive &= (pages[i] == pages[i - 1] + 16);
    if (all_consecutive) {
        MEMORY_BASIC_INFORMATION info{};
        REQUIRE(VirtualQuery(primary, &info, sizeof info));
        CHECK(info.State == MEM_COMMIT);
        CHECK(info.RegionSize == count * page);
    }

    const auto at = [](const void *p) { return reinterpret_cast<std::uintptr_t>(p); };
    REQUIRE(modules::map_alias(at(alias), at(primary), count * page));
    const auto other = modules::other_views(at(primary), at(primary + count * page));
    REQUIRE(other.size() == 1);
    CHECK(other[0].first == at(alias));
    CHECK(other[0].second == at(alias + count * page));

    ULONG_PTR reversed[count];
    for (std::size_t i = 0; i < count; ++i)
        reversed[i] = pages[count - 1 - i];
    REQUIRE(scatter(primary_addrs, count, reversed));
    for (std::size_t i = 0; i < count; ++i)
        primary[i * page] = static_cast<std::uint8_t>(i + 10);

    DWORD prev = 0;
    REQUIRE(vprot(primary, count * page, PAGE_READONLY, &prev));
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(primary + 3 * page, &info, sizeof info));
    CHECK((info.Protect & 0xff) == PAGE_READONLY);
    REQUIRE(vprot(primary, count * page, PAGE_READWRITE, &prev));

    for (std::size_t i = 0; i < count; ++i)
        CHECK(primary[i * page] == static_cast<std::uint8_t>(i + 10));

    CHECK(vfree(alias, 0, MEM_RELEASE));
    CHECK(vfree(primary, 0, MEM_RELEASE));
    CHECK(xmem<BOOL WINAPI(ULONG_PTR, ULONG_PTR *)>("XMemFreePhysicalPages")(count, pages));
}

TEST_CASE("title_memory_section isolates guarded neighbor pages and consolidates mixed regions") {
    constexpr DWORD large_pages = 0x20000000;
    constexpr std::size_t page = 1 << 16, count = 12;
    ULONG_PTR pages[count]{}, got = count;
    REQUIRE(xmem<BOOL WINAPI(ULONGLONG, ULONG_PTR *, ULONG_PTR *)>("XMemAllocatePhysicalPages")(
        0, &got, pages));
    REQUIRE(got == count);

    const auto valloc =
        xmem<void * WINAPI(void *, SIZE_T, DWORD, ULONGLONG, DWORD)>("XMemVirtualAlloc");
    const auto vfree = xmem<BOOL WINAPI(void *, SIZE_T, DWORD)>("VirtualFree");

    auto *const base = static_cast<std::uint8_t *>(
        valloc(nullptr, 16 * page, MEM_RESERVE | large_pages, 0, PAGE_READWRITE));
    REQUIRE(base);
    REQUIRE(xmem<void * WINAPI(void *, ULONG_PTR, ULONG_PTR *)>("XMemMapPhysicalPages")(
                base, count, pages) == base);

    for (std::size_t i = 0; i < count; ++i)
        *reinterpret_cast<std::uint32_t *>(base + i * page) =
            static_cast<std::uint32_t>(0x1000 + i);

    DWORD old_prot = 0;
    REQUIRE(VirtualProtect(base + 6 * page + 4096, 4096, PAGE_READONLY, &old_prot));

    modules::SectionSpan span{};
    const auto addr = reinterpret_cast<std::uintptr_t>(base);
    REQUIRE(modules::title_memory_section(addr, span));
    CHECK(span.section != nullptr);
    CHECK(span.contiguous == 6 * page);
    CHECK(*reinterpret_cast<std::uint32_t *>(base) == 0x1000u);
    CHECK(*reinterpret_cast<std::uint32_t *>(base + 5 * page) == 0x1005u);

    MEMORY_BASIC_INFORMATION guard_info{};
    REQUIRE(VirtualQuery(base + 6 * page + 4096, &guard_info, sizeof guard_info));
    CHECK((guard_info.Protect & 0xff) == PAGE_READONLY);

    auto retired_ids = std::make_shared<std::vector<std::uint64_t>>();
    std::weak_ptr<std::vector<std::uint64_t>> weak_retired = retired_ids;
    modules::on_section_released([weak_retired](std::uint64_t id) {
        if (auto live = weak_retired.lock())
            live->push_back(id);
    });

    REQUIRE(modules::consolidate_title_memory(addr, 16 * page));
    modules::SectionSpan consolidated{};
    REQUIRE(modules::title_memory_section(addr, consolidated));
    CHECK(consolidated.contiguous == 16 * page);
    CHECK(std::find(retired_ids->begin(), retired_ids->end(), span.id) != retired_ids->end());

    for (std::size_t i = 0; i < count; ++i)
        CHECK(*reinterpret_cast<std::uint32_t *>(base + i * page) ==
              static_cast<std::uint32_t>(0x1000 + i));

    REQUIRE(VirtualQuery(base + 6 * page + 4096, &guard_info, sizeof guard_info));
    CHECK((guard_info.Protect & 0xff) == PAGE_READONLY);

    REQUIRE(VirtualProtect(base + 6 * page + 4096, 4096, PAGE_READWRITE, &old_prot));
    CHECK(vfree(base, 0, MEM_RELEASE));
    CHECK(xmem<BOOL WINAPI(ULONG_PTR, ULONG_PTR *)>("XMemFreePhysicalPages")(count, pages));
}
