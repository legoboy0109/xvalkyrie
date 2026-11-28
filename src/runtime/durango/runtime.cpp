#include "runtime/durango/runtime.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/modules/achievements.hpp"
#include "runtime/modules/acphal.hpp"
#include "runtime/modules/gameinput.hpp"
#include "runtime/modules/gameruntime.hpp"
#include "runtime/modules/kernel.hpp"
#include "runtime/modules/memory.hpp"
#include "runtime/modules/network.hpp"
#include "runtime/modules/system.hpp"
#include "runtime/modules/window.hpp"
#include "runtime/modules/xg.hpp"
#include <cstdint>
#include <initializer_list>

namespace xv::runtime::durango {
namespace {
// Never called with anything we use and returns "success" for every signature.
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
} // namespace

void install(Registry &registry) {
    // kernelx.dll is the ERA kernel32: Win32 names plus a few of its own (kernelx.cpp)
    registry.forward("kernelx.dll", "kernel32.dll");
    // ERA titles are WinRT applications and use more of these than the GDK allows
    registry.forward("combase.dll", "combase.dll");
    registry.forward("ws2_32.dll", "ws2_32.dll");
    modules::install_network(registry);
    registry.forward("oleaut32.dll", "oleaut32.dll");
    // the same functions by their API sets, which the title's own WinRT DLLs import
    for (const auto *set :
         {"api-ms-win-core-winrt-string-l1-1-0.dll", "api-ms-win-core-winrt-l1-1-0.dll",
          "api-ms-win-core-winrt-error-l1-1-0.dll", "api-ms-win-core-winrt-error-l1-1-1.dll",
          "api-ms-win-core-com-l1-1-0.dll", "api-ms-win-core-com-l1-1-1.dll"})
        registry.forward(set, "combase.dll");
    // the shader compiler is the desktop one
    registry.forward("d3dcompiler_47.dll", "d3dcompiler_47.dll");
    registry.forward("d3dcompiler_46.dll", "d3dcompiler_47.dll");
    install_kernelx(registry);
    // what an Xbox One GDK title has in common with a Series one
    modules::install_kernel(registry, Target::durango);
    modules::install_window(registry);
    modules::install_gameruntime(registry);
    modules::install_gameinput(registry);
    modules::install_xmem(registry);
    modules::install_xaudio2(registry);
    modules::install_front_panel(registry);
    modules::install_shader_compiler(registry, "dxcompiler_x.dll");
    install_system(registry);
    modules::install_acphal(registry);
    modules::install_xg(registry, "xg_x.dll");
    install_winrt(registry);
    install_d3d11x(registry);
    // what the first kits called d3d11_x.dll
    registry.alias("d3d11.dll", "d3d11_x.dll");
    registry.add("etwplus.dll", "EtxRegister", reinterpret_cast<void *>(&etx_register));
    registry.add("etwplus.dll", "EtxEventWrite", reinterpret_cast<void *>(&etx_event_write));
    for (const auto *name : {"EtxUnregister", "EtxFillCommonFields_v7"})
        registry.add("etwplus.dll", name, reinterpret_cast<void *>(&ignored));
}
} // namespace xv::runtime::durango
