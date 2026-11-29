#pragma once
#include "app/version.hpp"
#include "core/settings.hpp"
#include "host/session_log.hpp"
#include "launcher/config.hpp"
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace xv::app {
inline std::string text(const std::filesystem::path &path) { return path_utf8(path); }

inline std::vector<std::string> collect_args(int argc, char **argv) {
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i)
        out.emplace_back(argv[i] ? argv[i] : "");
    return out;
}

#ifdef _WIN32
inline std::vector<std::string> collect_args(int argc, wchar_t **argv) {
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i)
        out.push_back(argv[i] ? path_utf8(std::filesystem::path(argv[i])) : std::string{});
    return out;
}
#endif

inline std::optional<int> session_log_helper(const std::vector<std::string> &args) {
    if (args.size() < 2 || args[1] != host::helper_option)
        return std::nullopt;
    std::vector<std::string> rest(args.begin() + 2, args.end());
    return host::session_log_helper(rest);
}

inline void start_session_log(const char *who) {
    try {
        const auto log = host::start_session_log(config_directory() / "logs");
        std::cerr << who << " XValkyrie " << version << ", log " << text(log) << std::endl;
    } catch (const std::exception &e) {
        std::cerr << who << " no session log: " << e.what() << std::endl;
    }
}
} // namespace xv::app
