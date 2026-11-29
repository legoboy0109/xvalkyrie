#include "app/cli/cli.hpp"
#include "app/session.hpp"
#include "app/version.hpp"
#include "backends/graphics/backend.hpp"
#include "core/settings.hpp"
#include "host/files.hpp"
#include "launcher/config.hpp"
#ifdef _WIN32
#include "app/bootstrap/bootstrap.hpp"
#include <windows.h>

extern "C" {
__declspec(dllexport) unsigned int D3D12SDKVersion = XV_AGILITY_VERSION;
__declspec(dllexport) extern const char *D3D12SDKPath = ".\\D3D12\\";
}
#endif
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void usage(std::ostream &out) {
    out << "Usage: xvboot exec TITLE [--allow-missing] [--trace] [--mute]\n"
           "                   [--backend d3d11|d3d12|vulkan] [--api auto|d3d11|d3d12|vulkan]\n"
           "                   [--no-config] [--profile NAME] [--console MODEL]\n"
           "                   [--language TAG] [--fullscreen MODE] [--set SECTION.KEY=VALUE]\n"
           "Targets: Xbox One (Durango), Xbox Series X|S (Scarlett)\n\n"
           "Runs TITLE in a window of its own. TITLE and every FILE below are an executable,\n"
           "or an unpacked title: its directory or its AppxManifest.xml. RUNS THE TITLE'S\n"
           "CODE regardless of its target, with no sandbox.\n"
           "Backends: d3d11, d3d12 or vulkan. Without --backend/--api, uses Options > Graphics\n"
           "in the xvalkyrie window.\n\n"
           "Settings are those of the xvalkyrie window (config.ini and the profile). For this run\n"
           "alone, and saved nowhere:\n"
           "  --no-config            none of them is read: every setting is its default\n"
           "  --profile NAME         the profile NAME, as saved\n"
           "  --console MODEL        series_x, series_s, xbox_one_x, xbox_one_s or xbox_one\n"
           "  --language TAG         the console's language and region, such as es-AR\n"
           "  --fullscreen MODE      borderless or native\n"
           "  --set SECTION.KEY=VALUE   any setting by its name in config.ini or profile.ini\n\n"
           "Optional verification:\n"
        << xv::cli::commands;
}

int exec_title(const std::vector<std::string> &args) {
    xv::app::start_session_log("[Boot]");
    [[maybe_unused]] bool allow_missing = false, trace = false, mute = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const auto &flag = args[i];
        const bool more = i + 1 < args.size();
        if (flag == "--allow-missing")
            allow_missing = true;
        else if (flag == "--trace")
            trace = true;
        else if (flag == "--mute")
            mute = true;
        else if (flag == "--no-config" || flag == "--noconfig")
            xv::ignore_config();
        else if (flag == "--backend" && more) {
            const auto &backend = args[++i];
            if (!xv::graphics::parse_backend(backend))
                throw std::invalid_argument("exec: --backend expects d3d11, d3d12 or vulkan");
            xv::override_setting("graphics", "backend", backend);
        } else if (flag == "--api" && more) {
            const auto &api = args[++i];
            if (!xv::graphics::parse_api(api))
                throw std::invalid_argument("exec: --api expects auto, d3d11, d3d12 or vulkan");
            xv::override_setting("graphics", "api", api);
        } else if (flag == "--profile" && more)
            xv::override_setting("console", "profile", args[++i]);
        else if ((flag == "--console" || flag == "--console-model") && more) {
            const auto &id = args[++i];
            const auto model = xv::parse_model(id);
            if (!model)
                throw std::invalid_argument("exec: --console expects series_x, series_s, "
                                            "xbox_one_x, xbox_one_s or xbox_one");
            xv::override_setting("console",
                                 xv::model_target(*model) == xv::Target::scarlett ? "series_model"
                                                                                  : "one_model",
                                 id);
        } else if (flag == "--language" && more)
            xv::override_setting("console", "language", args[++i]);
        else if (flag == "--fullscreen" && more)
            xv::override_setting("graphics", "fullscreen", args[++i]);
        else if (flag == "--set" && more) {
            const auto &setting = args[++i];
            const auto dot = setting.find('.'), equal = setting.find('=');
            if (dot == std::string::npos || equal == std::string::npos || equal < dot)
                throw std::invalid_argument("exec: --set expects SECTION.KEY=VALUE");
            xv::override_setting(setting.substr(0, dot), setting.substr(dot + 1, equal - dot - 1),
                                 setting.substr(equal + 1));
        } else {
            throw std::invalid_argument("exec: unknown option " + flag);
        }
    }
    xv::load_input_settings();
    xv::load_graphics_settings();
#ifdef _WIN32
    xv::runtime::ExecuteOptions options;
    options.allow_missing = allow_missing;
    options.trace = trace;
    options.mute = mute;
    return static_cast<int>(xv::bootstrap::run(xv::utf8_path(args[2]), options));
#else
    std::cerr << "[Boot] native Linux guest execution is not implemented yet (requested " << args[2]
              << "). Inspection and shader commands are available via xvboot --help.\n";
    return 1;
#endif
}

int run_boot(const std::vector<std::string> &args) {
    try {
#ifdef _WIN32
        std::error_code error;
        if (!std::filesystem::is_regular_file(
                xv::host::executable_directory() / "D3D12" / "D3D12Core.dll", error))
            D3D12SDKVersion = 0;
#endif
        if (const auto code = xv::app::session_log_helper(args))
            return *code;
        const std::string command = args.size() > 1 ? args[1] : std::string{};
        if (command == "exec" && args.size() >= 3)
            return exec_title(args);
        if (const auto code = xv::cli::run(args))
            return *code;
        if (args.size() == 2 && command == "--help") {
            usage(std::cout);
            return 0;
        }
        if (args.size() == 2 && command == "--version") {
            std::cout << "XValkyrie " << xv::version << '\n';
            return 0;
        }
        usage(std::cerr);
        return 2;
    } catch (const std::exception &e) {
        std::cerr << "[Boot] " << e.what() << '\n';
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) { return run_boot(xv::app::collect_args(argc, argv)); }
#else
int main(int argc, char **argv) { return run_boot(xv::app::collect_args(argc, argv)); }
#endif
