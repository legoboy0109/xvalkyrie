#include "runtime/modules/achievements.hpp"
#include "runtime/common/runtime.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace xv::runtime::modules {
namespace {
std::mutex achievement_mutex;
std::string last_banner;
std::chrono::steady_clock::time_point banner_until{};
std::vector<std::function<void(const AchievementEntry &)>> unlock_listeners;

std::string sanitize_key(std::string_view raw) {
    std::string key(raw);
    for (auto &c : key)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.')
            c = '_';
    return key.empty() ? "title" : key;
}

std::string active_title_key() {
    const auto &settings = console_settings();
    if (!settings.title_id.empty())
        return sanitize_key(settings.title_id);
    if (!save_directory().empty()) {
        const auto name = save_directory().filename().u8string();
        if (!name.empty())
            return sanitize_key(std::string(name.begin(), name.end()));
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

std::string iso8601_utc_now() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    gmtime_s(&utc, &now);
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02dZ", utc.tm_year + 1900,
                  utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    return buffer;
}

void increment_profile_gamerscore(const std::filesystem::path &profile_dir, std::uint32_t delta) {
    if (!delta || profile_dir.empty())
        return;
    detail::add_console_gamerscore(delta);
    const auto ini = profile_dir / "profile.ini";
    std::ifstream in(ini);
    if (!in)
        return;
    std::vector<std::string> lines;
    bool updated = false;
    for (std::string line; std::getline(in, line);) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) {
            auto key = line.substr(0, eq);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
                key.pop_back();
            std::size_t start = 0;
            while (start < key.size() && (key[start] == ' ' || key[start] == '\t'))
                ++start;
            if (key.substr(start) == "gamerscore") {
                lines.push_back("gamerscore = " + std::to_string(console_settings().gamerscore));
                updated = true;
                continue;
            }
        }
        lines.push_back(std::move(line));
    }
    in.close();
    if (!updated)
        lines.push_back("gamerscore = " + std::to_string(console_settings().gamerscore));
    const auto temp = ini.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        for (const auto &line : lines)
            out << line << '\n';
        if (!out)
            return;
    }
    MoveFileExW(std::filesystem::path(temp).c_str(), ini.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::uint32_t crc32_bytes(const std::uint8_t *data, std::size_t size,
                          std::uint32_t crc = 0xffffffffu) {
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void append_be32(std::vector<std::uint8_t> &out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 24));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void append_png_chunk(std::vector<std::uint8_t> &out, const char type[4],
                      const std::uint8_t *payload, std::size_t size) {
    append_be32(out, static_cast<std::uint32_t>(size));
    const std::size_t start = out.size();
    out.insert(out.end(), reinterpret_cast<const std::uint8_t *>(type),
               reinterpret_cast<const std::uint8_t *>(type) + 4);
    if (size)
        out.insert(out.end(), payload, payload + size);
    append_be32(out, crc32_bytes(out.data() + start, 4 + size));
}

const std::uint8_t *glyph_5x7(char ch) {
    static constexpr std::uint8_t glyphs[][7] = {
        {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, // A
        {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}, // B
        {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}, // C
        {0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c}, // D
        {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}, // E
        {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}, // F
        {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}, // G
        {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, // H
        {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}, // I
        {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0c}, // J
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, // K
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}, // L
        {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}, // M
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, // N
        {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, // O
        {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}, // P
        {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}, // Q
        {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}, // R
        {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}, // S
        {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // T
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, // U
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}, // V
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11}, // W
        {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}, // X
        {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04}, // Y
        {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}, // Z
    };
    const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (up >= 'A' && up <= 'Z')
        return glyphs[up - 'A'];
    return glyphs['P' - 'A'];
}
} // namespace

std::filesystem::path achievements_directory(const std::filesystem::path &profile_directory) {
    return profile_directory / "achievements";
}

std::filesystem::path achievements_file(const std::filesystem::path &profile_directory,
                                        std::string_view title_key) {
    return achievements_directory(profile_directory) / (sanitize_key(title_key) + ".json");
}

std::vector<AchievementEntry> load_achievements(const std::filesystem::path &profile_directory,
                                                std::string_view title_key) {
    std::vector<AchievementEntry> entries;
    if (profile_directory.empty())
        return entries;
    std::ifstream file(achievements_file(profile_directory, title_key));
    if (!file)
        return entries;
    try {
        const auto doc = nlohmann::json::parse(file);
        if (!doc.is_object() || !doc.contains("achievements") || !doc["achievements"].is_array())
            return entries;
        for (const auto &item : doc["achievements"]) {
            if (!item.is_object())
                continue;
            AchievementEntry entry;
            entry.id = item.value("id", "");
            entry.name = item.value("name", entry.id);
            entry.description = item.value("description", "");
            entry.gamerscore = item.value("gamerscore", 10u);
            entry.percent_complete = std::min(item.value("percent_complete", 0u), 100u);
            entry.unlocked = item.value("unlocked", entry.percent_complete >= 100u);
            entry.unlocked_at = item.value("unlocked_at", "");
            if (!entry.id.empty())
                entries.push_back(std::move(entry));
        }
    } catch (const std::exception &) {
    }
    return entries;
}

void save_achievements(const std::filesystem::path &profile_directory, std::string_view title_key,
                       const std::vector<AchievementEntry> &entries) {
    if (profile_directory.empty())
        return;
    const auto path = achievements_file(profile_directory, title_key);
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    nlohmann::json list = nlohmann::json::array();
    for (const auto &entry : entries) {
        list.push_back({{"id", entry.id},
                        {"name", entry.name},
                        {"description", entry.description},
                        {"gamerscore", entry.gamerscore},
                        {"percent_complete", entry.percent_complete},
                        {"unlocked", entry.unlocked},
                        {"unlocked_at", entry.unlocked_at}});
    }
    const nlohmann::json doc{{"title", sanitize_key(title_key)}, {"achievements", std::move(list)}};
    const auto temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        out << doc.dump(2) << '\n';
        if (!out)
            return;
    }
    MoveFileExW(std::filesystem::path(temp).c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::size_t total_unlocked_achievements(const std::filesystem::path &profile_directory) {
    std::size_t total = 0;
    std::error_code error;
    for (const auto &entry :
         std::filesystem::directory_iterator(achievements_directory(profile_directory), error)) {
        if (!entry.is_regular_file(error) || entry.path().extension() != ".json")
            continue;
        for (const auto &item : load_achievements(profile_directory, entry.path().stem().string()))
            if (item.unlocked)
                ++total;
    }
    return total;
}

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
            it->unlocked_at = iso8601_utc_now();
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
    const auto profile_dir = active_profile_directory();
    if (!profile_dir.empty()) {
        std::error_code error;
        const auto custom = profile_dir / "avatar.png";
        if (std::filesystem::is_regular_file(custom, error)) {
            std::ifstream in(custom, std::ios::binary);
            if (in)
                return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }
    }
    const std::uint32_t size = std::clamp(dimension ? dimension : 64u, 16u, 512u);
    const auto &settings = console_settings();
    const auto palette =
        avatar_palette[std::min<std::size_t>(settings.avatar_color, avatar_palette.size() - 1)];
    const char initial = settings.gamertag.empty() || settings.gamertag[0] >= 128
                             ? 'P'
                             : static_cast<char>(settings.gamertag[0]);
    const auto *const rows_5x7 = glyph_5x7(initial);
    const float center = (static_cast<float>(size) - 1.0f) * 0.5f;
    const float radius = static_cast<float>(size) * 0.46f;
    const int scale = std::max(1, static_cast<int>(size / 14));
    const int glyph_w = 5 * scale, glyph_h = 7 * scale;
    const int gx0 = (static_cast<int>(size) - glyph_w) / 2;
    const int gy0 = (static_cast<int>(size) - glyph_h) / 2;

    std::vector<std::uint8_t> plte(16 * 3, 0);
    for (int i = 0; i < 15; ++i) {
        const float t = static_cast<float>(i) / 14.0f;
        plte[i * 3 + 0] = static_cast<std::uint8_t>(20.0f + (palette.r - 20.0f) * t);
        plte[i * 3 + 1] = static_cast<std::uint8_t>(22.0f + (palette.g - 22.0f) * t);
        plte[i * 3 + 2] = static_cast<std::uint8_t>(28.0f + (palette.b - 28.0f) * t);
    }
    plte[15 * 3 + 0] = 255;
    plte[15 * 3 + 1] = 255;
    plte[15 * 3 + 2] = 255;

    const std::size_t row_bytes = (size + 1) / 2;
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(size) * (1 + row_bytes));
    for (std::uint32_t y = 0; y < size; ++y) {
        raw.push_back(0); // filter type None
        for (std::uint32_t x = 0; x < size; x += 2) {
            auto sample = [&](std::uint32_t px) -> std::uint8_t {
                if (px >= size)
                    return 0;
                const float dx = static_cast<float>(px) - center;
                const float dy = static_cast<float>(y) - center;
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float edge = std::clamp(radius - dist + 0.5f, 0.0f, 1.0f);
                if (edge <= 0.0f)
                    return 0;
                const int lx = static_cast<int>(px) - gx0;
                const int ly = static_cast<int>(y) - gy0;
                if (lx >= 0 && lx < glyph_w && ly >= 0 && ly < glyph_h) {
                    const int cx = lx / scale, cy = ly / scale;
                    if ((rows_5x7[cy] >> (4 - cx)) & 1)
                        return 15;
                }
                return static_cast<std::uint8_t>(
                    std::clamp(static_cast<int>(edge * 14.0f + 0.5f), 1, 14));
            };
            raw.push_back(static_cast<std::uint8_t>((sample(x) << 4) | sample(x + 1)));
        }
    }

    // Stored zlib stream (CMF=0x78, FLG=0x01, uncompressed DEFLATE blocks, Adler-32)
    std::vector<std::uint8_t> zlib{0x78, 0x01};
    std::uint32_t s1 = 1, s2 = 0;
    for (std::size_t offset = 0; offset < raw.size();) {
        const std::size_t block = std::min<std::size_t>(65535, raw.size() - offset);
        const bool last = (offset + block == raw.size());
        zlib.push_back(last ? 0x01 : 0x00);
        const auto len = static_cast<std::uint16_t>(block);
        const auto nlen = static_cast<std::uint16_t>(~len);
        zlib.push_back(static_cast<std::uint8_t>(len & 0xff));
        zlib.push_back(static_cast<std::uint8_t>(len >> 8));
        zlib.push_back(static_cast<std::uint8_t>(nlen & 0xff));
        zlib.push_back(static_cast<std::uint8_t>(nlen >> 8));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + block));
        for (std::size_t i = 0; i < block; ++i) {
            s1 = (s1 + raw[offset + i]) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        offset += block;
    }
    append_be32(zlib, (s2 << 16) | s1);

    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::uint8_t ihdr[13]{};
    ihdr[0] = static_cast<std::uint8_t>(size >> 24);
    ihdr[1] = static_cast<std::uint8_t>(size >> 16);
    ihdr[2] = static_cast<std::uint8_t>(size >> 8);
    ihdr[3] = static_cast<std::uint8_t>(size);
    ihdr[4] = ihdr[0], ihdr[5] = ihdr[1], ihdr[6] = ihdr[2], ihdr[7] = ihdr[3];
    ihdr[8] = 4; // 4-bit indexed color
    ihdr[9] = 3;
    append_png_chunk(png, "IHDR", ihdr, sizeof ihdr);
    append_png_chunk(png, "PLTE", plte.data(), plte.size());
    append_png_chunk(png, "IDAT", zlib.data(), zlib.size());
    append_png_chunk(png, "IEND", nullptr, 0);
    return png;
}
} // namespace xv::runtime::modules
