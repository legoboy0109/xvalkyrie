#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace xv::runtime {
class Registry;
namespace modules {
// DirectStorage for console titles: dstorage_xs.dll / dstorage_x.dll and XCRDAPI.dll
void install_dstorage(Registry &registry, std::string_view module = "dstorage_xs.dll");
// the tables BCPack requests are unpacked with, in place of the built-in ones; false (and
// BCPack requests fail) if they are not tables
bool use_bcpack_tables(std::span<const std::uint8_t> bytes);
} // namespace modules
} // namespace xv::runtime
