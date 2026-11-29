#include "app/gui/desktop.hpp"
#include "app/session.hpp"
#include "app/version.hpp"
#include "backends/graphics/backend.hpp"
#include "backends/graphics/vulkan/offscreen.hpp"
#include "backends/input/input.hpp"
#include "core/settings.hpp"
#include "host/files.hpp"
#include "launcher/config.hpp"
#include "launcher/launch.hpp"
#include "launcher/update.hpp"
#include <atomic>
#include <filesystem>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using xv::app::text;
constexpr std::string_view usage =
    "Usage: xvalkyrie [TITLE]\n"
    "Targets: Xbox One (Durango), Xbox Series X|S (Scarlett)\n\n"
    "Opens the XValkyrie window, loading TITLE if one is given: an executable, or an\n"
    "unpacked title (its directory or its AppxManifest.xml). Titles run in xvboot, which\n"
    "also has the commands that look at one: see xvboot --help.\n";

int run_launcher(const std::vector<std::string> &args) {
    try {
        if (const auto code = xv::app::session_log_helper(args))
            return *code;
        xv::host::use_parent_console();
        const std::string command_arg = args.size() > 1 ? args[1] : std::string{};
        if (args.size() == 2 && command_arg == "--help") {
            std::cout << usage;
            return 0;
        }
        if (args.size() == 2 && command_arg == "--version") {
            std::cout << "XValkyrie " << xv::version << '\n';
            return 0;
        }
        if (args.size() == 2 && command_arg == "--vulkan-check") {
            const auto result = xv::graphics::vulkan::self_check();
            std::cout << "Vulkan OK: " << result.adapter << " (" << result.pixels.size()
                      << " pixels verified)\n";
            return 0;
        }
        if (args.size() == 3 && command_arg == "--apply-update") {
            xv::apply_update(xv::utf8_path(args[2]));
            return 0;
        }
        xv::clear_replaced();
        if (args.size() > 2 ||
            (args.size() == 2 && (command_arg.empty() || command_arg.front() == '-'))) {
            std::cerr << usage;
            return 2;
        }
        xv::app::start_session_log("[Launcher]");
        xv::load_input_settings();
        xv::load_graphics_settings();
        if (!std::filesystem::exists(xv::config_file())) {
            try {
                xv::save_input_settings();
            } catch (const std::exception &e) {
                std::cerr << "[Launcher] could not create config.ini: " << e.what() << '\n';
            }
        }
        xv::DesktopHooks hooks;
        hooks.libraries = xv::load_library_settings();
        hooks.libraries_changed = xv::save_library_settings;
        hooks.console = xv::load_console_settings();
        hooks.console_changed = [](const xv::ConsoleSettings &settings) {
            xv::save_console_settings(settings);
            std::cerr << "[Launcher] console: " << settings.gamertag << ", saved to "
                      << text(xv::config_file()) << std::endl;
        };
        hooks.load = [](const std::filesystem::path &path) {
            std::cerr << "[Launcher] opening " << text(path) << std::endl;
            auto title = xv::launch_title(path);
            std::cerr << "[Launcher] "
                      << (title.status == xv::LaunchStatus::runnable ? "can start: "
                          : title.startable() ? "not known to run, started anyway: "
                                              : "cannot start: ")
                      << title.detail << std::endl;
            return title;
        };
        static std::atomic<void *> title_process{nullptr};
        hooks.run = [](const std::filesystem::path &path,
                       const std::function<void(std::string_view)> &output) {
            std::cerr << "[Launcher] starting " << text(xv::title_executable(path)) << std::endl;
            const auto code = xv::host::run_beside(
                xv::host::boot_executable_name(), {"exec", xv::path_utf8(path), "--allow-missing"},
                title_process, [&](std::string_view piece) {
                    std::cerr.write(piece.data(), static_cast<std::streamsize>(piece.size()));
                    output(piece);
                });
            std::cerr << "[Launcher] the title ended with code 0x" << std::hex << code << std::dec
                      << std::endl;
            return code;
        };
        hooks.close_running = [] {
            std::cerr << "[Launcher] closing the title" << std::endl;
            xv::host::end_process(title_process.load());
        };
        hooks.input_changed = [] {
            xv::save_input_settings();
            const auto settings = xv::input::settings();
            std::cerr << "[Launcher] input: "
                      << (settings.capture == xv::input::Capture::direct ? "direct" : "window")
                      << " capture, saved to " << text(xv::config_file()) << std::endl;
        };
        hooks.graphics_changed = [] {
            xv::save_graphics_settings();
            std::cerr << "[Launcher] graphics: backend="
                      << xv::graphics::backend_name(xv::graphics::selected_backend())
                      << " api=" << xv::graphics::api_name(xv::graphics::selected_api())
                      << ", saved to " << text(xv::config_file()) << std::endl;
        };
        const auto initial =
            command_arg.empty() ? std::filesystem::path{} : xv::utf8_path(command_arg);
        return xv::run_desktop(hooks, initial);
    } catch (const std::exception &e) {
        std::cerr << "[Launcher] " << e.what() << '\n';
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) { return run_launcher(xv::app::collect_args(argc, argv)); }
#else
int main(int argc, char **argv) { return run_launcher(xv::app::collect_args(argc, argv)); }
#endif
