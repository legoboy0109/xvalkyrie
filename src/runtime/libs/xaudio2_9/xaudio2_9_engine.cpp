#include "runtime/common/runtime.hpp"
#include "runtime/libs/xaudio2_9/xaudio2_9.hpp"
#include <cstdint>
#include <cstdio>
#include <utility>
#include <windows.h>

#include <objbase.h>

namespace xv::runtime::modules {
namespace {
HMODULE host_xaudio2() {
    static const auto library =
        LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return library;
}
// The processor argument names console cores, so the host's default is used instead
HRESULT __cdecl xaudio2_create(void **engine, UINT32 flags, UINT32) {
    using Create = HRESULT(__cdecl *)(void **, UINT32, UINT32);
    const auto create =
        host_xaudio2() ? reinterpret_cast<Create>(GetProcAddress(host_xaudio2(), "XAudio2Create"))
                       : nullptr;
    // the host's engine makes its voices through COM, which a console title never starts
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const auto result = create ? create(engine, flags & 0x8000, 1) : E_NOTIMPL;
    std::fprintf(stderr, "[Runtime] XAudio2 engine on the host: 0x%08lx\n",
                 static_cast<unsigned long>(result));
    std::fflush(stderr);
    return result;
}
} // namespace

void install_xaudio2(Registry &registry) {
    const char *const module = "xaudio2_9.dll";
    registry.add(module, "XAudio2Create", reinterpret_cast<void *>(&xaudio2_create));
    registry.add(module, "#1", reinterpret_cast<void *>(&xaudio2_create));
    const std::pair<const char *, const char *> named[] = {
        {"#2", "CreateAudioReverb"},  {"#3", "CreateAudioVolumeMeter"},
        {"#4", "CreateFX"},           {"#5", "X3DAudioCalculate"},
        {"#6", "X3DAudioInitialize"}, {"#7", "CreateAudioReverbV2_8"}};
    for (const auto &[ordinal, name] : named)
        if (auto *const function =
                host_xaudio2() ? GetProcAddress(host_xaudio2(), name) : nullptr) {
            registry.add(module, ordinal, reinterpret_cast<void *>(function));
            registry.add(module, name, reinterpret_cast<void *>(function));
        }
}
} // namespace xv::runtime::modules
