#pragma once
#include "shader/compiler.hpp"
#include "shader/spirv.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

// Shaders a console build ships without the bitcode the host runs: their DXIL part holds
// machine code for the console's GPU instead (see docs/research/console-shaders.md). A host
// shader is made for each one and kept in the shader cache, by the hash of the original.
namespace xv::runtime::modules {
using xv::shader::BytecodeFormat;
using xv::shader::ShaderStage;

bool console_only_shader(std::span<const std::uint8_t> container);
bool shader_has_dxil(std::span<const std::uint8_t> container);
std::vector<std::uint32_t> console_shader_code(std::span<const std::uint8_t> container);
std::optional<std::string> console_shader_source(ShaderStage stage,
                                                 std::span<const std::uint8_t> container,
                                                 std::string *why = nullptr,
                                                 std::uint32_t *at = nullptr,
                                                 std::span<const std::uint8_t> root_signature = {});
std::string console_shader_errors(ShaderStage stage, const std::string &source,
                                  BytecodeFormat format = BytecodeFormat::dxbc);
std::string console_shader_probe(std::span<const std::uint32_t> words, bool compiled = false,
                                 std::string *source = nullptr,
                                 BytecodeFormat format = BytecodeFormat::dxbc);
std::optional<std::string> console_program_source(ShaderStage stage,
                                                  std::span<const std::uint32_t> words,
                                                  std::span<const std::uint8_t> root_signature,
                                                  std::string *why = nullptr,
                                                  std::span<const std::uint8_t> layout = {},
                                                  std::span<const std::uint8_t> records = {});
std::vector<std::uint8_t> console_program_shader(ShaderStage stage,
                                                 std::span<const std::uint32_t> words,
                                                 std::span<const std::uint8_t> root_signature,
                                                 std::span<const std::uint8_t> layout = {},
                                                 std::string *why = nullptr,
                                                 std::span<const std::uint8_t> records = {},
                                                 BytecodeFormat format = BytecodeFormat::dxbc);
std::span<const std::uint8_t> rectangle_shader(std::span<const std::uint8_t> vertex,
                                               bool sm50 = false,
                                               BytecodeFormat format = BytecodeFormat::dxbc);
std::span<const std::uint8_t> quad_shader(std::span<const std::uint8_t> vertex, bool sm50 = false,
                                          BytecodeFormat format = BytecodeFormat::dxbc);
std::string shader_signature(std::span<const std::uint8_t> container);
enum class HostShaderModel { sm5, sm6, automatic, spirv };
struct PackedInput {
    std::string name;
    unsigned index = 0;
};
std::span<const std::uint8_t> host_shader(ShaderStage stage,
                                          std::span<const std::uint8_t> container,
                                          HostShaderModel model = HostShaderModel::sm5,
                                          std::span<const PackedInput> packed = {},
                                          std::span<const std::uint8_t> root_signature = {});
std::string host_shader_note(ShaderStage stage, std::span<const std::uint8_t> container,
                             bool heaps = false);
void use_heap_shaders(bool on);
struct HeapLayout {
    struct Entry {
        std::uint32_t type, reg, count, slot;
    };
    struct Read {
        std::uint32_t type, reg, place;
        std::uint32_t stride = 0;
    };
    std::vector<Entry> entries;
    std::vector<Read> reads;
};
HeapLayout shader_heap_layout(std::span<const std::uint8_t> container);
void set_shader_cache(std::filesystem::path folder);
const std::filesystem::path &shader_cache();
void set_shader_journal(std::filesystem::path folder);
struct Precompile {
    std::atomic<std::size_t> journal{0}, looked{0};
    std::atomic<std::size_t> total{0}, done{0}, made{0}, failed{0};
    std::atomic<bool> scanned{false}, finished{false};
};
std::shared_ptr<Precompile> precompile_shaders(const std::filesystem::path &cache,
                                               const std::filesystem::path &folder,
                                               unsigned threads);
struct JournalShader {
    std::filesystem::path file;
    ShaderStage stage = ShaderStage::vertex;
    HostShaderModel model = HostShaderModel::sm5;
    bool heaps = false;
    std::uint32_t signed_inputs = 0;
    std::string hash, root;
    std::uintmax_t bytes = 0;
    enum class State { made, failed, untried } state = State::untried;
    std::string why;
};
std::vector<JournalShader> journal_shaders(const std::filesystem::path &cache,
                                           const std::filesystem::path &folder);
std::optional<std::string> journal_shader_source(const JournalShader &shader, std::string *why);
int shader_translator_version();
std::span<const std::uint8_t> empty_compute_shader(BytecodeFormat format = BytecodeFormat::dxbc);
std::span<const std::uint8_t> empty_vertex_shader(BytecodeFormat format = BytecodeFormat::dxbc);
std::span<const std::uint8_t> empty_pixel_shader(BytecodeFormat format = BytecodeFormat::dxbc);
} // namespace xv::runtime::modules

namespace xv::shader {
using namespace xv::runtime::modules;
} // namespace xv::shader
