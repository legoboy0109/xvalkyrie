#include "runtime/common/runtime.hpp"
#include "runtime/libs/xfrontpaneldisplay/xfrontpaneldisplay.hpp"
#include <atomic>
#include <cstdint>
#include <windows.h>

namespace xv::runtime::modules {
namespace {
std::atomic<std::uint32_t> light_states{0};

bool WINAPI front_panel_supported() { return false; }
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
HRESULT WINAPI front_panel_buttons(std::uint32_t *buttons) {
    if (!buttons)
        return E_POINTER;
    *buttons = 0;
    return S_OK;
}
HRESULT WINAPI front_panel_get_lights(std::uint32_t *lights) {
    if (!lights)
        return E_POINTER;
    *lights = light_states.load();
    return S_OK;
}
HRESULT WINAPI front_panel_set_lights(std::uint32_t lights) {
    light_states.store(lights & 0x1fu);
    return S_OK;
}
HRESULT WINAPI front_panel_set_display_name(const char *) { return S_OK; }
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
    add("XFrontPanelGetButtonStates", &front_panel_buttons);
    add("XFrontPanelGetLightStates", &front_panel_get_lights);
    add("XFrontPanelSetLightStates", &front_panel_set_lights);
    add("XFrontPanelSetDisplayName", &front_panel_set_display_name);
}
} // namespace xv::runtime::modules
