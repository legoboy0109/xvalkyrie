#include "runtime/common/runtime.hpp"
#include "runtime/libs/etwplus/etwplus.hpp"
#include "runtime/libs/winhttp/winhttp_achievements.hpp"
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <windows.h>

namespace xv::runtime::durango {
namespace {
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

template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void install_etwplus(Registry &registry) {
    registry.add("etwplus.dll", "EtxRegister", erase(etx_register));
    registry.add("etwplus.dll", "EtxEventWrite", erase(etx_event_write));
    for (const auto *name : {"EtxUnregister", "EtxFillCommonFields_v7"})
        registry.add("etwplus.dll", name, erase(ignored));
}
} // namespace xv::runtime::durango
