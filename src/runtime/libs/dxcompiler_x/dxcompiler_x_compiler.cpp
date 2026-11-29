#include "host/files.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/dxcompiler_x/dxcompiler_x.hpp"
#include <atomic>
#include <cstdio>
#include <windows.h>

#include <objbase.h>

namespace xv::runtime::modules {
namespace {
HRESULT WINAPI dxc_create_instance(const GUID *class_id, const GUID *iid, void **object) {
    if (!class_id || !iid || !object)
        return E_POINTER;
    const auto result = host_dxc_create_instance(*class_id, *iid, object);
    static std::atomic<bool> shown{false};
    if (result == CLASS_E_CLASSNOTAVAILABLE && !shown.exchange(true))
        std::fprintf(stderr, "[Runtime] the title asks for the shader compiler, and there "
                             "is no dxcompiler.dll next to xvboot or in the system\n");
    return result;
}
} // namespace

HRESULT host_dxc_create_instance(REFCLSID class_id, REFIID iid, void **object) {
    using Create = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
    static const auto create = [] {
        auto library =
            LoadLibraryExW((host::executable_directory() / "dxcompiler.dll").c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library)
            library = LoadLibraryExW(L"dxcompiler.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<Create>(GetProcAddress(library, "DxcCreateInstance"))
                       : nullptr;
    }();
    *object = nullptr;
    return create ? create(class_id, iid, object) : CLASS_E_CLASSNOTAVAILABLE;
}

void install_shader_compiler(Registry &registry, std::string_view module) {
    registry.add(module, "DxcCreateInstance", reinterpret_cast<void *>(&dxc_create_instance));
}
} // namespace xv::runtime::modules
