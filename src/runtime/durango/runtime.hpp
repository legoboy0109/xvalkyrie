#pragma once
#include "runtime/libs/combase/combase.hpp"
#include "runtime/libs/d3d11_x/d3d11_x.hpp"
#include "runtime/libs/kernelx/kernelx.hpp"

namespace xv::runtime {
class Registry;
namespace durango {
// Adds the Xbox One console DLLs to the registry.
void install(Registry &registry);
} // namespace durango
} // namespace xv::runtime
