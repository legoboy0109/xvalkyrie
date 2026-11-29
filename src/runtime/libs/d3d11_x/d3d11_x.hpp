#pragma once

namespace xv::runtime {
class Registry;
namespace durango {
// d3d11_x.dll (and d3d12_x.dll Durango glue).
void install_d3d11x(Registry &registry);
} // namespace durango
} // namespace xv::runtime
