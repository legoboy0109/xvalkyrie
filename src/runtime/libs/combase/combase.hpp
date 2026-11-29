#pragma once

namespace xv::runtime {
class Registry;
namespace durango {
// WinRT activation for C++/CX titles (combase.dll and WinRT API sets).
void install_winrt(Registry &registry, bool system_app = false);
} // namespace durango
} // namespace xv::runtime
