#define CATCH_CONFIG_MAIN
#include "backends/graphics/backend.hpp"
#include "core/achievements.hpp"
#include "core/settings.hpp"
#include "core/target.hpp"
#include "formats/pe/inspect.hpp"
#include "host/files.hpp"
#include "shader/console_shader.hpp"
#ifdef XV_HAS_VULKAN_BACKEND
#include "backends/graphics/vulkan/context.hpp"
#endif
#include <catch2/catch.hpp>
#ifdef _WIN32
#include <windows.h>

#include "backends/graphics/dxvk/host.hpp"
#endif

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#ifdef _WIN32
extern "C" {
__declspec(dllexport) extern const unsigned int D3D12SDKVersion = XV_AGILITY_VERSION;
__declspec(dllexport) extern const char *D3D12SDKPath = ".\\D3D12\\";
}

namespace {
char running[256];
struct Running : Catch::TestEventListenerBase {
    using TestEventListenerBase::TestEventListenerBase;
    void testCaseStarting(const Catch::TestCaseInfo &test) override {
        strncpy_s(running, test.name.c_str(), _TRUNCATE);
    }
};
LPTOP_LEVEL_EXCEPTION_FILTER earlier_filter = nullptr;
LONG WINAPI uncaught(EXCEPTION_POINTERS *exception) {
    const auto *const record = exception->ExceptionRecord;
    const auto address = reinterpret_cast<std::uintptr_t>(record->ExceptionAddress);
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(record->ExceptionAddress), &module))
        GetModuleFileNameW(module, name, MAX_PATH);
    std::fprintf(
        stderr, "\nexception 0x%08lx at %ls+0x%llx (data %llx) in the test \"%s\"\n",
        record->ExceptionCode, name,
        static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(module)),
        static_cast<unsigned long long>(
            record->NumberParameters > 1 ? record->ExceptionInformation[1] : 0),
        running);
    std::fflush(stderr);
    return earlier_filter ? earlier_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
}
const struct Uncaught {
    Uncaught() { earlier_filter = SetUnhandledExceptionFilter(&uncaught); }
} uncaught_filter;
} // namespace
CATCH_REGISTER_LISTENER(Running)
#endif

TEST_CASE("pe headers") {
    std::ifstream f("synthetic.pe", std::ios::binary);
    std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(f), {}};
    REQUIRE(data.size() == 1024);
    SECTION("basic fields") {
        const auto result = xv::pe::inspect(data);
        CHECK(result.at("image_base") == 0x140000000ull);
        CHECK(result.at("architecture") == "x86_64");
        CHECK(result.at("sections")[0].at("name") == ".rdata");
        CHECK(result.at("directory_descriptors")[4].contains("file_offset"));
        CHECK(result.at("console_target_verified") == false);
        data[152 + 68] = 14;
        CHECK(xv::pe::inspect(data).at("platform_indicator") ==
              "Xbox subsystem; generation unknown");
    }
    SECTION("truncated file") {
        for (std::size_t n : {0, 63, 151, 391, 431, 511, 1023})
            CHECK_THROWS(xv::pe::inspect(std::span(data).first(n)));
    }
    SECTION("too many directories") {
        data[152 + 108] = 17;
        CHECK_THROWS(xv::pe::inspect(data));
    }
    SECTION("section offset out of range") {
        data[392 + 23] = 0xff;
        CHECK_THROWS(xv::pe::inspect(data));
    }
}

TEST_CASE("ini parser and atomic write") {
    const auto ini_path = std::filesystem::current_path() / "test_settings.ini";
    xv::atomic_write_file(
        ini_path,
        "# comment\n[console]\n profile = \"Player\" \n; skip\n[graphics]\nbackend = vulkan\n");
    std::map<std::string, std::string> entries;
    xv::parse_ini(ini_path,
                  [&](std::string_view section, std::string_view key, std::string_view val) {
                      entries[std::string(section) + "." + std::string(key)] = std::string(val);
                  });
    CHECK(entries.at("console.profile") == "\"Player\"");
    CHECK(entries.at("graphics.backend") == "vulkan");
    CHECK(xv::iequals("AppxManifest.XML", "appxmanifest.xml"));
    CHECK(xv::istarts_with("SV_Position", "sv_"));
    std::error_code ec;
    std::filesystem::remove(ini_path, ec);
}

