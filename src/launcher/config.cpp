#include "launcher/config.hpp"
#include "backends/graphics/backend.hpp"
#include "backends/input/input.hpp"
#include "core/settings.hpp"
#include "host/files.hpp"
#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>

namespace xv {
std::filesystem::path config_directory() { return host::user_config_directory(); }
std::filesystem::path config_file() { return config_directory() / "config.ini"; }
std::filesystem::path cache_directory() { return host::user_cache_directory(); }
std::filesystem::path library_cache_file() { return cache_directory() / "library.json"; }
std::filesystem::path profiles_directory() { return config_directory() / "profiles"; }

bool valid_profile_name(const std::string &name) {
    return !name.empty() && name.size() <= 32 && name.front() != ' ' && name.back() != ' ' &&
           std::all_of(name.begin(), name.end(), [](char c) {
               return std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' ||
                      c == '_';
           });
}

namespace {
struct Settings {
    input::Settings input = input::default_settings();
    LibrarySettings library;
    std::optional<graphics::Backend> backend;
    std::optional<graphics::Api> api;
    graphics::Fullscreen fullscreen = graphics::Fullscreen::borderless;
    ConsoleSettings console;
};

std::optional<std::uint32_t> number(std::string_view value) {
    if (value.empty() || value.size() > 10 ||
        !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    try {
        const std::string s(value);
        std::size_t used = 0;
        const auto parsed = std::stoul(s, &used);
        if (used == s.size() && parsed <= 0xffffffffu)
            return static_cast<std::uint32_t>(parsed);
    } catch (const std::exception &) {
    }
    return std::nullopt;
}

std::string json_string(std::string_view value) {
    try {
        return nlohmann::json::parse(value).get<std::string>();
    } catch (const std::exception &) {
        return {};
    }
}

std::filesystem::path profile_file(const std::string &name) {
    return profiles_directory() / name / "profile.ini";
}

bool read_profile(const std::string &name, ConsoleSettings &console) {
    const auto path = profile_file(name);
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return false;
    parse_ini(path, [&](std::string_view, std::string_view key, std::string_view value) {
        if (key == "gamertag" && valid_gamertag(json_string(value)))
            console.gamertag = json_string(value);
        else if (key == "xbox_user_id" && valid_xbox_user_id(std::string(value)))
            console.xbox_user_id = std::string(value);
        else if (key == "gamerscore" && number(value))
            console.gamerscore = *number(value);
        else if (key == "age_group" && number(value) && *number(value) <= 3)
            console.age_group = *number(value);
        else if (key == "reputation" && number(value) && *number(value) <= 3)
            console.reputation = *number(value);
        else if (key == "account_tier" && number(value) && *number(value) <= 2)
            console.account_tier = *number(value);
        else if (key == "avatar_color" && number(value) && *number(value) <= 7)
            console.avatar_color = *number(value);
    });
    console.profile = name;
    return true;
}

void write_profile(const ConsoleSettings &console) {
    std::ostringstream out;
    out << "gamertag = " << nlohmann::json(console.gamertag).dump()
        << "\nxbox_user_id = " << console.xbox_user_id << "\ngamerscore = " << console.gamerscore
        << "\nage_group = " << console.age_group << "\nreputation = " << console.reputation
        << "\naccount_tier = " << console.account_tier
        << "\navatar_color = " << console.avatar_color << '\n';
    atomic_write_file(profile_file(console.profile), out.str());
}

void adopt_profile(ConsoleSettings &console) {
    if (valid_profile_name(console.profile) && read_profile(console.profile, console))
        return;
    const auto name = default_profile_name();
    if (read_profile(name, console))
        return;
    console.profile = name;
    console.gamertag = name.substr(0, 15);
    console.xbox_user_id = new_xbox_user_id();
    console.gamerscore = 0;
    console.age_group = ConsoleSettings{}.age_group;
    try {
        write_profile(console);
    } catch (const std::exception &) {
    }
}

struct Override {
    std::string section, key, value;
};
bool ignoring = false;
std::vector<Override> overrides;

bool apply(Settings &result, std::string_view section, std::string_view key, std::string_view value,
           bool plain) {
    const auto text = plain ? std::string(value) : json_string(value);
    if (section == "input") {
        if (key == "capture" && (value == "direct" || value == "window"))
            result.input.capture =
                value == "direct" ? input::Capture::direct : input::Capture::window;
        else if (key == "host_gamepad" && (value == "true" || value == "false"))
            result.input.host_gamepad = value == "true";
        else {
            for (std::size_t i = 0; i < input::control_count; ++i)
                if (key == input::control_id(static_cast<input::Control>(i))) {
                    if (const auto code = number(value); code && *code < 256) {
                        result.input.keys[i] = static_cast<int>(*code);
                        return true;
                    }
                    return false;
                }
            return false;
        }
    } else if (section == "graphics") {
        if (key == "backend" && graphics::parse_backend(value))
            result.backend = graphics::parse_backend(value);
        else if (key == "api" && graphics::parse_api(value))
            result.api = graphics::parse_api(value);
        else if (key == "fullscreen" && graphics::parse_fullscreen(value))
            result.fullscreen = *graphics::parse_fullscreen(value);
        else
            return false;
    } else if (section == "console") {
        auto &console = result.console;
        const auto model = parse_model(value);
        if (key == "profile" && valid_profile_name(text))
            console.profile = text;
        else if (key == "language" && (text.empty() || valid_language(text)))
            console.language = text;
        else if (key == "headset" && (value == "true" || value == "false"))
            console.headset = value == "true";
        else if (key == "keyboard" && (value == "dialog" || value == "default_text"))
            console.keyboard_dialog = value != "default_text";
        else if (key == "system_storage")
            console.system_storage = utf8_path(text);
        else if (key == "series_model" && model && model_target(*model) == Target::scarlett)
            console.series_model = *model;
        else if (key == "one_model" && model && model_target(*model) == Target::durango)
            console.one_model = *model;
        else if (key == "network_mode" && parse_network_mode(value))
            console.network_mode = *parse_network_mode(value);
        else if (key == "sandbox_id" && !text.empty() && text.size() <= 32)
            console.sandbox_id = text;
        else if (key == "achievements" && (value == "true" || value == "false"))
            console.achievements = value == "true";
        else if (key == "achievement_notifications" && (value == "true" || value == "false"))
            console.achievement_notifications = value == "true";
        else
            return false;
    } else if (section == "profile" && plain) {
        auto &console = result.console;
        const std::string val(value);
        if (key == "gamertag" && valid_gamertag(val))
            console.gamertag = val;
        else if (key == "xbox_user_id" && valid_xbox_user_id(val))
            console.xbox_user_id = val;
        else if (key == "gamerscore" && number(value))
            console.gamerscore = *number(value);
        else if (key == "age_group" && number(value) && *number(value) <= 3)
            console.age_group = *number(value);
        else if (key == "reputation" && number(value) && *number(value) <= 3)
            console.reputation = *number(value);
        else if (key == "account_tier" && number(value) && *number(value) <= 2)
            console.account_tier = *number(value);
        else if (key == "avatar_color" && number(value) && *number(value) <= 7)
            console.avatar_color = *number(value);
        else
            return false;
    } else if (section == "libraries") {
        if (key == "view")
            result.library.grid = value != "list";
        else if (key == "path" && !text.empty())
            result.library.directories.emplace_back(utf8_path(text));
        else
            return false;
    } else {
        return false;
    }
    return true;
}

Settings read_saved() {
    Settings result;
    if (ignoring)
        return result;
    parse_ini(config_file(),
              [&](std::string_view section, std::string_view key, std::string_view value) {
                  apply(result, section, key, value, false);
              });
    adopt_profile(result.console);
    return result;
}

Settings read() {
    if (overrides.empty())
        return read_saved();
    auto result = read_saved();
    const auto profile = result.console.profile;
    for (const auto &[section, key, value] : overrides)
        if (section != "profile")
            apply(result, section, key, value, true);
    if (result.console.profile != profile && !read_profile(result.console.profile, result.console))
        throw std::invalid_argument("There is no profile " + result.console.profile);
    for (const auto &[section, key, value] : overrides)
        if (section == "profile")
            apply(result, section, key, value, true);
    return result;
}

void write(const Settings &settings) {
    if (ignoring)
        return;
    std::ostringstream out;
    out << "[input]\ncapture = "
        << (settings.input.capture == input::Capture::direct ? "direct" : "window")
        << "\nhost_gamepad = " << (settings.input.host_gamepad ? "true" : "false") << '\n';
    for (std::size_t i = 0; i < input::control_count; ++i)
        out << input::control_id(static_cast<input::Control>(i)) << " = " << settings.input.keys[i]
            << '\n';
    out << "\n[graphics]\n";
    if (settings.backend)
        out << "backend = " << graphics::backend_name(*settings.backend) << '\n';
    if (settings.api)
        out << "api = " << graphics::api_name(*settings.api) << '\n';
    out << "fullscreen = " << graphics::fullscreen_name(settings.fullscreen) << '\n';
    const auto &console = settings.console;
    out << "\n[console]\nprofile = " << nlohmann::json(console.profile).dump()
        << "\nheadset = " << (console.headset ? "true" : "false")
        << "\nkeyboard = " << (console.keyboard_dialog ? "dialog" : "default_text") << '\n';
    if (!console.language.empty())
        out << "language = " << nlohmann::json(console.language).dump() << '\n';
    if (!console.system_storage.empty())
        out << "system_storage = " << nlohmann::json(path_utf8(console.system_storage)).dump()
            << '\n';
    out << "series_model = " << model_id(console.series_model)
        << "\none_model = " << model_id(console.one_model)
        << "\nnetwork_mode = " << network_mode_id(console.network_mode)
        << "\nsandbox_id = " << nlohmann::json(console.sandbox_id).dump()
        << "\nachievements = " << (console.achievements ? "true" : "false")
        << "\nachievement_notifications = "
        << (console.achievement_notifications ? "true" : "false") << '\n';
    out << "\n[libraries]\nview = " << (settings.library.grid ? "grid" : "list") << '\n';
    for (const auto &directory : settings.library.directories)
        out << "path = " << nlohmann::json(path_utf8(directory)).dump() << '\n';
    atomic_write_file(config_file(), out.str());
}

void check_new_name(const std::string &name) {
    std::error_code error;
    if (!valid_profile_name(name))
        throw std::invalid_argument("A profile name has 1 to 32 letters, digits, spaces, - or _.");
    if (std::filesystem::exists(profile_directory(name), error))
        throw std::invalid_argument("There is a profile with that name.");
}
} // namespace

void ignore_config() { ignoring = true; }
void override_setting(const std::string &section, const std::string &key,
                      const std::string &value) {
    Settings taken;
    if (!apply(taken, section, key, value, true))
        throw std::invalid_argument("No setting " + section + "." + key + " takes " + value);
    overrides.push_back({section, key, value});
}
void load_input_settings() { input::configure(read().input); }
void save_input_settings() {
    auto settings = read_saved();
    settings.input = input::settings();
    write(settings);
}
void load_graphics_settings() {
    const auto settings = read();
    if (settings.backend)
        graphics::select_backend(*settings.backend);
    if (settings.api)
        graphics::select_api(*settings.api);
    graphics::select_fullscreen_mode(settings.fullscreen);
}
void save_graphics_settings() {
    auto settings = read_saved();
    settings.input = input::settings();
    settings.backend = graphics::selected_backend();
    settings.api = graphics::selected_api();
    settings.fullscreen = graphics::fullscreen_mode();
    write(settings);
}
bool valid_gamertag(const std::string &gamertag) {
    const auto characters = std::count_if(gamertag.begin(), gamertag.end(), [](char c) {
        return (static_cast<unsigned char>(c) & 0xc0) != 0x80;
    });
    return characters >= 1 && characters <= 15 &&
           std::none_of(gamertag.begin(), gamertag.end(),
                        [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}
bool valid_xbox_user_id(const std::string &id) {
    return !id.empty() && id.size() <= 20 &&
           std::all_of(id.begin(), id.end(), [](char c) { return c >= '0' && c <= '9'; });
}
ConsoleSettings load_console_settings() { return read().console; }
std::filesystem::path system_menu(const ConsoleSettings &settings) {
    if (settings.system_storage.empty())
        return {};
    std::error_code error;
    const auto dashboard = host::resolve_subpath(settings.system_storage, "Xbox.Dashboard");
    const auto manifest = dashboard.empty() ? std::filesystem::path{}
                                            : host::resolve_subpath(dashboard, "AppxManifest.xml");
    return !manifest.empty() && std::filesystem::is_regular_file(manifest, error)
               ? dashboard
               : std::filesystem::path{};
}
void save_console_settings(const ConsoleSettings &console) {
    auto settings = read_saved();
    settings.input = input::settings();
    settings.console = console;
    if (ignoring)
        return;
    write_profile(console);
    write(settings);
}
std::vector<std::string> profile_names() {
    std::vector<std::string> names;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(profiles_directory(), error)) {
        const auto name = path_utf8(entry.path().filename());
        if (valid_profile_name(name) && std::filesystem::is_regular_file(profile_file(name), error))
            names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return names;
}
std::filesystem::path profile_directory(const std::string &name) {
    return profiles_directory() / name;
}
std::string default_profile_name() {
    const auto name = host::current_user_name();
    return valid_profile_name(name) ? name : ConsoleSettings{}.profile;
}
std::string new_xbox_user_id() {
    std::random_device device;
    std::uniform_int_distribution<int> digit(0, 9);
    std::string id = "2814";
    for (int n = 0; n < 12; ++n)
        id += static_cast<char>('0' + digit(device));
    return id;
}
void create_profile(const ConsoleSettings &profile) {
    check_new_name(profile.profile);
    if (!valid_gamertag(profile.gamertag))
        throw std::invalid_argument("A gamertag has 1 to 15 characters.");
    if (!valid_xbox_user_id(profile.xbox_user_id))
        throw std::invalid_argument("A user ID has 1 to 20 digits.");
    if (profile.age_group > 3)
        throw std::invalid_argument("There is no such age group.");
    write_profile(profile);
}
bool use_profile(ConsoleSettings &settings, const std::string &name) {
    return valid_profile_name(name) && read_profile(name, settings);
}
void rename_profile(ConsoleSettings &settings, const std::string &name) {
    check_new_name(name);
    std::error_code error;
    std::filesystem::rename(profile_directory(settings.profile), profile_directory(name), error);
    if (error)
        throw std::runtime_error("Cannot rename the profile's folder: " + error.message());
    settings.profile = name;
}
bool valid_language(const std::string &language) {
    const auto dash = language.find('-');
    const auto primary = language.substr(0, dash);
    return language.size() <= 35 && primary.size() >= 2 && primary.size() <= 3 &&
           language.back() != '-' && language.find("--") == std::string::npos &&
           std::all_of(primary.begin(), primary.end(),
                       [](char c) { return std::isalpha(static_cast<unsigned char>(c)); }) &&
           std::all_of(language.begin(), language.end(), [](char c) {
               return std::isalnum(static_cast<unsigned char>(c)) || c == '-';
           });
}
std::string host_language() {
    const auto name = host::system_locale_name();
    return valid_language(name) ? name : "en-US";
}
void show_folder(const std::filesystem::path &folder) {
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    host::show_in_file_manager(folder);
}
void delete_profile(const std::string &name) {
    std::error_code error;
    if (valid_profile_name(name))
        std::filesystem::remove_all(profiles_directory() / name, error);
}
LibrarySettings load_library_settings() { return read().library; }
void save_library_settings(const LibrarySettings &library) {
    auto settings = read_saved();
    settings.input = input::settings();
    settings.library = library;
    write(settings);
}
} // namespace xv
