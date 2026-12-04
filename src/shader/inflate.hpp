#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace xv::runtime::modules {
// Inflates a zlib stream (RFC 1950) onto the end of `out` up to `max_bytes`; false if invalid
bool inflate_zlib(std::span<const std::uint8_t> stream, std::vector<std::uint8_t> &out,
                  std::size_t max_bytes = ~std::size_t{0});
} // namespace xv::runtime::modules
