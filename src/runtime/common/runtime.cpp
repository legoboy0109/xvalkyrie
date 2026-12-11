#include "runtime/common/runtime.hpp"
#include "analysis/modules.hpp"
#include "core/settings.hpp"
#include "formats/pe/inspect.hpp"
#include "host/files.hpp"
#include "loader/image.hpp"
#include "shader/console_shader.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <nlohmann/json.hpp>
#include <system_error>
#include <vector>

namespace xv::runtime {
namespace {
std::filesystem::path saves;
std::filesystem::path shader_cache;
ConsoleSettings console;
Target target = Target::scarlett;
} // namespace

const std::filesystem::path &save_directory() { return saves; }
void detail::set_save_directory(std::filesystem::path directory) { saves = std::move(directory); }
const std::filesystem::path &shader_cache_directory() { return shader_cache; }
void detail::set_shader_cache_directory(std::filesystem::path directory) {
    shader_cache = std::move(directory);
    modules::set_shader_cache(shader_cache);
}
const ConsoleSettings &console_settings() { return console; }
const std::vector<Dlc> &installed_dlc() {
    static const auto list = [] {
        const char *const text = std::getenv("XV_DLC");
        std::vector<std::string> rejected;
        auto found = parse_dlc(text ? text : "", &rejected);
        for (const auto &entry : rejected)
            std::fprintf(stderr, "[Runtime] XV_DLC: \"%s\" is no add-on (an ID, or ID=folder)\n",
                         entry.c_str());
        for (const auto &dlc : found) {
            std::error_code error;
            const bool there =
                dlc.folder.empty() || std::filesystem::is_directory(dlc.folder, error);
            std::fprintf(stderr, "[Runtime] add-on %s is installed and licensed%s%s%s\n",
                         dlc.id.c_str(), dlc.folder.empty() ? "" : ", files in ",
                         path_utf8(dlc.folder).c_str(), there ? "" : " (no such folder)");
        }
        std::fflush(stderr);
        return found;
    }();
    return list;
}
void detail::set_console_settings(ConsoleSettings settings) { console = std::move(settings); }
void detail::add_console_gamerscore(std::uint32_t points) { console.gamerscore += points; }
void detail::set_console_target(Target generation) { target = generation; }
ConsoleModel console_model() {
    return model_for(target, target == Target::scarlett ? console.series_model : console.one_model);
}

void Registry::add(std::string_view module, std::string_view symbol, void *function) {
    if (module.empty() || symbol.empty() || !function)
        throw std::invalid_argument("Registry entries need a module, a symbol and a function");
    if (!entries_.emplace(std::pair{lower_ascii(module), std::string(symbol)}, function).second)
        throw std::invalid_argument("Duplicate registry entry");
}
void *Registry::find(std::string_view module, std::string_view symbol) const {
    const auto entry = entries_.find({lower_ascii(module), std::string(symbol)});
    return entry == entries_.end() ? nullptr : entry->second;
}

void Registry::add_api(std::string_view symbol, void *function) {
    if (symbol.empty() || !function)
        throw std::invalid_argument("Registry API entries need a symbol and a function");
    if (!apis_.emplace(std::string(symbol), function).second)
        throw std::invalid_argument("Duplicate registry API entry");
}
void *Registry::find_api(std::string_view symbol) const {
    const auto entry = apis_.find(symbol);
    return entry == apis_.end() ? nullptr : entry->second;
}

bool Registry::has(std::string_view module) const {
    const auto name = lower_ascii(module);
    const auto entry = entries_.lower_bound({name, std::string()});
    return entry != entries_.end() && entry->first.first == name;
}

void Registry::alias(std::string_view other, std::string_view module) {
    const auto name = lower_ascii(module);
    std::vector<std::pair<std::string, void *>> found;
    for (auto entry = entries_.lower_bound({name, std::string()});
         entry != entries_.end() && entry->first.first == name; ++entry)
        found.emplace_back(entry->first.second, entry->second);
    for (const auto &[symbol, function] : found)
        add(other, symbol, function);
}

void Registry::forward(std::string_view module, std::string_view host_module) {
    if (module.empty() || host_module.empty())
        throw std::invalid_argument("Registry forwards need a module and a host module");
    if (!forwards_.emplace(lower_ascii(module), lower_ascii(host_module)).second)
        throw std::invalid_argument("Duplicate registry forward");
}
nlohmann::json Registry::describe() const {
    auto modules = nlohmann::json::object(), forwards = nlohmann::json::object();
    auto apis = nlohmann::json::array();
    for (const auto &[key, function] : entries_)
        modules[key.first].push_back(key.second);
    for (const auto &[module, host] : forwards_)
        forwards[module] = host;
    for (const auto &[symbol, function] : apis_)
        apis.push_back(symbol);
    return {{"modules", std::move(modules)},
            {"forwards", std::move(forwards)},
            {"apis", std::move(apis)}};
}
std::string_view Registry::forwarded(std::string_view module) const {
    const auto entry = forwards_.find(lower_ascii(module));
    return entry == forwards_.end() ? std::string_view{} : entry->second;
}

detail::Binding detail::resolve(const Registry &registry, std::string_view module,
                                std::string_view symbol) {
    if (auto *const function = registry.find(module, symbol))
        return {function, "own"};
    if (auto *const function = registry.find_api(symbol))
        return {function, "own"};
    const auto forwarded = registry.forwarded(module);
    if (forwarded.empty() && !registry.open() && !host_policy_allows(module, symbol))
        return {nullptr, "missing"};
    if (auto *const function = runtime_override(symbol))
        return {function, "own"};
    if (auto *const function = host_export(forwarded.empty() ? module : forwarded, symbol))
        return {function, "host"};
    return {nullptr, "missing"};
}

bool detail::host_policy_allows(std::string_view module, std::string_view symbol) {
    return analysis::host_policy_allows(module, symbol);
}

std::filesystem::path package_directory(const std::filesystem::path &directory) {
    return analysis::package_directory(directory);
}

std::filesystem::path console_system_directory(const std::filesystem::path &executable) {
    return analysis::console_system_directory(executable);
}

bool console_system_module(std::string_view module) {
    return analysis::console_system_module(module);
}

std::filesystem::path detail::title_dll(const std::filesystem::path &directory,
                                        std::string_view module) {
    return analysis::title_dll(directory, module, console_settings().system_storage);
}

bool detail::title_provides(const Registry &registry, const std::filesystem::path &directory,
                            std::string_view module, std::string_view symbol) {
    if (directory.empty() || registry.find(module, symbol) || !registry.forwarded(module).empty())
        return false;
    const auto path = title_dll(directory, module);
    return !path.empty() && analysis::dll_exports(path, symbol);
}

nlohmann::json bind_plan(std::span<const std::uint8_t> file, const Registry &registry,
                         const std::filesystem::path &directory,
                         const std::filesystem::path &system_directory) {
    using json = nlohmann::json;
    const auto contents = pe::inspect(file, pe::Detail::light).at("directory_contents");
    auto imports = json::array(), opaque = json::array(), delayed = json::array();
    std::size_t own = 0, host = 0, title = 0, system = 0, missing = 0;
    const auto from_system = [&](const std::string &module, std::string_view symbol) {
        if (system_directory.empty() || !console_system_module(module))
            return false;
        std::error_code error;
        const auto path = host::resolve_subpath(system_directory, module);
        return !path.empty() && std::filesystem::is_regular_file(path, error) &&
               analysis::dll_exports(path, symbol);
    };
    if (contents.contains("imports")) {
        for (const auto &entry : contents.at("imports")) {
            const auto &module = entry.at("module").get_ref<const std::string &>();
            if (!entry.contains("symbols")) {
                opaque.push_back(module);
                continue;
            }
            for (const auto &item : entry.at("symbols")) {
                const auto symbol = loader::import_label(item);
                const std::string_view origin =
                    from_system(module, symbol) ? "system"
                    : detail::title_provides(registry, directory, module, symbol)
                        ? "title"
                        : detail::resolve(registry, module, symbol).origin;
                ++(origin == "own"      ? own
                   : origin == "host"   ? host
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
            {"host", host},
            {"title", title},
            {"system", system},
            {"missing", missing},
            {"modules_without_symbols", std::move(opaque)},
            {"delay_load_modules", std::move(delayed)}};
}
} // namespace xv::runtime
