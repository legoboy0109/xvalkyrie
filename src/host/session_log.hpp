#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace xv::host {
void use_parent_console();
std::filesystem::path start_session_log(const std::filesystem::path &directory);
inline constexpr char helper_option[] = "--session-log-helper";
int session_log_helper(const std::vector<std::string> &arguments);
} // namespace xv::host
