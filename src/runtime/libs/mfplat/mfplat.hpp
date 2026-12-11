#pragma once

namespace xv::runtime {
class Registry;
namespace modules {
// mfplat.dll console DXGI device manager and DXVA sample renderer extensions.
void install_mfplat_durango(Registry &registry);
void install_mfplat_scarlett(Registry &registry);
// the host's video decoders, made to give as many pictures as they are fed
void install_mfplat_decoders(Registry &registry);
} // namespace modules
} // namespace xv::runtime
