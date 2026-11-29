#include "runtime/common/runtime.hpp"
#include "runtime/libs/lamparray/lamparray.hpp"
#include <atomic>
#include <cstdint>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
std::atomic<std::uint64_t> tokens{0};

HRESULT WINAPI register_callback(void *callback, void *, std::uint64_t *token) {
    if (token)
        *token = 0;
    if (!callback || !token)
        return E_INVALIDARG;
    *token = ++tokens;
    return S_OK;
}

HRESULT WINAPI register_status_callback(void *callback, std::uint32_t, void *,
                                        std::uint64_t *token) {
    if (token)
        *token = 0;
    if (!callback || !token)
        return E_INVALIDARG;
    *token = ++tokens;
    return S_OK;
}

bool WINAPI unregister_callback(std::uint64_t token, std::uint64_t) { return token != 0; }

HRESULT WINAPI set_worker_affinity(std::uint64_t) { return S_OK; }

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_lamparray(Registry &registry) {
    const std::pair<const char *, void *> functions[] = {
        {"RegisterLampArrayCallback", erase(register_callback)},
        {"RegisterLampArrayStatusCallback", erase(register_status_callback)},
        {"UnregisterLampArrayCallback", erase(unregister_callback)},
        {"TrySetLampArrayWorkerThreadAffinityMask", erase(set_worker_affinity)}};
    for (const auto &[name, function] : functions)
        registry.add("lamparray.dll", name, function);
}
} // namespace xv::runtime::modules
