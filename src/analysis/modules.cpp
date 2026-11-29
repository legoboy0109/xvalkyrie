#include "analysis/modules.hpp"
#include "analysis/xbdepends_data.hpp"
#include "core/settings.hpp"
#include "formats/appx/manifest.hpp"
#include "formats/pe/inspect.hpp"
#include "host/files.hpp"
#include <algorithm>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace xv::analysis {
namespace {
using json = nlohmann::json;
template <std::size_t N>
bool contains(const std::array<std::string_view, N> &sorted, std::string_view value) {
    return std::binary_search(sorted.begin(), sorted.end(), value);
}

bool matches(const std::string &name, const std::regex &pattern) {
    return std::regex_match(name, pattern);
}
const std::regex api_set{"(api|ext)-ms-win-([a-z0-9]*-)*l[0-9]+-[0-9]+-[0-9]+\\.dll"};
const std::regex os_crt{
    "((api-ms-win-crt-([a-z0-9]*-)*l[0-9]+-[0-9]+-[0-9]+)|msvcrt|ucrtbase)\\.dll"};
const std::regex crt_debug{
    "(((concrt|msvcp|vccorlib|vcruntime|vcamp|vcomp)[0-9]+(_[0-9])?d(_[a-z_]*)?)|(libomp[0-9]+d"
    "\\.x86_64)|ucrtbased|vcruntime140_threadsd|clang_rt\\.asan_dbg_dynamic-x86_64)\\.dll"};
const std::regex crt_release{
    "(((concrt|msvcp|msvcr|vccorlib|vcruntime|vcamp|vcomp)[0-9]+(_[0-9])?(_[a-z_]+)?)|(libomp[0-9]+"
    "\\.x86_64)|clang_rt\\.asan_dynamic-x86_64)\\.dll"};
const std::regex mfc_debug{"mfcm?[0-9]+u?d\\.dll"};
const std::regex mfc_release{"((mfcm?[0-9]+u?)|(mfc[0-9]+[a-z]{3}))\\.dll"};
const std::regex xtf{"xtf[a-z]+\\.dll"};
const std::regex windows_component{"windows\\.[a-z\\.]+\\.dll"};

constexpr std::string_view era_d3d = "d3d11_x.dll", era_tracing = "etwplus.dll";

void append(json &list, const std::set<std::string> &names) {
    for (const auto &name : names)
        list.push_back(name);
}

bool has_manifest_file(const std::filesystem::path &folder, std::string_view file_name) {
    std::error_code error;
    const auto resolved = host::resolve_subpath(folder, file_name);
    return !resolved.empty() && std::filesystem::is_regular_file(resolved, error);
}

std::string package_identity_name(const std::filesystem::path &folder) {
    try {
        const auto manifest_path = host::resolve_subpath(folder, "AppxManifest.xml");
        if (manifest_path.empty())
            return {};
        const auto bytes = host::read_snapshot(manifest_path, appx::manifest_limit);
        const std::string_view xml(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        const auto identity = xml.find("<Identity");
        const auto end = xml.find('>', identity);
        if (identity == std::string_view::npos || end == std::string_view::npos)
            return {};
        const auto element = xml.substr(identity, end - identity);
        const auto name = element.find(" Name=\"");
        if (name == std::string_view::npos)
            return {};
        const auto value = element.substr(name + 7);
        return std::string(value.substr(0, value.find('"')));
    } catch (const std::exception &) {
        return {};
    }
}

std::vector<std::filesystem::path>
framework_directories(const std::filesystem::path &package,
                      const std::filesystem::path &system_storage) {
    std::error_code absolute_error;
    auto root = std::filesystem::absolute(package, absolute_error).lexically_normal();
    if (!root.has_filename())
        root = root.parent_path();
    static std::mutex mutex;
    static std::map<std::pair<std::filesystem::path, std::filesystem::path>,
                    std::vector<std::filesystem::path>>
        known;
    const std::lock_guard lock(mutex);
    const auto cache_key = std::pair{root, system_storage};
    if (const auto found = known.find(cache_key); found != known.end())
        return found->second;
    auto &folders = known[cache_key];
    try {
        const auto manifest_path = host::resolve_subpath(root, "AppxManifest.xml");
        if (manifest_path.empty())
            return folders;
        const auto manifest =
            appx::inspect_manifest(host::read_snapshot(manifest_path, appx::manifest_limit));
        std::set<std::string> wanted;
        for (const auto &name : manifest.at("dependencies"))
            wanted.insert(name.get<std::string>());
        std::error_code error;
        std::vector<std::filesystem::path> places{root.parent_path()};
        if (!system_storage.empty() &&
            !std::filesystem::equivalent(system_storage, places[0], error))
            places.push_back(system_storage);
        for (const auto &place : places) {
            if (wanted.empty())
                break;
            for (const auto &entry : std::filesystem::directory_iterator(place, error))
                if (entry.is_directory(error) && entry.path() != root &&
                    has_manifest_file(entry.path(), "AppxManifest.xml") &&
                    wanted.erase(package_identity_name(entry.path())))
                    folders.push_back(entry.path());
        }
    } catch (const std::exception &) {
    }
    return folders;
}

std::string symbol_label(const json &symbol) {
    return symbol.contains("name")
               ? symbol.at("name").get<std::string>()
               : "#" + std::to_string(symbol.at("ordinal").get<std::uint64_t>());
}
} // namespace

ModuleClass classify_module(std::string_view file_name) {
    const auto name = lower_ascii(file_name);
    using namespace data;
    if (matches(name, api_set))
        return {matches(name, os_crt) ? "os_crt" : "api_set", !matches(name, os_crt), false};
    if (matches(name, crt_debug))
        return {"crt", false, true};
    if (matches(name, crt_release))
        return {"crt", false, false};
    if (matches(name, mfc_debug) || matches(name, mfc_release))
        return {"mfc", false, matches(name, mfc_debug)};
    if (matches(name, xtf))
        return {"xtf", false, true};
    if (matches(name, windows_component))
        return {"windows_component", true, false};
    if (contains(core_os, name))
        return {matches(name, os_crt) ? "os_crt" : "core_os", !matches(name, os_crt), false};
    if (contains(win32_legacy, name))
        return {"win32_legacy", true, false};
    if (contains(system_os, name))
        return {"system_os", true, false};
    if (contains(game_os_only, name))
        return {"game_os_only", false, false};
    if (contains(pc_only, name))
        return {"pc_only", true, false};
    if (contains(pc_vendor, name))
        return {"pc_vendor", false, false};
    if (contains(legacy_dxsdk_debug, name))
        return {"legacy_dxsdk", false, true};
    if (contains(legacy_dxsdk, name))
        return {"legacy_dxsdk", false, false};
    if (contains(gdk, name))
        return {"gdk", false, false};
    if (contains(dev_only_gdk, name))
        return {"gdk", false, true};
    if (contains(d3d_legacy, name))
        return {"d3d_legacy", false, false};
    if (contains(d3d_stock, name))
        return {"d3d_stock", false, false};
    if (contains(d3d_xbox_one, name))
        return {"d3d_xbox_one", false, false};
    if (contains(d3d_scarlett, name))
        return {"d3d_scarlett", false, false};
    if (contains(legacy_era, name))
        return {"legacy_era", true, false};
    if (name == era_d3d || name == "dstorage_x.dll")
        return {"d3d_xbox_one", false, false};
    if (name == "dstorage_xs.dll" || name == "aco_xbox.dll" || name == "xdxcompiler_xs.dll")
        return {"d3d_scarlett", false, false};
    if (name == "lamparray.dll")
        return {"gdk", false, false};
    if (name == "toolhelpx.dll")
        return {"game_os_only", false, true};
    if (name == era_tracing)
        return {"legacy_era", false, false};
    return {"unknown", false, false};
}

bool is_game_os_api(std::string_view symbol) {
    static constexpr std::string_view seen[] = {"RtlAddFunctionTable", "RtlDeleteFunctionTable",
                                                "VerSetConditionMask", "VerifyVersionInfoW"};
    return contains(data::game_os_apis, symbol) ||
           contains(data::additional_game_os_apis, symbol) ||
           std::find(std::begin(seen), std::end(seen), symbol) != std::end(seen);
}

json import_profile(const json &pe_report) {
    const auto &contents = pe_report.at("directory_contents");
    auto modules = json::array();
    std::set<std::string> scarlett, xbox_one, pc, era, pc_modules, dev_only, unknown, outside;
    std::size_t inside = 0;
    for (const auto *key : {"imports", "delay_imports"}) {
        if (!contents.contains(key))
            continue;
        for (const auto &entry : contents.at(key)) {
            const auto &name = entry.at("module").get_ref<const std::string &>();
            const auto kind = classify_module(name);
            const std::string_view category = kind.category;
            modules.push_back({{"module", name},
                               {"category", category},
                               {"delay_load", std::string_view(key) == "delay_imports"},
                               {"development_only", kind.development_only}});
            if (category == "d3d_scarlett")
                scarlett.insert(name);
            else if (category == "d3d_xbox_one")
                xbox_one.insert(name);
            else if (category == "d3d_stock" || category == "d3d_legacy")
                pc.insert(name);
            else if (category == "legacy_era")
                era.insert(name);
            else if (category == "pc_only" || category == "pc_vendor" || category == "system_os" ||
                     category == "mfc")
                pc_modules.insert(name);
            else if (category == "unknown")
                unknown.insert(name);
            if (kind.development_only)
                dev_only.insert(name);
            if (!kind.os_surface || !entry.contains("symbols"))
                continue;
            for (const auto &symbol : entry.at("symbols")) {
                if (!symbol.contains("name"))
                    continue;
                const auto &api = symbol.at("name").get_ref<const std::string &>();
                if (is_game_os_api(api))
                    ++inside;
                else
                    outside.insert(name + "!" + api);
            }
        }
    }
    const bool durango = !xbox_one.empty() || !era.empty();
    const bool desktop = !pc.empty() && era.empty();
    const auto runtimes = int{!scarlett.empty()} + int{durango} + int{desktop};
    auto findings = json::array();
    const auto finding = [&](const char *text, const std::set<std::string> &names) {
        if (names.empty())
            return;
        json item{{"finding", text}, {"names", json::array()}};
        append(item["names"], names);
        findings.push_back(std::move(item));
    };
    if (runtimes > 1)
        findings.push_back({{"finding", "modules of more than one target in one image"}});
    finding("Xbox One ERA module; not part of the GDK application model", era);
    finding("module xbdepends lists as unavailable to Game OS titles", pc_modules);
    finding("development-only module", dev_only);
    finding("module not in the xbdepends tables; a title-local DLL or unrecognized", unknown);
    finding("OS import name outside the xbdepends Game OS API list", outside);
    return {
        {"basis", "microsoft/Xbox-GDK-Samples xbdepends tables; file names and API spellings only"},
        {"target_indication", runtimes > 1        ? "mixed"
                              : !scarlett.empty() ? "scarlett"
                              : durango           ? "xbox_one"
                              : desktop           ? "pc"
                                                  : "unknown"},
        {"modules", std::move(modules)},
        {"game_os_api_names", inside},
        {"findings", std::move(findings)}};
}

std::optional<Target> console_target(const json &profile) {
    const auto &indication = profile.at("target_indication").get_ref<const std::string &>();
    if (indication == "xbox_one")
        return Target::durango;
    if (indication == "scarlett")
        return Target::scarlett;
    return std::nullopt;
}

std::optional<Target> title_target(std::span<const std::uint8_t> file) {
    return console_target(import_profile(pe::inspect(file, pe::Detail::light)));
}

bool windows_app(std::span<const std::uint8_t> file) {
    const auto report = pe::inspect(file, pe::Detail::light);
    constexpr std::uint64_t app_container = 0x1000;
    return !console_target(import_profile(report)) &&
           (report.at("dll_characteristics").get<std::uint64_t>() & app_container);
}

std::filesystem::path package_directory(const std::filesystem::path &directory) {
    auto folder = directory;
    for (int depth = 0; depth < 8 && !folder.empty(); ++depth) {
        if (has_manifest_file(folder, "AppxManifest.xml") ||
            has_manifest_file(folder, "MicrosoftGame.config"))
            return folder;
        if (folder == folder.parent_path())
            break;
        folder = folder.parent_path();
    }
    return directory;
}

std::filesystem::path console_system_directory(const std::filesystem::path &executable) {
    std::error_code error;
    const auto package =
        package_directory(std::filesystem::absolute(executable, error).parent_path());
    for (const auto &root : {package, package.parent_path()}) {
        const auto folder = host::resolve_subpath(root, "EmbeddedXvd/Windows/System32");
        if (!folder.empty() && std::filesystem::is_directory(folder, error))
            return folder;
    }
    return {};
}

bool console_system_module(std::string_view module) {
    const auto name = lower_ascii(module);
    for (const auto *computing :
         {"xg_x.dll", "xg.dll", "xg_xs.dll", "dxcompiler_x.dll", "dxcompiler_xs.dll",
          "xdxcompiler_xs.dll", "aco_xbox.dll", "scdxil.dll", "dxbc2dxil_xs.dll"})
        if (name == computing)
            return true;
    return false;
}

std::filesystem::path title_dll(const std::filesystem::path &directory, std::string_view module,
                                const std::filesystem::path &system_storage) {
    auto name = lower_ascii(module);
    if (directory.empty() || name.empty() || name.find_first_of("\\/:") != std::string::npos)
        return {};
    if (name.find('.') == std::string::npos)
        name += ".dll";
    const auto root = package_directory(directory);
    std::error_code error;
    for (auto folder = directory;; folder = folder.parent_path()) {
        if (const auto direct = host::resolve_subpath(folder, name);
            !direct.empty() && std::filesystem::is_regular_file(direct, error))
            return direct;
        for (const auto *sub :
             {"Data/Plugins", "Data/Plugins/x86_64", "Plugins", "Plugins/x86_64"}) {
            const auto candidate = host::resolve_subpath(folder, std::string(sub) + "/" + name);
            if (!candidate.empty() && std::filesystem::is_regular_file(candidate, error))
                return candidate;
        }
        for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
            if (!entry.is_directory(error))
                continue;
            const auto dir_name = lower_ascii(path_utf8(entry.path().filename()));
            if (dir_name.ends_with("_data")) {
                for (const auto *sub : {"Plugins", "Plugins/x86_64"}) {
                    const auto candidate =
                        host::resolve_subpath(entry.path(), std::string(sub) + "/" + name);
                    if (!candidate.empty() && std::filesystem::is_regular_file(candidate, error))
                        return candidate;
                }
            }
        }
        if (folder == root || folder == folder.parent_path())
            break;
    }
    for (const auto &folder : framework_directories(root, system_storage)) {
        const auto candidate = host::resolve_subpath(folder, name);
        if (!candidate.empty() && std::filesystem::is_regular_file(candidate, error))
            return candidate;
    }
    return {};
}

