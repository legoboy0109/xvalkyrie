#pragma once
#include <cstdint>
#include <span>
#include <vector>

// Shader code of the usual kind (a DXBC container with a SHEX part) that has instructions
// only the console's compiler makes: the host's translator stops at the first one. They are
// written out with the instructions every compiler makes.
namespace xv::runtime::modules {
// True when `container` had such instructions; `host` is then the container without them.
// False for anything else, a container this cannot read included.
bool without_console_opcodes(std::span<const std::uint8_t> container,
                             std::vector<std::uint8_t> &host);
} // namespace xv::runtime::modules
