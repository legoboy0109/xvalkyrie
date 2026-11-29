#include "backends/graphics/backend.hpp"
#include "host/files.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <system_error>

namespace xv::graphics {
namespace {
#ifdef _WIN32
std::atomic<Backend> selected{Backend::d3d11};
#else
std::atomic<Backend> selected{Backend::vulkan};
#endif
std::atomic<Api> chosen_api{Api::automatic};
std::atomic<Fullscreen> fullscreen{Fullscreen::borderless};
std::atomic<std::uint64_t> frames{0};
// when the last frames were presented, by their number modulo the size
using Clock = std::chrono::steady_clock;
std::array<std::atomic<Clock::rep>, 512> presented_at{};
std::mutex driver_mutex;
std::string driver;

#ifdef _WIN32
bool installed(std::string_view module) {
    std::error_code error;
    return std::filesystem::is_regular_file(host::executable_directory() / module, error);
}
#endif
} // namespace

std::string_view backend_name(Backend backend) {
    switch (backend) {
    case Backend::d3d11:
        return "d3d11";
    case Backend::d3d12:
        return "d3d12";
    case Backend::vulkan:
        return "vulkan";
    }
    return "vulkan";
}
std::string_view backend_label(Backend backend) {
    switch (backend) {
    case Backend::d3d11:
        return "Direct3D 11";
    case Backend::d3d12:
        return "Direct3D 12";
    case Backend::vulkan:
        return "Vulkan";
    }
    return "Vulkan";
}
std::optional<Backend> parse_backend(std::string_view name) {
    for (const auto backend : {Backend::d3d11, Backend::d3d12, Backend::vulkan})
        if (name == backend_name(backend))
            return backend;
    return std::nullopt;
}
bool backend_renders_titles(Backend backend) {
#ifdef _WIN32
    if (backend == Backend::d3d11 || backend == Backend::d3d12)
        return true;
    return (installed(vulkan_dxgi_module) && installed(vulkan_d3d11_module)) ||
           (installed(legacy_vulkan_dxgi_module) && installed(legacy_vulkan_d3d11_module)) ||
           installed(vulkan_d3d12_module);
#else
    return backend == Backend::vulkan;
#endif
}
Backend selected_backend() { return selected; }
void select_backend(Backend backend) { selected = backend; }

std::string_view api_name(Api api) {
    switch (api) {
    case Api::automatic:
        return "auto";
    case Api::d3d11:
        return "d3d11";
    case Api::d3d12:
        return "d3d12";
    case Api::vulkan:
        return "vulkan";
    }
    return "auto";
}
std::string_view api_label(Api api) {
    switch (api) {
    case Api::automatic:
        return "Automatic";
    case Api::d3d11:
        return "Direct3D 11";
    case Api::d3d12:
        return "Direct3D 12";
    case Api::vulkan:
        return "Vulkan";
    }
    return "Automatic";
}
std::optional<Api> parse_api(std::string_view name) {
    for (const auto api : {Api::automatic, Api::d3d11, Api::d3d12, Api::vulkan})
        if (name == api_name(api))
            return api;
    return std::nullopt;
}
bool api_supported(Api api) {
    if (api == Api::automatic)
        return true;
    if (api == Api::vulkan)
        return backend_renders_titles(Backend::vulkan);
    return backend_renders_titles(api == Api::d3d12 ? Backend::d3d12 : Backend::d3d11);
}
Api selected_api() { return chosen_api; }
void select_api(Api api) { chosen_api = api; }

Backend effective_backend() {
    switch (chosen_api.load()) {
    case Api::d3d11:
        return Backend::d3d11;
    case Api::d3d12:
        return Backend::d3d12;
    case Api::vulkan:
        return Backend::vulkan;
    case Api::automatic:
        break;
    }
    return selected.load();
}
std::string_view fullscreen_name(Fullscreen mode) {
    return mode == Fullscreen::native ? "native" : "borderless";
}
std::optional<Fullscreen> parse_fullscreen(std::string_view name) {
    for (const auto mode : {Fullscreen::borderless, Fullscreen::native})
        if (name == fullscreen_name(mode))
            return mode;
    return std::nullopt;
}
Fullscreen fullscreen_mode() { return fullscreen; }
void select_fullscreen_mode(Fullscreen mode) { fullscreen = mode; }
void frame_counted() {
    const auto frame = frames.fetch_add(1);
    presented_at[frame % presented_at.size()] = Clock::now().time_since_epoch().count();
}
// Over the last frames that span a second (or all that are kept), so that a slow rate is not
// rounded to whole frames in a fixed time. A frame later than they came on average lowers it
// as the wait goes on, so that a title that stops shows it.
double frame_rate() {
    const auto count = frames.load();
    if (count < 2)
        return 0;
    const auto at = [&](std::uint64_t frame) {
        return Clock::duration(presented_at[frame % presented_at.size()].load());
    };
    const auto last = at(count - 1);
    std::uint64_t spanned = 1;
    while (spanned + 1 < std::min<std::uint64_t>(count, presented_at.size()) &&
           last - at(count - 1 - spanned) < std::chrono::seconds(1))
        ++spanned;
    const double seconds = std::chrono::duration<double>(last - at(count - 1 - spanned)).count();
    if (seconds <= 0)
        return 0;
    const auto rate = static_cast<double>(spanned) / seconds;
    const double waited =
        std::chrono::duration<double>(Clock::now().time_since_epoch() - last).count();
    return waited * rate > 1 ? std::min(rate, 1 / waited) : rate;
}
std::uint64_t frames_presented() { return frames; }
void drawing_with(std::string_view name) {
    const std::lock_guard lock(driver_mutex);
    driver = name;
}
std::string video_driver() {
    const std::lock_guard lock(driver_mutex);
    return driver;
}
} // namespace xv::graphics
