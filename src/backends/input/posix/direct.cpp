#include "backends/input/input.hpp"

namespace xv::input::detail {
bool direct_key(int) { return false; }
bool direct_gamepad(GamepadState &) { return false; }
} // namespace xv::input::detail