TEST_CASE("portable console models and shader probe") {
    for (const auto model : xv::console_models)
        CHECK(xv::parse_model(xv::model_id(model)) == model);
    CHECK_FALSE(xv::parse_model("series_z"));

    // RDNA s_endpgm (0xbf810000) alone translates to a valid empty compute shader in HLSL.
    const std::uint32_t words[] = {0xbf810000u};
    std::string hlsl;
    const auto reason = xv::shader::console_shader_probe(words, false, &hlsl);
    CHECK(reason.empty());
    CHECK(hlsl.find("numthreads") != std::string::npos);
}

TEST_CASE("modular shader bytecode compiler and spirv format") {
    CHECK(xv::shader::parse_bytecode_format("dxbc") == xv::shader::BytecodeFormat::dxbc);
    CHECK(xv::shader::parse_bytecode_format("dxil") == xv::shader::BytecodeFormat::dxil);
    CHECK(xv::shader::parse_bytecode_format("spirv") == xv::shader::BytecodeFormat::spirv);
    CHECK(xv::shader::parse_bytecode_format("spv") == xv::shader::BytecodeFormat::spirv);
    CHECK_FALSE(xv::shader::parse_bytecode_format("glsl"));
    CHECK(xv::shader::bytecode_extension(xv::shader::BytecodeFormat::spirv) == ".spv");

    struct RestoreCompiler {
        ~RestoreCompiler() { xv::shader::set_compiler_override({}); }
    } restore;

    xv::shader::BytecodeFormat seen_format = xv::shader::BytecodeFormat::dxbc;
    xv::shader::ShaderStage seen_stage = xv::shader::ShaderStage::pixel;
    xv::shader::set_compiler_override(
        [&](const xv::shader::CompileRequest &req) -> xv::shader::CompileResult {
            seen_format = req.format;
            seen_stage = req.stage;
            if (req.source.find("syntax_error") != std::string_view::npos)
                return {{}, "error: bad syntax"};
            // Emit synthetic SPIR-V magic word (0x07230203) when spirv is requested
            if (req.format == xv::shader::BytecodeFormat::spirv)
                return {{0x03, 0x02, 0x23, 0x07, 0x00, 0x03, 0x01, 0x00}, {}};
            return {{'D', 'X', 'B', 'C'}, {}};
        });

    CHECK(xv::shader::has_compiler(xv::shader::BytecodeFormat::spirv));
    const std::uint32_t words[] = {0xbf810000u};
    CHECK(xv::shader::console_shader_probe(words, true, nullptr, xv::shader::BytecodeFormat::spirv)
              .empty());
    CHECK(seen_format == xv::shader::BytecodeFormat::spirv);
    CHECK(seen_stage == xv::shader::ShaderStage::compute);

    const auto spv_standin = xv::shader::empty_vertex_shader(xv::shader::BytecodeFormat::spirv);
    REQUIRE(spv_standin.size() == 8);
    CHECK(spv_standin[0] == 0x03);
    CHECK(spv_standin[3] == 0x07);

    CHECK(xv::shader::console_shader_errors(xv::shader::ShaderStage::pixel, "syntax_error",
                                            xv::shader::BytecodeFormat::spirv) ==
          "error: bad syntax");
}

