#include "runtime/durango/runtime.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/acphal/acphal.hpp"
#include "runtime/libs/chad/chad.hpp"
#include "runtime/libs/combase/combase.hpp"
#include "runtime/libs/d3d11_x/d3d11_x.hpp"
#include "runtime/libs/dstorage_xs/dstorage_xs.hpp"
#include "runtime/libs/dxcompiler_x/dxcompiler_x.hpp"
#include "runtime/libs/etwplus/etwplus.hpp"
#include "runtime/libs/gameinput/gameinput.hpp"
#include "runtime/libs/kernelx/kernelx.hpp"
#include "runtime/libs/kernelx/kernelx_window.hpp"
#include "runtime/libs/lamparray/lamparray.hpp"
#include "runtime/libs/mfplat/mfplat.hpp"
#include "runtime/libs/mmdevapi/mmdevapi.hpp"
#include "runtime/libs/pixevt/pixevt.hpp"
#include "runtime/libs/toolhelpx/toolhelpx.hpp"
#include "runtime/libs/winhttp/winhttp.hpp"
#include "runtime/libs/xaudio2_9/xaudio2_9.hpp"
#include "runtime/libs/xfrontpaneldisplay/xfrontpaneldisplay.hpp"
#include "runtime/libs/xg_x/xg_x.hpp"
#include "runtime/libs/xgameruntime/xgameruntime.hpp"
#include "runtime/libs/xmem/xmem.hpp"

namespace xv::runtime::durango {
void install(Registry &registry) {
    registry.forward("kernelx.dll", "kernel32.dll");
    registry.forward("combase.dll", "combase.dll");
    registry.forward("ws2_32.dll", "ws2_32.dll");
    modules::install_network(registry);
    registry.forward("oleaut32.dll", "oleaut32.dll");
    for (const auto *set :
         {"api-ms-win-core-winrt-string-l1-1-0.dll", "api-ms-win-core-winrt-l1-1-0.dll",
          "api-ms-win-core-winrt-error-l1-1-0.dll", "api-ms-win-core-winrt-error-l1-1-1.dll",
          "api-ms-win-core-com-l1-1-0.dll", "api-ms-win-core-com-l1-1-1.dll"})
        registry.forward(set, "combase.dll");
    registry.forward("d3dcompiler_47.dll", "d3dcompiler_47.dll");
    registry.forward("d3dcompiler_46.dll", "d3dcompiler_47.dll");
    install_kernelx(registry);
    modules::install_kernel(registry, Target::durango);
    modules::install_window(registry);
    modules::install_gameruntime(registry);
    modules::install_gameinput(registry);
    modules::install_xmem(registry);
    modules::install_xaudio2(registry);
    modules::install_front_panel(registry);
    modules::install_lamparray(registry);
    modules::install_shader_compiler(registry, "dxcompiler_x.dll");
    modules::install_mmdevapi(registry);
    modules::install_mfplat_durango(registry);
    modules::install_pixevt(registry);
    install_toolhelpx(registry);
    install_etwplus(registry);
    modules::install_dstorage(registry, "dstorage_x.dll");
    modules::install_acphal(registry);
    modules::install_chad(registry);
    modules::install_xg(registry, "xg_x.dll");
    install_winrt(registry);
    install_d3d11x(registry);
    registry.alias("d3d11.dll", "d3d11_x.dll");
}
} // namespace xv::runtime::durango
