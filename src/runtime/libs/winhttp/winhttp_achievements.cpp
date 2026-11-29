#include "runtime/libs/winhttp/winhttp_achievements.hpp"
#include "core/settings.hpp"
#include "runtime/common/runtime.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

namespace xv::runtime::modules {
namespace {
std::mutex achievement_mutex;
std::string last_banner;
std::chrono::steady_clock::time_point banner_until{};
std::vector<std::function<void(const AchievementEntry &)>> unlock_listeners;

std::string active_title_key() {
    const auto &settings = console_settings();
    if (!settings.title_id.empty())
        return achievements::sanitize_title_key(settings.title_id);
    if (!save_directory().empty()) {
        const auto name = path_utf8(save_directory().filename());
        if (!name.empty())
            return achievements::sanitize_title_key(name);
    }
    return "title";
}

std::filesystem::path active_profile_directory() {
    const auto &settings = console_settings();
    if (!settings.profile_directory.empty())
        return settings.profile_directory;
    if (!save_directory().empty())
        return save_directory().parent_path().parent_path();
    return {};
}

void increment_profile_gamerscore(const std::filesystem::path &profile_dir, std::uint32_t delta) {
    if (!delta || profile_dir.empty())
        return;
    detail::add_console_gamerscore(delta);
    const auto ini = profile_dir / "profile.ini";
    std::ifstream in(ini);
    if (!in)
        return;
    std::string content;
    bool updated = false;
    for (std::string line; std::getline(in, line);) {
        const auto eq = line.find('=');
        if (eq != std::string::npos && trim(std::string_view(line).substr(0, eq)) == "gamerscore") {
            content += "gamerscore = " + std::to_string(console_settings().gamerscore) + '\n';
            updated = true;
            continue;
        }
        content += line + '\n';
    }
    in.close();
    if (!updated)
        content += "gamerscore = " + std::to_string(console_settings().gamerscore) + '\n';
    try {
        atomic_write_file(ini, content);
    } catch (const std::exception &) {
    }
}
} // namespace

bool update_achievement(std::string_view id, std::uint32_t percent_complete, std::string_view name,
                        std::string_view description, std::uint32_t gamerscore) {
    if (id.empty() || !console_settings().achievements)
        return false;
    const auto clamped = std::min(percent_complete, 100u);
    AchievementEntry notify_copy{};
    std::vector<std::function<void(const AchievementEntry &)>> listeners;
    bool newly_unlocked = false;
    {
        const std::lock_guard lock(achievement_mutex);
        const auto profile_dir = active_profile_directory();
        const auto title_key = active_title_key();
        auto entries = load_achievements(profile_dir, title_key);
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&](const AchievementEntry &e) { return e.id == id; });
        if (it == entries.end()) {
            AchievementEntry created;
            created.id = std::string(id);
            created.name = name.empty() ? "Achievement " + std::string(id) : std::string(name);
            created.description = std::string(description);
            created.gamerscore = gamerscore ? gamerscore : 10u;
            entries.push_back(std::move(created));
            it = entries.end() - 1;
        } else {
            if (!name.empty())
                it->name = std::string(name);
            if (!description.empty())
                it->description = std::string(description);
            if (gamerscore && !it->unlocked)
                it->gamerscore = gamerscore;
        }
        if (clamped > it->percent_complete)
            it->percent_complete = clamped;
        if (!it->unlocked && it->percent_complete >= 100u) {
            it->unlocked = true;
            it->percent_complete = 100u;
            it->unlocked_at = achievements::iso8601_utc_now();
            newly_unlocked = true;
            increment_profile_gamerscore(profile_dir, it->gamerscore);
            if (console_settings().achievement_notifications) {
                last_banner = "Achievement unlocked: " + it->name + " (+" +
                              std::to_string(it->gamerscore) + "G)";
                banner_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
            }
            notify_copy = *it;
            listeners = unlock_listeners;
        }
        save_achievements(profile_dir, title_key, entries);
    }
    if (newly_unlocked) {
        std::fprintf(stderr, "[Runtime] achievement unlocked: %s \"%s\" (+%uG)\n",
                     notify_copy.id.c_str(), notify_copy.name.c_str(), notify_copy.gamerscore);
        std::fflush(stderr);
        for (const auto &listener : listeners)
            listener(notify_copy);
    }
    return newly_unlocked;
}

std::vector<AchievementEntry> current_title_achievements() {
    const std::lock_guard lock(achievement_mutex);
    return load_achievements(active_profile_directory(), active_title_key());
}

void record_game_event(std::string_view event_name, std::string_view dimensions_json,
                       std::string_view measurements_json) {
    if (event_name.empty())
        return;
    static std::mutex seen_mutex;
    static std::set<std::string> seen;
    {
        const std::lock_guard lock(seen_mutex);
        if (seen.size() < 32 && seen.emplace(event_name).second) {
            std::fprintf(stderr, "[Runtime] game event: %.*s\n",
                         static_cast<int>(event_name.size()), event_name.data());
            std::fflush(stderr);
        }
    }
    for (const auto raw : {dimensions_json, measurements_json}) {
        if (raw.empty())
            continue;
        try {
            const auto doc = nlohmann::json::parse(raw);
            if (!doc.is_object())
                continue;
            std::string id;
            for (const char *key : {"AchievementId", "achievementId", "achievement_id", "Id"})
                if (doc.contains(key)) {
                    if (doc[key].is_string())
                        id = doc[key].get<std::string>();
                    else if (doc[key].is_number_integer() || doc[key].is_number_unsigned())
                        id = std::to_string(doc[key].get<long long>());
                }
            std::uint32_t pct = 100;
            for (const char *key : {"PercentComplete", "percentComplete", "Progress", "progress"})
                if (doc.contains(key) && doc[key].is_number())
                    pct =
                        static_cast<std::uint32_t>(std::clamp(doc[key].get<double>(), 0.0, 100.0));
            if (!id.empty())
                update_achievement(id, pct, event_name);
        } catch (const std::exception &) {
        }
    }
}

std::string recent_achievement_banner() {
    const std::lock_guard lock(achievement_mutex);
    if (last_banner.empty() || std::chrono::steady_clock::now() >= banner_until)
        return {};
    return last_banner;
}

void on_achievement_unlocked(std::function<void(const AchievementEntry &)> listener) {
    const std::lock_guard lock(achievement_mutex);
    unlock_listeners.push_back(std::move(listener));
}

std::vector<std::uint8_t> make_gamerpic_png(std::uint32_t dimension) {
    const auto &settings = console_settings();
    const char initial = settings.gamertag.empty() || settings.gamertag[0] >= 128
                             ? 'P'
                             : static_cast<char>(settings.gamertag[0]);
    return achievements::make_gamerpic_png(dimension, settings.avatar_color, initial,
                                           active_profile_directory());
}
} // namespace xv::runtime::modules
