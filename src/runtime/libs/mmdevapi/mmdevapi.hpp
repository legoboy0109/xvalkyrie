#pragma once

namespace xv::runtime {
class Registry;
namespace durango {
// mmdevapi.dll WASAPI 7.1 float mix and async endpoint activation for ERA titles.
void install_mmdevapi(Registry &registry);
} // namespace durango
} // namespace xv::runtime
