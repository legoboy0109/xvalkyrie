#pragma once

namespace xv::runtime {
class Registry;
namespace modules {
void install_mmdevapi(Registry &registry);
void *wrap_mm_device(void *device);
void *wrap_mm_device_collection(void *collection);
} // namespace modules
} // namespace xv::runtime
