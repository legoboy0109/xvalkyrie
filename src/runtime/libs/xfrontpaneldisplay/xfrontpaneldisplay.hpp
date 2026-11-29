#pragma once

namespace xv::runtime {
class Registry;
namespace modules {
// xfrontpaneldisplay.dll: devkit front panel stubs (reports absent on retail).
void install_front_panel(Registry &registry);
} // namespace modules
} // namespace xv::runtime
