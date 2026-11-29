#include "runtime/common/runtime.hpp"
#include "runtime/libs/pixevt/pixevt.hpp"
#include <cstddef>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
HRESULT WINAPI succeeded() { return S_OK; }
HRESULT WINAPI configure_counters(UINT, UINT, UINT, UINT) { return S_OK; }
UINT64 WINAPI zero() { return 0; }
void WINAPI report_counter(const wchar_t *, float) {}
HRESULT WINAPI set_affinity_mask(DWORD_PTR) { return S_OK; }
void WINAPI set_performance_context(void *, const char **, ULONG32) {}
void WINAPI record_memory_event(USHORT, void *, std::size_t, UINT64) {}

HRESULT WINAPI get_power_metrics(float *metrics) {
    if (!metrics)
        return E_INVALIDARG;
    for (int i = 0; i < 4; ++i)
        metrics[i] = 0.0f;
    return S_OK;
}

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_pixevt(Registry &registry) {
    for (const auto *name :
         {"ConfigurePMCs", "ConfigureNBPMCs", "ConfigureL2IPMCs", "ConfigureL3PMCs"})
        registry.add("pixevt.dll", name, erase(configure_counters));
    for (const auto *name : {"PIXBeginCapture", "PIXBeginCapture2", "PIXEndCapture"})
        registry.add("pixevt.dll", name, erase(succeeded));
    for (const auto *name :
         {"PIXEventsReplaceBlock", "PIXGetCaptureState", "GetCaptureControlState",
          "RegisterForCaptureControl", "UnregisterForCaptureControl", "SetCaptureCallgraphState",
          "SetCaptureFunctionDetailsState", "SetCaptureFunctionSummaryState",
          "SetCaptureInstructionTraceState"})
        registry.add("pixevt.dll", name, erase(zero));
    registry.add("pixevt.dll", "PIXReportCounter", erase(report_counter));
    registry.add("pixevt.dll", "PIXGetPowerMetrics", erase(get_power_metrics));
    registry.add("pixevt.dll", "PIXSetPerformanceContext", erase(set_performance_context));
    registry.add("pixevt.dll", "PIXSetLinkWorkerThreadAffinityMask", erase(set_affinity_mask));
    for (const auto *name : {"PIXRecordMemoryAllocationEvent", "PIXRecordMemoryFreeEvent"})
        registry.add("pixevt.dll", name, erase(record_memory_event));
}
} // namespace xv::runtime::modules
