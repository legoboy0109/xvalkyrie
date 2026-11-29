#pragma once
#include "core/achievements.hpp"
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace xv::runtime::modules {
using xv::achievements::AchievementEntry;
using xv::achievements::achievements_directory;
using xv::achievements::achievements_file;
using xv::achievements::avatar_palette;
using xv::achievements::AvatarColor;
using xv::achievements::load_achievements;
using xv::achievements::save_achievements;
using xv::achievements::total_unlocked_achievements;

bool update_achievement(std::string_view id, std::uint32_t percent_complete,
                        std::string_view name = {}, std::string_view description = {},
                        std::uint32_t gamerscore = 10);
std::vector<AchievementEntry> current_title_achievements();
void record_game_event(std::string_view event_name, std::string_view dimensions_json,
                       std::string_view measurements_json);
std::string recent_achievement_banner();
void on_achievement_unlocked(std::function<void(const AchievementEntry &)> listener);

std::vector<std::uint8_t> make_gamerpic_png(std::uint32_t dimension);
} // namespace xv::runtime::modules
