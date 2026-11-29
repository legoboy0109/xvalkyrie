#include "launcher/compatibility.hpp"
#include "launcher/compat_builtin.hpp"
#include "launcher/config.hpp"
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#ifdef _WIN32
#include <windows.h>

#include <winhttp.h>
#endif

namespace xv {
namespace {
constexpr std::int64_t refresh_interval_seconds = 7 * 24 * 60 * 60;

std::string trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return std::string(s);
}

std::string upper_hex_id(std::string_view raw) {
    const auto trimmed = trim_ascii(raw);
    if (trimmed.size() != 8)
        return {};
    std::string out;
    out.reserve(8);
    for (const char c : trimmed) {
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return {};
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return out;
}

bool parse_csv_row(std::string_view csv, std::size_t &pos, std::vector<std::string> &fields) {
    fields.clear();
    if (pos >= csv.size())
        return false;
    std::string field;
    bool in_quotes = false;
    while (pos < csv.size()) {
        const char c = csv[pos++];
        if (in_quotes) {
            if (c == '"') {
                if (pos < csv.size() && csv[pos] == '"') {
                    field.push_back('"');
                    ++pos;
                } else {
                    in_quotes = false;
                }
            } else {
                field.push_back(c);
            }
            continue;
        }
        if (c == '"' && field.empty()) {
            in_quotes = true;
        } else if (c == ',') {
            fields.push_back(std::move(field));
            field.clear();
        } else if (c == '\r') {
            if (pos < csv.size() && csv[pos] == '\n')
                ++pos;
            fields.push_back(std::move(field));
            return true;
        } else if (c == '\n') {
            fields.push_back(std::move(field));
            return true;
        } else {
            field.push_back(c);
        }
    }
    if (in_quotes)
        return false;
    fields.push_back(std::move(field));
    return true;
}

std::int64_t current_epoch() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return {std::istreambuf_iterator<char>(in), {}};
}

bool write_atomic(const std::filesystem::path &path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out.good())
            return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
    }
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string fetch_remote_csv() {
#ifdef _WIN32
    struct Handle {
        HINTERNET h = nullptr;
        ~Handle() {
            if (h)
                WinHttpCloseHandle(h);
        }
        explicit operator bool() const { return h != nullptr; }
    };
    const Handle session{WinHttpOpen(L"XValkyrie", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session)
        return {};
    WinHttpSetTimeouts(session.h, 5000, 5000, 5000, 10000);
    const Handle conn{
        WinHttpConnect(session.h, L"raw.githubusercontent.com", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    const Handle req{conn ? WinHttpOpenRequest(conn.h, L"GET",
                                               L"/sammwyy/xvalkyrie/main/docs/compatibility.csv",
                                               nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                          : nullptr};
    if (!req ||
        !WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                            0) ||
        !WinHttpReceiveResponse(req.h, nullptr))
        return {};
    DWORD status = 0, sz = sizeof status;
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
        return {};
    std::string body;
    constexpr std::size_t max_bytes = 2u << 20;
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || !avail)
            break;
        if (body.size() + avail > max_bytes)
            return {};
        const auto prev = body.size();
        body.resize(prev + avail);
        if (!WinHttpReadData(req.h, body.data() + prev, avail, &got))
            return {};
        body.resize(prev + got);
    }
    return body;
#else
    return {};
#endif
}

struct Store {
    std::mutex mutex;
    bool loaded = false;
    std::unordered_map<std::string, CompatibilityEntry> entries;

    void ensure_loaded() {
        if (loaded)
            return;
        loaded = true;
        const auto cached = read_text_file(compatibility_file());
        if (!cached.empty()) {
            auto parsed = parse_compatibility_csv(cached);
            if (!parsed.empty()) {
                entries = std::move(parsed);
                return;
            }
        }
        entries = parse_compatibility_csv(detail::builtin_compatibility_csv);
    }
};

Store &store() {
    static Store instance;
    return instance;
}
} // namespace

const char *compatibility_label(CompatibilityState state) {
    switch (state) {
    case CompatibilityState::playable:
        return "Playable";
    case CompatibilityState::in_game:
        return "In-game";
    case CompatibilityState::menu:
        return "Menu";
    case CompatibilityState::intro:
        return "Intro";
    case CompatibilityState::boots:
        return "Boots";
    case CompatibilityState::nothing:
        return "Nothing";
    default:
        return "Untested";
    }
}

