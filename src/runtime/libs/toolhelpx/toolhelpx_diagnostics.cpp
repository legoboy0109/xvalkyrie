#include "runtime/common/runtime.hpp"
#include "runtime/libs/toolhelpx/toolhelpx.hpp"
#include <cstdlib>
#include <string>
#include <windows.h>

namespace xv::runtime::durango {
namespace {
HRESULT WINAPI not_implemented() { return E_NOTIMPL; }

using SymbolCallback = BOOL (*)(void *, ULONG_PTR, HRESULT, const wchar_t *, ULONG);
HRESULT WINAPI get_symbol_from_address(int, DWORD count, ULONG_PTR *addresses,
                                       SymbolCallback callback, void *context) {
    if (!addresses || !callback)
        return E_INVALIDARG;
    for (DWORD i = 0; i < count; ++i) {
        const auto location = detail::guest_location(reinterpret_cast<void *>(addresses[i]));
        const auto plus = location.find('+');
        const std::wstring name(location.begin(),
                                location.begin() + (plus == std::string::npos ? 0 : plus));
        const auto offset =
            plus == std::string::npos ? 0 : std::strtoul(location.c_str() + plus + 3, nullptr, 16);
        if (!callback(context, addresses[i], name.empty() ? E_FAIL : S_OK, name.c_str(),
                      static_cast<ULONG>(offset)))
            break;
    }
    return S_OK;
}
BOOL WINAPI query_system_hardware_info() {
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_toolhelpx(Registry &registry) {
    registry.forward("toolhelpx.dll", "kernel32.dll");
    registry.add("toolhelpx.dll", "GetSymbolFromAddress", erase(get_symbol_from_address));
    registry.add("toolhelpx.dll", "GetSourceLineFromAddress", erase(not_implemented));
    registry.add(
        "toolhelpx.dll", "MiniDumpWriteDump",
        erase(+[](HANDLE, DWORD, HANDLE, int, void *, void *, void *) -> BOOL { return FALSE; }));
    registry.add("toolhelpx.dll", "QuerySystemHardwareInfo", erase(query_system_hardware_info));
    for (const auto *name :
         {"K32EnumProcessModules", "K32GetModuleBaseNameA", "K32GetModuleInformation"})
        if (auto *const function = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name))
            registry.add("toolhelpx.dll", name, reinterpret_cast<void *>(function));
}
} // namespace xv::runtime::durango
