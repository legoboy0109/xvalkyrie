#include "runtime/common/runtime.hpp"
#include "runtime/libs/xfrontpaneldisplay/xfrontpaneldisplay.hpp"
#include <cstdint>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
bool WINAPI front_panel_supported() { return false; }
HRESULT WINAPI front_panel_absent() { return E_NOTIMPL; }
HRESULT WINAPI front_panel_dimensions(std::uint32_t *height, std::uint32_t *width) {
    if (!height || !width)
        return E_POINTER;
    *height = 64;
    *width = 256;
    return S_OK;
}
HRESULT WINAPI front_panel_format(std::uint32_t *format) {
    if (!format)
        return E_POINTER;
    *format = 61; // DXGI_FORMAT_R8_UNORM
    return S_OK;
}
HRESULT WINAPI front_panel_present(std::uint32_t, const std::uint8_t *) { return S_OK; }
} // namespace

void install_front_panel(Registry &registry) {
    const char *const module = "xfrontpaneldisplay.dll";
    const auto add = [&](const char *name, auto *function) {
        registry.add(module, name, reinterpret_cast<void *>(function));
    };
    add("XFrontPanelIsSupported", &front_panel_supported);
    add("XFrontPanelGetScreenDimensions", &front_panel_dimensions);
    add("XFrontPanelGetScreenPixelFormat", &front_panel_format);
    add("XFrontPanelPresentBuffer", &front_panel_present);
    for (const auto *name : {"XFrontPanelGetButtonStates", "XFrontPanelGetLightStates",
                             "XFrontPanelSetLightStates", "XFrontPanelSetDisplayName"})
        add(name, &front_panel_absent);
}
} // namespace xv::runtime::modules
