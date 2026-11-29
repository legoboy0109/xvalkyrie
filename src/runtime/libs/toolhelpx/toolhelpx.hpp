#pragma once

namespace xv::runtime {
class Registry;
namespace durango {
// toolhelpx.dll, pixevt.dll and etwplus.dll telemetry/diagnostics for Xbox One titles.
void install_toolhelpx(Registry &registry);
} // namespace durango
} // namespace xv::runtime