bool dll_exports(const std::filesystem::path &path, std::string_view symbol) {
    try {
        const auto report =
            pe::inspect(host::read_snapshot(path, 256 * 1024 * 1024), pe::Detail::light);
        const auto &contents = report.at("directory_contents");
        if (!(report.at("characteristics").get<std::uint64_t>() & 0x2000) ||
            !contents.contains("exports"))
            return false;
        for (const auto &exported : contents.at("exports").at("symbols")) {
            if (exported.contains("forwarder"))
                continue;
            if (symbol == "#" + std::to_string(exported.at("ordinal").get<std::uint64_t>()))
                return true;
            for (const auto &exported_name : exported.at("names"))
                if (exported_name.get_ref<const std::string &>() == symbol)
                    return true;
        }
    } catch (const std::exception &) {
    }
    return false;
}

bool host_policy_allows(std::string_view module, std::string_view symbol) {
    if (symbol.starts_with('#'))
        return false;
    const auto kind = classify_module(module);
    const std::string_view category = kind.category;
    if (category == "crt" || category == "os_crt")
        return true;
    return (category == "api_set" || category == "core_os" || category == "win32_legacy") &&
           is_game_os_api(symbol);
}

json static_bind_plan(std::span<const std::uint8_t> file, const std::filesystem::path &directory,
                      const std::filesystem::path &system_directory) {
    const auto contents = pe::inspect(file, pe::Detail::light).at("directory_contents");
    auto imports = json::array(), opaque = json::array(), delayed = json::array();
    std::size_t own = 0, host_count = 0, title = 0, system = 0, missing = 0;

    const auto from_system = [&](const std::string &module, std::string_view symbol) {
        if (system_directory.empty() || !console_system_module(module))
            return false;
        std::error_code error;
        const auto path = host::resolve_subpath(system_directory, module);
        return !path.empty() && std::filesystem::is_regular_file(path, error) &&
               dll_exports(path, symbol);
    };
    const auto from_title = [&](std::string_view module, std::string_view symbol) {
        if (directory.empty())
            return false;
        const auto path = title_dll(directory, module);
        return !path.empty() && dll_exports(path, symbol);
    };
    const auto console_module = [](std::string_view module) {
        const auto cat = classify_module(module).category;
        return cat == "d3d_xbox_one" || cat == "d3d_scarlett" || cat == "gdk" ||
               cat == "legacy_era" || cat == "game_os_only";
    };

    if (contents.contains("imports")) {
        for (const auto &entry : contents.at("imports")) {
            const auto &module = entry.at("module").get_ref<const std::string &>();
            if (!entry.contains("symbols")) {
                opaque.push_back(module);
                continue;
            }
            for (const auto &item : entry.at("symbols")) {
                const auto symbol = symbol_label(item);
                const std::string_view origin = from_system(module, symbol)          ? "system"
                                                : from_title(module, symbol)         ? "title"
                                                : host_policy_allows(module, symbol) ? "host"
                                                : console_module(module)             ? "own"
                                                                                     : "missing";
                ++(origin == "own"      ? own
                   : origin == "host"   ? host_count
                   : origin == "title"  ? title
                   : origin == "system" ? system
                                        : missing);
                imports.push_back({{"module", module}, {"symbol", symbol}, {"origin", origin}});
            }
        }
    }
    if (contents.contains("delay_imports"))
        for (const auto &entry : contents.at("delay_imports"))
            delayed.push_back(entry.at("module"));
    return {{"imports", std::move(imports)},
            {"own", own},
            {"host", host_count},
            {"title", title},
            {"system", system},
            {"missing", missing},
            {"modules_without_symbols", std::move(opaque)},
            {"delay_load_modules", std::move(delayed)}};
}
} // namespace xv::analysis
