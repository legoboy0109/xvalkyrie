#include "runtime/scarlett/runtime.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/acphal/acphal.hpp"
#include "runtime/libs/chad/chad.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#include "runtime/libs/dstorage_xs/dstorage_xs.hpp"
#include "runtime/libs/dxcompiler_x/dxcompiler_x.hpp"
#include "runtime/libs/gameinput/gameinput.hpp"
#include "runtime/libs/kernelx/kernelx.hpp"
#include "runtime/libs/kernelx/kernelx_watchdog.hpp"
#include "runtime/libs/kernelx/kernelx_window.hpp"
#include "runtime/libs/lamparray/lamparray.hpp"
#include "runtime/libs/mfplat/mfplat.hpp"
#include "runtime/libs/mmdevapi/mmdevapi.hpp"
#include "runtime/libs/pixevt/pixevt.hpp"
#include "runtime/libs/winhttp/winhttp.hpp"
#include "runtime/libs/xaudio2_9/xaudio2_9.hpp"
#include "runtime/libs/xfrontpaneldisplay/xfrontpaneldisplay.hpp"
#include "runtime/libs/xg_x/xg_x.hpp"
#include "runtime/libs/xgameruntime/xgameruntime.hpp"
#include "runtime/libs/xmem/xmem.hpp"

namespace xv::runtime::scarlett {
void install(Registry &registry) {
    modules::frame_watchdog();
    modules::install_kernel(registry, Target::scarlett);
    modules::install_window(registry);
    modules::install_gameruntime(registry);
    modules::install_gameinput(registry);
    modules::install_xmem(registry);
    modules::install_acphal(registry);
    modules::install_chad(registry);
    modules::install_xaudio2(registry);
    modules::install_front_panel(registry);
    modules::install_lamparray(registry);
    registry.forward("ws2_32.dll", "ws2_32.dll");
    modules::install_network(registry);
    modules::install_mmdevapi(registry);
    modules::install_mfplat_scarlett(registry);
    modules::install_pixevt(registry);
    modules::install_dstorage(registry);
    modules::install_shader_compiler(registry, "dxcompiler_xs.dll");
    modules::install_shader_compiler(registry, "xdxcompiler_xs.dll");
    modules::install_xg(registry, "xg_xs.dll");
    modules::d3d12x::install(registry, "d3d12_xs.dll", Target::scarlett);
}
} // namespace xv::runtime::scarlett
