#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace xv {
std::string trim(std::string_view value);
std::string lower_ascii(std::string_view value);
bool iequals(std::string_view a, std::string_view b);
bool istarts_with(std::string_view text, std::string_view prefix);

std::string path_utf8(const std::filesystem::path &path);
std::filesystem::path utf8_path(std::string_view text);

// Reads `[section]` headers and `key = value` pairs from an INI file, skipping blank lines
// and `#` or `;` comments. Missing files are treated as empty.
void parse_ini(const std::filesystem::path &path,
               const std::function<void(std::string_view section, std::string_view key,
                                        std::string_view value)> &on_entry);

// Writes `content` to a sibling `.tmp` file and atomically replaces `path`.
void atomic_write_file(const std::filesystem::path &path, std::string_view content);
} // namespace xv