TEST_CASE("native console RDNA to SPIR-V binary emitter and Vulkan GPU execution") {
    // Stand-in SPIR-V modules emit valid SPIR-V 1.3 headers with zero external compiler.
    for (const auto stage : {xv::shader::ShaderStage::vertex, xv::shader::ShaderStage::pixel,
                             xv::shader::ShaderStage::compute}) {
        const auto spv = xv::shader::make_standin_spirv(stage);
        REQUIRE(spv.size() >= 10);
        CHECK(spv[0] == 0x07230203u);
        CHECK(spv[1] == 0x00010300u);
    }

    // RDNA compute program:
    //   v_lshlrev_b32 v1, 2, v0          ; v1 = invocation_id * 4 (byte offset)
    //   buffer_load_dword v2, v1, s[0:3], 0 offen
    //   v_add_nc_u32 v2, 42, v2          ; v2 = loaded + 42
    //   buffer_store_dword v2, v1, s[0:3], 0 offen
    //   s_endpgm
    const std::uint32_t rdna_prog[] = {
        (26u << 25) | (1u << 17) | (0u << 9) | (128u + 2u),  // v_lshlrev_b32 v1, 2, v0
        (0x38u << 26) | (16u << 18) | (1u << 12),            // buffer_load_dword offen
        (2u << 8) | 1u,                                      // vdata=v2, vaddr=v1
        (37u << 25) | (2u << 17) | (2u << 9) | (128u + 42u), // v_add_nc_u32 v2, 42, v2
        (0x38u << 26) | (28u << 18) | (1u << 12),            // buffer_store_dword offen
        (2u << 8) | 1u,                                      // vdata=v2, vaddr=v1
        0xbf810000u,                                         // s_endpgm
    };
    std::string why;
    const auto spirv = xv::shader::translate_rdna_compute_spirv(rdna_prog, &why, 4, 1, 1);
    INFO(why);
    REQUIRE(!spirv.empty());
    CHECK(spirv[0] == 0x07230203u);

#ifdef XV_HAS_VULKAN_BACKEND
    if (xv::graphics::vulkan::ensure_loader()) {
        std::optional<xv::graphics::vulkan::Context> ctx;
        try {
            ctx.emplace();
        } catch (const std::exception &) {
        }
        if (ctx) {
            const std::uint32_t input[4] = {10u, 20u, 30u, 100u};
            const auto out = ctx->dispatch_compute_storage(spirv, input, 1, 1, 1);
            REQUIRE(out.size() == 4);
            CHECK(out[0] == 52u);
            CHECK(out[1] == 62u);
            CHECK(out[2] == 72u);
            CHECK(out[3] == 142u);
        }
    }
#endif
}

TEST_CASE("graphics backend and API selection and deployed runtime DLLs") {
    const auto prev_backend = xv::graphics::selected_backend();
    const auto prev_api = xv::graphics::selected_api();

    CHECK(xv::graphics::parse_backend("d3d11") == xv::graphics::Backend::d3d11);
    CHECK(xv::graphics::parse_backend("d3d12") == xv::graphics::Backend::d3d12);
    CHECK(xv::graphics::parse_backend("vulkan") == xv::graphics::Backend::vulkan);
    CHECK(!xv::graphics::parse_backend("opengl").has_value());

    CHECK(xv::graphics::parse_api("auto") == xv::graphics::Api::automatic);
    CHECK(xv::graphics::parse_api("d3d11") == xv::graphics::Api::d3d11);
    CHECK(xv::graphics::parse_api("d3d12") == xv::graphics::Api::d3d12);
    CHECK(xv::graphics::parse_api("vulkan") == xv::graphics::Api::vulkan);

    xv::graphics::select_backend(xv::graphics::Backend::d3d12);
    xv::graphics::select_api(xv::graphics::Api::automatic);
    CHECK(xv::graphics::effective_backend() == xv::graphics::Backend::d3d12);

    xv::graphics::select_api(xv::graphics::Api::vulkan);
    CHECK(xv::graphics::effective_backend() == xv::graphics::Backend::vulkan);
    CHECK(xv::graphics::backend_renders_titles(xv::graphics::Backend::vulkan));

    xv::graphics::select_backend(prev_backend);
    xv::graphics::select_api(prev_api);

#ifdef _WIN32
    const auto exe_dir = xv::host::executable_directory();
    CHECK(std::filesystem::is_regular_file(exe_dir / "dxcompiler.dll"));
    CHECK(std::filesystem::is_regular_file(exe_dir / "dxil.dll"));
    CHECK(std::filesystem::is_regular_file(exe_dir / "D3D12" / "D3D12Core.dll"));
#ifdef XV_HAS_VULKAN_BACKEND
    CHECK(std::filesystem::is_regular_file(exe_dir / "vulkan" / "dxgi.dll"));
    CHECK(std::filesystem::is_regular_file(exe_dir / "vulkan" / "d3d11.dll"));
    CHECK(std::filesystem::is_regular_file(exe_dir / "vulkan" / "d3d12.dll"));
    CHECK(std::filesystem::is_regular_file(exe_dir / "vulkan" / "d3d12core.dll"));

    if (xv::graphics::vulkan::ensure_loader()) {
        ID3D11Device1 *vk_dev = nullptr;
        ID3D11DeviceContext *vk_ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        const auto hr = xv::graphics::dxvk::create_device(D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr,
                                                          0, &vk_dev, &fl, &vk_ctx);
        if (SUCCEEDED(hr)) {
            CHECK(vk_dev != nullptr);
            CHECK(vk_ctx != nullptr);
            if (vk_ctx)
                vk_ctx->Release();
            if (vk_dev)
                vk_dev->Release();
        }
    }
#endif
#endif
}
