#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace xv::achievements {
struct AchievementEntry {
    std::string id;
    std::string name;
    std::string description;
    std::uint32_t gamerscore = 10;
    std::uint32_t percent_complete = 0;
    bool unlocked = false;
    std::string unlocked_at;
};

struct AvatarColor {
    const char *name;
    std::uint8_t r, g, b;
};

inline constexpr std::array<AvatarColor, 8> avatar_palette{{
    {"Scarlet", 220, 48, 65},
    {"Emerald", 36, 168, 102},
    {"Cobalt", 52, 118, 224},
    {"Amber", 224, 146, 36},
    {"Violet", 142, 78, 218},
    {"Teal", 32, 164, 178},
    {"Crimson", 184, 36, 92},
    {"Slate", 94, 108, 128},
}};

std::string sanitize_title_key(std::string_view raw);
std::string iso8601_utc_now();

std::filesystem::path achievements_directory(const std::filesystem::path &profile_directory);
std::filesystem::path achievements_file(const std::filesystem::path &profile_directory,
                                        std::string_view title_key);
std::vector<AchievementEntry> load_achievements(const std::filesystem::path &profile_directory,
                                                std::string_view title_key);
void save_achievements(const std::filesystem::path &profile_directory, std::string_view title_key,
                       const std::vector<AchievementEntry> &entries);
std::size_t total_unlocked_achievements(const std::filesystem::path &profile_directory);

std::vector<std::uint8_t> make_gamerpic_png(std::uint32_t dimension, std::uint32_t avatar_color,
                                            char initial_char,
                                            const std::filesystem::path &profile_directory = {});
} // namespace xv::achievements
