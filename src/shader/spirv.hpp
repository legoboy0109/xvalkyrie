#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace xv::runtime::modules {
enum class ShaderStage;
}

namespace xv::shader {
using ShaderStage = xv::runtime::modules::ShaderStage;

// Generates minimal valid SPIR-V 1.3 stand-in modules with zero external compiler dependencies.
std::vector<std::uint32_t> make_standin_spirv(ShaderStage stage, std::uint32_t local_x = 1,
                                              std::uint32_t local_y = 1, std::uint32_t local_z = 1);
std::vector<std::uint8_t> make_standin_spirv_bytes(ShaderStage stage, std::uint32_t local_x = 1,
                                                   std::uint32_t local_y = 1,
                                                   std::uint32_t local_z = 1);

// Directly translates Xbox RDNA/GCN compute machine code words into a SPIR-V 1.3 module
// (with `v0` initialized to `gl_GlobalInvocationID.x`, and MUBUF loads/stores bound to
// storage buffer set 0, binding 0) without invoking HLSL or DXC.
// Returns empty and populates `why` if an unsupported instruction is encountered.
std::vector<std::uint32_t> translate_rdna_compute_spirv(std::span<const std::uint32_t> words,
                                                        std::string *why = nullptr,
                                                        std::uint32_t local_x = 64,
                                                        std::uint32_t local_y = 1,
                                                        std::uint32_t local_z = 1);

// Attempts direct native binary translation of a console shader container to SPIR-V bytes.
std::optional<std::vector<std::uint8_t>>
translate_container_spirv(ShaderStage stage, std::span<const std::uint8_t> container,
                          std::string *why = nullptr);
} // namespace xv::shader
