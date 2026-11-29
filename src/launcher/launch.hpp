#pragma once
#include "core/target.hpp"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <span>
#include <string>

namespace xv {
enum class LaunchStatus {
    unreadable,
    invalid_image,
    wrong_machine,
    package_unsupported, // XVD/XVC container; identified but never opened
    other_target,        // imports indicate a Windows PC build or a mix of targets
    runtime_unavailable,
    runnable // console target known, host can attempt execution; nothing ran yet
};
struct LaunchResult {
    std::string file;
    LaunchStatus status;
    std::string detail;
    bool startable() const {
        return status == LaunchStatus::runnable || status == LaunchStatus::runtime_unavailable ||
               status == LaunchStatus::other_target;
    }
    std::optional<Target> target = {};
};

using BindPlanner = std::function<nlohmann::json(
    std::span<const std::uint8_t> file, std::optional<Target> target,
    const std::filesystem::path &directory, const std::filesystem::path &system_directory)>;

LaunchResult launch_title(const std::filesystem::path &path, const BindPlanner &planner = {});
nlohmann::json title_manifest(const std::filesystem::path &path, std::filesystem::path &directory);
std::filesystem::path title_executable(const std::filesystem::path &path);
std::string title_name(const std::filesystem::path &path);
nlohmann::json title_properties(const std::filesystem::path &path, const BindPlanner &planner = {});
std::string exit_description(std::uint32_t code);
std::string title_id(const std::filesystem::path &path);
std::filesystem::path title_save_directory(const std::filesystem::path &path);
} // namespace xv
