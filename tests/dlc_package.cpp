#include "runtime/libs/combase/combase_dlc.hpp"
#include <catch2/catch.hpp>
#include <cstdint>
#include <string>
#include <unknwn.h>
#include <windows.h>
#include <winstring.h>

namespace {
using namespace xv;
// a method of the package by its number, as a title calls it
template <class... Arguments>
HRESULT call(void *package, std::size_t method, Arguments... arguments) {
    auto *const *const vtable = *static_cast<void *const *const *>(package);
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE *)(void *, Arguments...)>(vtable[method])(
        package, arguments...);
}
std::wstring text_of(void *package, std::size_t method) {
    HSTRING string = nullptr;
    REQUIRE(call(package, method, &string) == S_OK);
    UINT32 length = 0;
    const auto *const text = WindowsGetStringRawBuffer(string, &length);
    std::wstring result(text, length);
    WindowsDeleteString(string);
    return result;
}
bool mounted(void *package) {
    std::uint8_t is = 0xcc;
    REQUIRE(call(package, 11, &is) == S_OK);
    REQUIRE(is <= 1);
    return is != 0;
}
void release(void *package) { static_cast<IUnknown *>(package)->Release(); }
} // namespace

TEST_CASE("an add-on is known by its ID and is licensed", "[dlc]") {
    auto *const package =
        runtime::durango::winrt::dlc_package({"81d3e108-6ddb-497a-aa09-dc58705b84c3", {}});
    CHECK(text_of(package, 8) == L"81d3e108-6ddb-497a-aa09-dc58705b84c3");
    std::uint8_t trial = 0xcc, licensed = 0xcc;
    REQUIRE(call(package, 19, &trial, &licensed) == S_OK);
    CHECK(trial == 0);
    CHECK(licensed == 1);
    CHECK_FALSE(mounted(package)); // and one without files is never mounted
    release(package);
}

TEST_CASE("an add-on with files is mounted where it was unpacked", "[dlc]") {
    const std::filesystem::path folder = L"D:\\Add ons\\Island\\Mount";
    auto *const package = runtime::durango::winrt::dlc_package({"island", folder});
    CHECK_FALSE(mounted(package));
    // mounting it says where, and from then on it is mounted and says so again
    CHECK(text_of(package, 17) == folder.wstring());
    CHECK(mounted(package));
    CHECK(text_of(package, 10) == folder.wstring());
    // the event a title registers for once it is mounted: a token each
    std::int64_t first = 0, second = 0;
    void *const handler = &first;
    REQUIRE(call(package, 20, handler, &first) == S_OK);
    REQUIRE(call(package, 20, handler, &second) == S_OK);
    CHECK(first != 0);
    CHECK(first != second);
    release(package);
}
