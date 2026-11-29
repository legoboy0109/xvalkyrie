#pragma once
#include "core/target.hpp"
#include <cstdint>
#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <span>
#include <string_view>

namespace xv::analysis {
struct ModuleClass {
    std::string_view category; // "api_set", "d3d_scarlett", "game_os_only", "unknown", ...
    bool os_surface;           // system DLL, its imports get checked against the API list
    bool development_only;
};
// Same categories as Microsoft's xbdepends tool. Case-insensitive, whole name.
ModuleClass classify_module(std::string_view file_name);
// Is this function in the list of OS APIs console titles may use? (case-sensitive)
bool is_game_os_api(std::string_view symbol);
// Categories of all imported DLLs and the target they point to (scarlett, xbox_one, pc...).
nlohmann::json import_profile(const nlohmann::json &pe_report);
// The console an import profile points to. Empty for PC, mixed and unknown images.
std::optional<Target> console_target(const nlohmann::json &profile);
std::optional<Target> title_target(std::span<const std::uint8_t> file);
bool windows_app(std::span<const std::uint8_t> file);

// Nearest folder at or above `directory` with AppxManifest.xml or MicrosoftGame.config.
std::filesystem::path package_directory(const std::filesystem::path &directory);
// <package>/EmbeddedXvd/Windows/System32 if present, else empty.
std::filesystem::path console_system_directory(const std::filesystem::path &executable);
bool console_system_module(std::string_view module);
// Locates a title-shipped or framework DLL by module name, without loading it.
std::filesystem::path title_dll(const std::filesystem::path &directory, std::string_view module,
                                const std::filesystem::path &system_storage = {});
bool dll_exports(const std::filesystem::path &path, std::string_view symbol);
bool host_policy_allows(std::string_view module, std::string_view symbol);

// Static import binding classification when no live runtime Registry is linked (e.g. on Linux
// CLI/GUI before native runtime modules are enabled, or fallback inspection).
nlohmann::json static_bind_plan(std::span<const std::uint8_t> file,
                                const std::filesystem::path &directory = {},
                                const std::filesystem::path &system_directory = {});
} // namespace xv::analysis
