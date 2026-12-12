#include "core/achievements.hpp"
#include "core/settings.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>

namespace xv::achievements {
namespace {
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

std::string sanitize_title_key(std::string_view raw) {
    std::string key(raw);
    for (auto &c : key)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.')
            c = '_';
    return key.empty() ? "title" : key;
}

std::string iso8601_utc_now() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buffer[80];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02dZ", utc.tm_year + 1900,
                  utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    return buffer;
}

std::filesystem::path achievements_directory(const std::filesystem::path &profile_directory) {
    return profile_directory / "achievements";
}

std::filesystem::path achievements_file(const std::filesystem::path &profile_directory,
                                        std::string_view title_key) {
    return achievements_directory(profile_directory) / (sanitize_title_key(title_key) + ".json");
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
    const nlohmann::json doc{{"title", sanitize_title_key(title_key)},
                             {"achievements", std::move(list)}};
    try {
        atomic_write_file(path, doc.dump(2) + "\n");
    } catch (const std::exception &) {
    }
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

std::vector<std::uint8_t> make_gamerpic_png(std::uint32_t dimension, std::uint32_t avatar_color,
                                            char initial_char,
                                            const std::filesystem::path &profile_directory) {
    if (!profile_directory.empty()) {
        std::error_code error;
        const auto custom = profile_directory / "avatar.png";
        if (std::filesystem::is_regular_file(custom, error)) {
            std::ifstream in(custom, std::ios::binary);
            if (in)
                return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }
    }
    const std::uint32_t size = std::clamp(dimension ? dimension : 64u, 16u, 512u);
    const auto palette =
        avatar_palette[std::min<std::size_t>(avatar_color, avatar_palette.size() - 1)];
    const auto *const rows_5x7 = glyph_5x7(initial_char);
    const float center = (static_cast<float>(size) - 1.0f) * 0.5f;
    const float radius = static_cast<float>(size) * 0.46f;
    const int scale = std::max(1, static_cast<int>(size / 14));
    const int glyph_w = 5 * scale, glyph_h = 7 * scale;
    const int gx0 = (static_cast<int>(size) - glyph_w) / 2;
    const int gy0 = (static_cast<int>(size) - glyph_h) / 2;

    // 15 shades from the dark rim to the profile's color, and white for the letter
    std::array<std::array<std::uint8_t, 3>, 16> shades{};
    for (int i = 0; i < 15; ++i) {
        const float t = static_cast<float>(i) / 14.0f;
        shades[i] = {static_cast<std::uint8_t>(20.0f + (palette.r - 20.0f) * t),
                     static_cast<std::uint8_t>(22.0f + (palette.g - 22.0f) * t),
                     static_cast<std::uint8_t>(28.0f + (palette.b - 28.0f) * t)};
    }
    shades[15] = {255, 255, 255};

    // 8 bits of red, green and blue a pixel, as a console's own pictures are: Forza Horizon 4
    // does not decode a PNG with a palette, and falls over the texture it then lacks
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(size) * (1 + 3 * static_cast<std::size_t>(size)));
    for (std::uint32_t y = 0; y < size; ++y) {
        raw.push_back(0);
        for (std::uint32_t x = 0; x < size; ++x) {
            const auto shade = [&]() -> std::size_t {
                const float dx = static_cast<float>(x) - center;
                const float dy = static_cast<float>(y) - center;
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float edge = std::clamp(radius - dist + 0.5f, 0.0f, 1.0f);
                if (edge <= 0.0f)
                    return 0;
                const int lx = static_cast<int>(x) - gx0;
                const int ly = static_cast<int>(y) - gy0;
                if (lx >= 0 && lx < glyph_w && ly >= 0 && ly < glyph_h) {
                    const int cx = lx / scale, cy = ly / scale;
                    if ((rows_5x7[cy] >> (4 - cx)) & 1)
                        return 15;
                }
                return static_cast<std::size_t>(
                    std::clamp(static_cast<int>(edge * 14.0f + 0.5f), 1, 14));
            }();
            raw.insert(raw.end(), shades[shade].begin(), shades[shade].end());
        }
    }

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
    ihdr[8] = 8; // bits a sample
    ihdr[9] = 2; // truecolor
    append_png_chunk(png, "IHDR", ihdr, sizeof ihdr);
    append_png_chunk(png, "IDAT", zlib.data(), zlib.size());
    append_png_chunk(png, "IEND", nullptr, 0);
    return png;
}
} // namespace xv::achievements
