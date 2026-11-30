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
HRESULT WINAPI dxc_create_instance_2(void *, const GUID *class_id, const GUID *iid, void **object) {
    return dxc_create_instance(class_id, iid, object);
}
HRESULT WINAPI create_xdxr_compiler(const GUID *, const GUID *, void **object) {
    if (object)
        *object = nullptr;
    return CLASS_E_CLASSNOTAVAILABLE;
}
HRESULT WINAPI create_xdxr_compiler_2(void *, const GUID *, const GUID *, void **object) {
    if (object)
        *object = nullptr;
    return CLASS_E_CLASSNOTAVAILABLE;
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
    registry.add(module, "DxcCreateInstance2", reinterpret_cast<void *>(&dxc_create_instance_2));
    registry.add(module, "?CreateXdxrCompiler@@YAJAEBU_GUID@@0PEAPEAX@Z",
                 reinterpret_cast<void *>(&create_xdxr_compiler));
    registry.add(module, "?CreateXdxrCompiler2@@YAJPEAUIMalloc@@AEBU_GUID@@1PEAPEAX@Z",
                 reinterpret_cast<void *>(&create_xdxr_compiler_2));
}
} // namespace xv::runtime::modules
