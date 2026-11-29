#pragma once
#include <string_view>
#include <windows.h>

namespace xv::runtime {
class Registry;
namespace modules {
// dxcompiler_x.dll / dxcompiler_xs.dll: forwards DxcCreateInstance to host dxcompiler.dll.
HRESULT host_dxc_create_instance(REFCLSID class_id, REFIID iid, void **object);
void install_shader_compiler(Registry &registry, std::string_view module);
} // namespace modules
} // namespace xv::runtime
