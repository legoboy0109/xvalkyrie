#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xv::host {
std::string_view os_name();
std::string_view boot_executable_name();
std::string_view launcher_executable_name();

// Folder of the running executable.
std::filesystem::path executable_directory();
// Per-user configuration and cache folders.
std::filesystem::path user_config_directory();
std::filesystem::path user_cache_directory();
std::string current_user_name();
std::string system_locale_name();
bool set_environment_variable(const std::string &name, const std::string &value);

// Resolves a relative path from a Windows-authored manifest/package (`\` or `/`) inside
// `root`, rejecting `..`, drive letters, and absolute paths, and falling back to
// case-insensitive component matching on case-sensitive filesystems. Empty if invalid.
std::filesystem::path resolve_subpath(const std::filesystem::path &root, std::string_view relative);

// Runs the executable `name` next to this one with `arguments` (UTF-8) and waits for it.
// `process` holds the child handle/PID while running for `end_process` from another thread.
std::uint32_t run_beside(std::string_view name, const std::vector<std::string> &arguments,
                         std::atomic<void *> &process,
                         const std::function<void(std::string_view)> &output = {});
void end_process(void *process);
[[noreturn]] void end_now(std::uint32_t code);
std::string status_text(std::uint32_t code);

bool show_in_file_manager(const std::filesystem::path &path);
std::filesystem::path create_desktop_shortcut(std::string_view name, std::string_view program,
                                              const std::vector<std::string> &arguments);
bool open_with_host(const std::filesystem::path &path);
std::vector<std::uint8_t> read_snapshot(const std::filesystem::path &path, std::size_t limit);

struct Prefix {
    std::vector<std::uint8_t> bytes;
    std::uint64_t file_size;
};
Prefix read_prefix(const std::filesystem::path &path, std::size_t count);

// For stable regular files only.
class FileMapping {
  public:
    FileMapping(const std::filesystem::path &path, std::size_t limit);
    ~FileMapping();
    FileMapping(const FileMapping &) = delete;
    FileMapping &operator=(const FileMapping &) = delete;
    std::span<const std::uint8_t> bytes() const { return bytes_; }

  private:
    std::span<const std::uint8_t> bytes_;
};
} // namespace xv::host
