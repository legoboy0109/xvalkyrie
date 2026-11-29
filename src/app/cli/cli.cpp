#include "app/cli/cli.hpp"
#include "analysis/assessment.hpp"
#include "analysis/modules.hpp"
#include "core/settings.hpp"
#include "formats/appx/manifest.hpp"
#include "formats/gdk/game_config.hpp"
#include "formats/pe/inspect.hpp"
#include "formats/xvd/identify.hpp"
#include "host/files.hpp"
#include "launcher/debug.hpp"
#include "launcher/launch.hpp"
#include "loader/image.hpp"
#include "shader/console_shader.hpp"
#ifdef XV_HAS_VULKAN_BACKEND
#include "backends/graphics/vulkan/offscreen.hpp"
#endif
#ifdef _WIN32
#include "runtime/common/runtime.hpp"
#include "runtime/console.hpp"
#include "runtime/libs/d3d12_x/d3d12_x.hpp"
#endif
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace xv::cli {
namespace {
std::vector<std::uint8_t> read_title(const std::filesystem::path &path) {
    return host::read_snapshot(title_executable(path), 256 * 1024 * 1024);
}
std::vector<std::uint8_t> pipeline_root_signature(std::filesystem::path shader_path) {
    shader_path.replace_extension(".rts0");
    std::error_code error;
    if (!std::filesystem::is_regular_file(shader_path, error))
        return {};
    return host::read_snapshot(shader_path, 1024 * 1024);
}
nlohmann::json inspect_file(const std::filesystem::path &path) {
    return pe::inspect(read_title(path));
}
nlohmann::json config_report(const std::filesystem::path &path) {
    return gdk::inspect_config(host::read_snapshot(path, gdk::config_limit));
}
#ifdef _WIN32
BindPlanner live_bind_planner() {
    return [](std::span<const std::uint8_t> bytes, std::optional<Target> target,
              const std::filesystem::path &directory, const std::filesystem::path &system_dir) {
        return runtime::bind_plan(
            bytes, target ? runtime::console_registry(*target) : runtime::title_registry(bytes),
            directory, system_dir);
    };
}
#endif
} // namespace

const std::string_view commands =
    "  xvboot inspect FILE | inspect-config MicrosoftGame.config\n"
    "  xvboot inspect-manifest AppxManifest.xml\n"
    "  xvboot assess FILE [--config MicrosoftGame.config --entry NAME]\n"
    "  xvboot map FILE [--base HEX]     lay out the image; never runs it\n"
    "  xvboot inspect-package FILE      identify an XVD/XVC header; never opens it\n"
    "  xvboot bind FILE                 show where each import would bind; never runs it\n"
    "  xvboot properties FILE           all of that in one report, as the window shows it\n"
    "  xvboot modules durango|scarlett  the console modules and functions implemented here\n"
    "  xvboot shader-probe [--compile] [--spirv]\n"
    "                                   what stops the translation of the shader code on each\n"
    "                                   line of the input, as hexadecimal words\n"
    "  xvboot shader-source FILE        the HLSL made for one of the shaders of such a folder\n"
    "  xvboot shader-corpus FOLDER [--compile] [--spirv]\n"
    "                                   how many of the shaders a run left there with\n"
    "                                   XV_SHADER_CODE are translated, and what stops the rest;\n"
    "                                   with --compile, the host's compiler is asked as well\n"
    "  xvboot shader-journal JOURNAL OUT [--all]\n"
    "                                   the shaders of a title's journal in the shader cache that\n"
    "                                   this version has not made (all with --all), as such a\n"
    "                                   folder: OUT/heaps for those that read the heaps, which\n"
    "                                   shader-corpus takes with XV_HEAP_SHADERS=1, OUT/plain\n"
    "  xvboot vulkan-check              verify the host Vulkan adapter with an offscreen pass\n";

std::optional<int> run(const std::vector<std::string> &args) {
    const auto argc = args.size();
    if (argc < 2)
        return std::nullopt;
    if (const auto *const heaps = std::getenv("XV_HEAP_SHADERS"); heaps && *heaps == '1')
        shader::use_heap_shaders(true);
    const std::string &command = args[1];
    if (argc == 3 && command == "inspect") {
        std::cout << inspect_file(utf8_path(args[2])).dump(2) << '\n';
        return 0;
    }
    if (argc == 3 && command == "inspect-config") {
        std::cout << config_report(utf8_path(args[2])).dump(2) << '\n';
        return 0;
    }
    if (command == "assess" &&
        (argc == 3 || (argc == 7 && args[3] == "--config" && args[5] == "--entry"))) {
        const auto pe = inspect_file(utf8_path(args[2]));
        auto report = analysis::assess(pe);
        if (argc == 7)
            report["config_evidence"] =
                analysis::compare_declaration(pe, config_report(utf8_path(args[4])), args[6]);
        std::cout << report.dump(2) << '\n';
        return 0;
    }
    if (argc == 3 && command == "inspect-manifest") {
        const auto bytes = host::read_snapshot(utf8_path(args[2]), appx::manifest_limit);
        std::cout << appx::inspect_manifest(bytes).dump(2) << '\n';
        return 0;
    }
    if (argc == 3 && command == "inspect-package") {
        const auto prefix = host::read_prefix(utf8_path(args[2]), xvd::header_size);
        std::cout << xvd::identify(prefix.bytes, prefix.file_size).dump(2) << '\n';
        return 0;
    }
    if (command == "map" && (argc == 3 || (argc == 5 && args[3] == "--base"))) {
        loader::MapOptions options;
        if (argc == 5) {
            std::size_t used = 0;
            options.guest_base = std::stoull(args[4], &used, 16);
            if (used != args[4].size())
                throw std::invalid_argument("--base expects a hexadecimal guest address");
        }
        const auto bytes = read_title(utf8_path(args[2]));
        std::cout << loader::MappedImage(bytes, options).report().dump(2) << '\n';
        return 0;
    }
    if (argc == 3 && command == "properties") {
#ifdef _WIN32
        const auto report = title_properties(utf8_path(args[2]), live_bind_planner());
#else
        const auto report = title_properties(utf8_path(args[2]));
#endif
        std::cout << report.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        return 0;
    }
    if (argc == 3 && command == "bind") {
        const auto target_path = utf8_path(args[2]);
        const auto exec_path = title_executable(target_path);
        const auto bytes = host::read_snapshot(exec_path, 256 * 1024 * 1024);
        const auto exec_dir = std::filesystem::absolute(exec_path).parent_path();
        const auto sys_dir = analysis::console_system_directory(exec_path);
#ifdef _WIN32
        std::cout
            << runtime::bind_plan(bytes, runtime::title_registry(bytes), exec_dir, sys_dir).dump(2)
            << '\n';
#else
        std::cout << analysis::static_bind_plan(bytes, exec_dir, sys_dir).dump(2) << '\n';
#endif
        return 0;
    }
    if (argc >= 5 && argc <= 7 && command == "shader-program") {
        const auto read = [](const std::string &path_str) {
            std::ifstream file(utf8_path(path_str), std::ios::binary);
            return std::vector<char>(std::istreambuf_iterator<char>(file), {});
        };
        const auto code = read(args[3]), signature = read(args[4]),
                   layout = argc >= 6 ? read(args[5]) : std::vector<char>{},
                   records = argc == 7 ? read(args[6]) : std::vector<char>{};
        const std::span<const std::uint8_t> bound{
            reinterpret_cast<const std::uint8_t *>(records.data()), records.size()};
        std::vector<std::uint32_t> words(code.size() / 4);
        std::memcpy(words.data(), code.data(), words.size() * 4);
        std::string why;
        const auto stage = !args[2].empty() && args[2][0] == 'v' ? shader::ShaderStage::vertex
                                                                 : shader::ShaderStage::pixel;
        const auto source = shader::console_program_source(
            stage, words,
            {reinterpret_cast<const std::uint8_t *>(signature.data()), signature.size()}, &why,
            {reinterpret_cast<const std::uint8_t *>(layout.data()), layout.size()}, bound);
        std::cout << (source ? *source : "stopped: " + why) << std::endl;
        if (source) {
            const auto compiled = shader::console_program_shader(
                stage, words,
                {reinterpret_cast<const std::uint8_t *>(signature.data()), signature.size()},
                {reinterpret_cast<const std::uint8_t *>(layout.data()), layout.size()}, &why,
                bound);
            std::cout << (compiled.empty()
                              ? "not compiled: " + why
                              : "compiled: " + std::to_string(compiled.size()) + " bytes")
                      << std::endl;
        }
        return source ? 0 : 1;
    }
    if (command == "shader-probe" && argc >= 2 && argc <= 4) {
        bool compile_flag = false;
        auto format = shader::BytecodeFormat::dxbc;
        for (std::size_t i = 2; i < argc; ++i) {
            if (args[i] == "--compile")
                compile_flag = true;
            else if (args[i] == "--spirv")
                format = shader::BytecodeFormat::spirv;
            else
                return std::nullopt;
        }
        auto report = nlohmann::json::array();
        for (std::string line; std::getline(std::cin, line);) {
            std::vector<std::uint32_t> words;
            for (std::size_t at = 0, used = 0; at < line.size(); at += used) {
                while (at < line.size() && std::isspace(static_cast<unsigned char>(line[at])))
                    ++at;
                if (at == line.size())
                    break;
                words.push_back(static_cast<std::uint32_t>(std::stoul(line.substr(at), &used, 16)));
            }
            report.push_back(shader::console_shader_probe(words, compile_flag, nullptr, format));
        }
        std::cout << report.dump() << '\n';
        return 0;
    }
    if (command == "shader-corpus" && argc >= 3 && argc <= 5) {
        bool compile_flag = false;
        auto format = shader::BytecodeFormat::dxbc;
        for (std::size_t i = 3; i < argc; ++i) {
            if (args[i] == "--compile")
                compile_flag = true;
            else if (args[i] == "--spirv")
                format = shader::BytecodeFormat::spirv;
            else
                return std::nullopt;
        }
        std::map<std::string, std::vector<std::string>> stopped;
        std::map<std::string, std::uint32_t> where;
        std::size_t translated = 0, shaders = 0;
        for (const auto &entry : std::filesystem::directory_iterator(utf8_path(args[2]))) {
            const auto name = path_utf8(entry.path().stem());
            if (entry.path().extension() != ".dxbc" || name.size() < 2)
                continue;
            const auto stage = name.back() == 'v'   ? shader::ShaderStage::vertex
                               : name.back() == 'p' ? shader::ShaderStage::pixel
                               : name.back() == 'c' ? shader::ShaderStage::compute
                               : name.back() == 'm' ? shader::ShaderStage::mesh
                                                    : shader::ShaderStage(-1);
            if (stage == shader::ShaderStage(-1))
                continue;
            ++shaders;
            std::string why;
            std::uint32_t at = ~0u;
            const auto bytes = host::read_snapshot(entry.path(), 64 * 1024 * 1024);
            const auto source = shader::console_shader_source(
                stage, bytes, &why, &at, pipeline_root_signature(entry.path()));
            if (source && compile_flag) {
                why = shader::console_shader_errors(stage, *source, format);
                if (const auto error = why.find("error"); error != std::string::npos)
                    why = why.substr(error);
                why = why.substr(0, why.find('\n'));
                if (!why.empty())
                    why = "the host's compiler: " + why;
            }
            if (source && why.empty()) {
                ++translated;
                continue;
            }
            if (stopped[why].empty())
                where[why] = at;
            stopped[why].push_back(name);
        }
        auto reasons = nlohmann::json::array();
        for (const auto &[why, names] : stopped) {
            reasons.push_back({{"reason", why}, {"shaders", names.size()}, {"first", names[0]}});
            if (where[why] != ~0u)
                reasons.back()["at"] = 4 * where[why];
        }
        std::sort(reasons.begin(), reasons.end(), [](const auto &a, const auto &b) {
            return a["shaders"].template get<std::size_t>() >
                   b["shaders"].template get<std::size_t>();
        });
        std::cout << nlohmann::json{{"shaders", shaders},
                                    {"translated", translated},
                                    {"stopped", reasons}}
                         .dump(2)
                  << '\n';
        return 0;
    }
    if ((argc == 4 || (argc == 5 && args[4] == "--all")) && command == "shader-journal") {
        const auto out = utf8_path(args[3]);
        std::size_t written = 0;
        for (const auto &entry :
             shader::journal_shaders(shader_cache_folder(), utf8_path(args[2]))) {
            if (argc == 4 && entry.state == shader::JournalShader::State::made)
                continue;
            const auto bytes = host::read_snapshot(entry.file, 64 * 1024 * 1024);
            if (bytes.size() < 32)
                continue;
            std::uint32_t sizes[2];
            std::memcpy(sizes, bytes.data() + 24, sizeof sizes);
            if (32ull + sizes[0] + sizes[1] > bytes.size())
                continue;
            const auto folder = out / (entry.heaps ? "heaps" : "plain");
            std::filesystem::create_directories(folder);
            const auto name = entry.hash + "-" + "vpc123m"[static_cast<int>(entry.stage)];
            std::ofstream(folder / (name + ".dxbc"), std::ios::binary)
                .write(reinterpret_cast<const char *>(bytes.data() + 32), sizes[0]);
            const auto code = shader::console_shader_code(
                std::span<const std::uint8_t>(bytes).subspan(32, sizes[0]));
            std::ofstream(folder / (name + ".bin"), std::ios::binary)
                .write(reinterpret_cast<const char *>(code.data()),
                       static_cast<std::streamsize>(code.size() * 4));
            if (sizes[1])
                std::ofstream(folder / (name + ".rts0"), std::ios::binary)
                    .write(reinterpret_cast<const char *>(bytes.data() + 32 + sizes[0]), sizes[1]);
            ++written;
        }
        std::cout << written << " shaders\n";
        return 0;
    }
    if ((argc == 4 || argc == 5) && command == "shader-precompile") {
        const auto work =
            shader::precompile_shaders(utf8_path(args[2]), utf8_path(args[3]),
                                       argc == 5 ? static_cast<unsigned>(std::stoul(args[4])) : 8);
        while (!work->finished)
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::cout << nlohmann::json{{"total", work->total.load()},
                                    {"made", work->made.load()},
                                    {"failed", work->failed.load()}}
                         .dump()
                  << '\n';
        return 0;
    }
    if ((argc == 3 || argc == 4) && command == "pipeline-warm") {
#ifdef _WIN32
        runtime::detail::set_shader_cache_directory(utf8_path(args[2]));
        const auto made = runtime::modules::d3d12x::warm_pipelines(
            argc == 4 ? static_cast<unsigned>(std::stoul(args[3])) : 1);
        std::cout << nlohmann::json{{"made", made}}.dump() << '\n';
        return 0;
#else
        throw std::runtime_error("pipeline-warm requires the Windows Direct3D 12 runtime");
#endif
    }
    if ((argc == 3 || (argc == 4 && args[3] == "--spirv")) && command == "shader-host") {
        const auto file = utf8_path(args[2]);
        const auto name = path_utf8(file.stem());
        const auto stage = name.ends_with('v')   ? shader::ShaderStage::vertex
                           : name.ends_with('p') ? shader::ShaderStage::pixel
                           : name.ends_with('m') ? shader::ShaderStage::mesh
                                                 : shader::ShaderStage::compute;
        const auto model = argc == 4                            ? shader::HostShaderModel::spirv
                           : stage == shader::ShaderStage::mesh ? shader::HostShaderModel::sm6
                                                                : shader::HostShaderModel::sm5;
        const auto made =
            shader::host_shader(stage, host::read_snapshot(file, 64 * 1024 * 1024), model);
        std::cout << made.size() << " bytes, "
                  << shader::host_shader_note(stage, host::read_snapshot(file, 64 << 20)) << '\n';
        return made.empty() ? 1 : 0;
    }
    if (argc == 3 && command == "shader-source") {
        const auto file = utf8_path(args[2]);
        const auto name = path_utf8(file.stem());
        const auto stage = name.ends_with('v')   ? shader::ShaderStage::vertex
                           : name.ends_with('p') ? shader::ShaderStage::pixel
                           : name.ends_with('m') ? shader::ShaderStage::mesh
                                                 : shader::ShaderStage::compute;
        std::string why;
        std::uint32_t at = ~0u;
        const auto source =
            shader::console_shader_source(stage, host::read_snapshot(file, 64 * 1024 * 1024), &why,
                                          &at, pipeline_root_signature(file));
        if (!source) {
            if (at != ~0u)
                why += " at " + std::to_string(at);
            std::cerr << why << '\n';
            return 1;
        }
        std::cout << *source;
        return 0;
    }
    if (argc == 3 && command == "modules") {
        if (args[2] != "durango" && args[2] != "scarlett")
            throw std::invalid_argument("modules expects durango or scarlett");
#ifdef _WIN32
        const auto target = args[2] == "durango" ? Target::durango : Target::scarlett;
        std::cout << runtime::console_registry(target).describe().dump(2) << '\n';
        return 0;
#else
        throw std::runtime_error("Console runtime modules are not built on Linux yet");
#endif
    }
    if (argc == 2 && command == "vulkan-check") {
#ifdef XV_HAS_VULKAN_BACKEND
        const auto result = graphics::vulkan::self_check();
        const nlohmann::json report{{"backend", "host_vulkan"},
                                    {"adapter", result.adapter},
                                    {"operation", "offscreen_rgba8_clear"},
                                    {"width", 37},
                                    {"height", 23},
                                    {"pixels_verified", result.pixels.size()},
                                    {"guest_commands_executed", false}};
        std::cout << report.dump(2) << '\n';
        return 0;
#else
        throw std::runtime_error("Built without Vulkan backend");
#endif
    }
    return std::nullopt;
}
} // namespace xv::cli
