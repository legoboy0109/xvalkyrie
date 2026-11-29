#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xv::runtime::modules {
enum class ShaderStage {
    vertex,
    pixel,
    compute,
    geometry_points,
    geometry_lines,
    geometry_triangles,
    mesh
};
}

namespace xv::shader {
using ShaderStage = xv::runtime::modules::ShaderStage;

enum class BytecodeFormat {
    dxbc, // Legacy Shader Model 5 DXBC (or SM6 DXIL when the host prefers newer compiler)
    dxil, // DirectX Intermediate Language (Shader Model 6+)
    spirv // Vulkan SPIR-V 1.3+ module
};

constexpr std::string_view bytecode_format_id(BytecodeFormat format) {
    switch (format) {
    case BytecodeFormat::dxbc:
        return "dxbc";
    case BytecodeFormat::dxil:
        return "dxil";
    case BytecodeFormat::spirv:
        return "spirv";
    }
    return "dxbc";
}

constexpr std::string_view bytecode_extension(BytecodeFormat format) {
    switch (format) {
    case BytecodeFormat::dxbc:
        return ".dxbc";
    case BytecodeFormat::dxil:
        return ".dxil";
    case BytecodeFormat::spirv:
        return ".spv";
    }
    return ".dxbc";
}

constexpr std::optional<BytecodeFormat> parse_bytecode_format(std::string_view id) {
    if (id == "dxbc")
        return BytecodeFormat::dxbc;
    if (id == "dxil")
        return BytecodeFormat::dxil;
    if (id == "spirv" || id == "spv")
        return BytecodeFormat::spirv;
    return std::nullopt;
}

struct CompileRequest {
    ShaderStage stage;
    std::string_view source;
    BytecodeFormat format = BytecodeFormat::dxbc;
    bool sm50_strict = false;
    bool allow_fxc_fallback = true;
    bool allow_dxc_for_dxbc = true;
    bool log_errors = false;
    const char *entry_point = "main";
    const char *source_name = "console shader";
    // Vulkan descriptor set/binding numbers for SM 6.6 ResourceDescriptorHeap /
    // SamplerDescriptorHeap
    std::uint32_t vk_resource_heap_binding = 0;
    std::uint32_t vk_resource_heap_set = 30;
    std::uint32_t vk_sampler_heap_binding = 1;
    std::uint32_t vk_sampler_heap_set = 30;
};

struct CompileResult {
    std::vector<std::uint8_t> bytecode;
    std::string error;
    explicit operator bool() const { return !bytecode.empty(); }
};

using CompilerOverride = std::function<CompileResult(const CompileRequest &)>;

// Installs an optional custom compiler callback (for tests or future direct/embedded backends).
// Passing an empty function restores default host compiler discovery.
void set_compiler_override(CompilerOverride override_fn);

// True if the current host environment can compile HLSL into `format`.
bool has_compiler(BytecodeFormat format);

// Compiles HLSL synchronously according to `request`.
CompileResult compile_hlsl(const CompileRequest &request);

// Compiles HLSL with the `XV_SHADER_SECONDS` timeout guard (default 20 s). If compilation
// exceeds the timeout, returns empty immediately and invokes `on_late_finish` on the worker
// thread if the compiler eventually succeeds so the caller can populate the disk cache.
std::vector<std::uint8_t>
compile_hlsl_timed(const CompileRequest &request,
                   const std::function<void(std::span<const std::uint8_t>)> &on_late_finish = {});
} // namespace xv::shader
