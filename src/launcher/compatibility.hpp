#pragma once
#include "core/target.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace xv {
enum class CompatibilityState {
    unknown,
    nothing,
    boots,
    intro,
    menu,
    in_game,
    playable,
};

struct CompatibilityEntry {
    std::string id;
    std::optional<Target> target;
    CompatibilityState state = CompatibilityState::unknown;
    std::string title;
    std::string notes;
};

const char *compatibility_label(CompatibilityState state);
std::optional<CompatibilityState> parse_compatibility_state(std::string_view text);
std::unordered_map<std::string, CompatibilityEntry> parse_compatibility_csv(std::string_view csv);

std::filesystem::path compatibility_file();
std::filesystem::path compatibility_meta_file();

bool compatibility_needs_refresh(const std::filesystem::path &csv_path,
                                 const std::filesystem::path &meta_path,
                                 std::string_view current_version, std::int64_t now_epoch);
bool compatibility_needs_refresh(std::string_view current_version);
bool refresh_compatibility(std::string_view current_version);

std::optional<CompatibilityEntry> find_compatibility(std::string_view title_id);
} // namespace xv
