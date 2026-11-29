#include "runtime/common/runtime.hpp"
#include "runtime/libs/toolhelpx/toolhelpx.hpp"
#include "runtime/libs/winhttp/winhttp_achievements.hpp"
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <windows.h>

namespace xv::runtime::durango {
namespace {
HRESULT WINAPI succeeded() { return S_OK; }
HRESULT WINAPI not_implemented() { return E_NOTIMPL; }
HRESULT WINAPI configure_counters(UINT, UINT, UINT, UINT) { return S_OK; }
UINT64 WINAPI zero() { return 0; }
void WINAPI report_counter(const wchar_t *, float) {}
std::uint64_t ignored() { return 0; }

ULONG WINAPI etx_register(const void *, std::uint64_t *handle) {
    if (handle)
        *handle = 1;
    return 0;
}
ULONG WINAPI etx_event_write(const void *event_desc, const void *, std::uint64_t, ULONG,
                             const void *) {
    if (event_desc && detail::in_title(event_desc)) {
        const auto *const name_ptr =
            *reinterpret_cast<const char *const *>(static_cast<const char *>(event_desc) + 0x10);
        if (name_ptr && detail::in_title(name_ptr)) {
            std::size_t len = 0;
            while (len < 96 && name_ptr[len] >= 0x20 && name_ptr[len] < 0x7f)
                ++len;
            if (len > 0 && name_ptr[len] == '\0')
                modules::record_game_event(std::string_view(name_ptr, len), {}, {});
        }
    }
    return 0;
}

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
    for (const auto *name : {"ConfigurePMCs", "ConfigureNBPMCs", "ConfigureL2IPMCs"})
        registry.add("pixevt.dll", name, erase(configure_counters));
    for (const auto *name : {"PIXBeginCapture", "PIXEndCapture"})
        registry.add("pixevt.dll", name, erase(succeeded));
    for (const auto *name :
         {"PIXEventsReplaceBlock", "PIXGetCaptureState", "GetCaptureControlState",
          "RegisterForCaptureControl", "UnregisterForCaptureControl", "SetCaptureCallgraphState",
          "SetCaptureFunctionDetailsState", "SetCaptureFunctionSummaryState",
          "SetCaptureInstructionTraceState"})
        registry.add("pixevt.dll", name, erase(zero));
    registry.add("pixevt.dll", "PIXReportCounter", erase(report_counter));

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

    registry.add("etwplus.dll", "EtxRegister", erase(etx_register));
    registry.add("etwplus.dll", "EtxEventWrite", erase(etx_event_write));
    for (const auto *name : {"EtxUnregister", "EtxFillCommonFields_v7"})
        registry.add("etwplus.dll", name, erase(ignored));
}
} // namespace xv::runtime::durango
