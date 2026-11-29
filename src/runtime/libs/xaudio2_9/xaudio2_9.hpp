#pragma once

namespace xv::runtime {
class Registry;
namespace modules {
// xaudio2_9.dll as a GDK/ERA title imports it, by ordinal and name: the host's engine.
void install_xaudio2(Registry &registry);
} // namespace modules
} // namespace xv::runtime
