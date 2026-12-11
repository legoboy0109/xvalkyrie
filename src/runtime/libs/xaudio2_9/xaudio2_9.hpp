#pragma once
#include <cstdint>

namespace xv::runtime {
class Registry;
namespace modules {
// xaudio2_9.dll as a GDK/ERA title imports it, by ordinal and name: the host's engine.
void install_xaudio2(Registry &registry);
// The host's engine behind the wrapper that takes the console's voice flags off; what both
// XAudio2Create and the console's CreateXAudio2Object hand a title.
long create_xaudio2_engine(void **engine, std::uint32_t flags);
} // namespace modules
} // namespace xv::runtime
