#pragma once

#include <cstdint>

namespace xv::runtime::modules {
// The array of XMA contexts the title was given (none: null), and how an address of the
// audio processor's is turned into memory
void xma_contexts(void *array, std::uint32_t count, void *(*map)(std::uint32_t));
// A command for the audio processor, for the ones that are about an XMA context
void xma_command(std::uint32_t type, const std::uint32_t *data);
} // namespace xv::runtime::modules