std::optional<CompatibilityState> parse_compatibility_state(std::string_view text) {
    auto s = trim_ascii(text);
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "playable")
        return CompatibilityState::playable;
    if (s == "in-game" || s == "ingame")
        return CompatibilityState::in_game;
    if (s == "menu")
        return CompatibilityState::menu;
    if (s == "intro")
        return CompatibilityState::intro;
    if (s == "boots")
        return CompatibilityState::boots;
    if (s == "nothing")
        return CompatibilityState::nothing;
    return std::nullopt;
}

std::unordered_map<std::string, CompatibilityEntry> parse_compatibility_csv(std::string_view csv) {
    std::unordered_map<std::string, CompatibilityEntry> out;
    std::size_t pos = 0;
    std::vector<std::string> fields;
    bool first_row = true;
    while (pos < csv.size()) {
        if (!parse_csv_row(csv, pos, fields))
            break;
        if (fields.size() == 1 && trim_ascii(fields[0]).empty())
            continue;
        if (first_row) {
            first_row = false;
            if (!fields.empty() && trim_ascii(fields[0]) == "id")
                continue;
        }
        if (fields.size() < 4)
            continue;
        const auto id = upper_hex_id(fields[0]);
        const auto state = parse_compatibility_state(fields[2]);
        const auto title = trim_ascii(fields[3]);
        if (id.empty() || !state || title.empty())
            continue;
        auto console = trim_ascii(fields[1]);
        for (char &c : console)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::optional<Target> target;
        if (console == "durango" || console == "xbox_one")
            target = Target::durango;
        else if (console == "scarlett" || console == "series")
            target = Target::scarlett;
        const std::string notes = fields.size() >= 5 ? trim_ascii(fields[4]) : std::string{};
        out[id] = CompatibilityEntry{id, target, *state, title, notes};
    }
    return out;
}

std::filesystem::path compatibility_file() { return config_directory() / "compatibility.csv"; }

std::filesystem::path compatibility_meta_file() {
    return config_directory() / "compatibility.meta";
}

bool compatibility_needs_refresh(const std::filesystem::path &csv_path,
                                 const std::filesystem::path &meta_path,
                                 std::string_view current_version, std::int64_t now_epoch) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(csv_path, ec) ||
        !std::filesystem::is_regular_file(meta_path, ec))
        return true;
    std::ifstream in(meta_path);
    std::string ts_line, ver_line;
    if (!std::getline(in, ts_line) || !std::getline(in, ver_line))
        return true;
    char *end = nullptr;
    const long long fetched_at = std::strtoll(ts_line.c_str(), &end, 10);
    if (!end || end == ts_line.c_str())
        return true;
    if (trim_ascii(ver_line) != trim_ascii(current_version))
        return true;
    return now_epoch < fetched_at || (now_epoch - fetched_at) >= refresh_interval_seconds;
}

bool compatibility_needs_refresh(std::string_view current_version) {
    return compatibility_needs_refresh(compatibility_file(), compatibility_meta_file(),
                                       current_version, current_epoch());
}

bool refresh_compatibility(std::string_view current_version) {
    const auto downloaded = fetch_remote_csv();
    if (downloaded.empty())
        return false;
    auto parsed = parse_compatibility_csv(downloaded);
    if (parsed.empty())
        return false;
    if (!write_atomic(compatibility_file(), downloaded))
        return false;
    const std::string meta =
        std::to_string(current_epoch()) + "\n" + std::string(trim_ascii(current_version)) + "\n";
    write_atomic(compatibility_meta_file(), meta);
    auto &s = store();
    const std::lock_guard lock(s.mutex);
    s.entries = std::move(parsed);
    s.loaded = true;
    return true;
}

std::optional<CompatibilityEntry> find_compatibility(std::string_view title_id) {
    const auto id = upper_hex_id(title_id);
    if (id.empty())
        return std::nullopt;
    auto &s = store();
    const std::lock_guard lock(s.mutex);
    s.ensure_loaded();
    const auto it = s.entries.find(id);
    if (it == s.entries.end())
        return std::nullopt;
    return it->second;
}
} // namespace xv
