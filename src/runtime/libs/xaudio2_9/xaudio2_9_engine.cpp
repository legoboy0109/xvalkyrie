#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/xaudio2_9/xaudio2_9.hpp"
#include <cstdint>
#include <cstdio>
#include <utility>
#include <windows.h>

#include <objbase.h>
#include <xaudio2.h>

namespace xv::runtime::modules {
namespace {
constexpr UINT32 console_voice_flags = 0x0400 | 0x0800 | 0x4000;
const GUID clsid_fx_loudness{
    0x54e34cc6, 0x934c, 0x4dcc, {0xb5, 0x3d, 0x85, 0xc2, 0x08, 0x86, 0x44, 0xd3}};

HMODULE host_xaudio2() {
    static const auto library =
        LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return library;
}

HRESULT STDMETHODCALLTYPE create_source_voice(Forwarder *self, IXAudio2SourceVoice **voice,
                                              const WAVEFORMATEX *source_format, UINT32 flags,
                                              float max_frequency_ratio,
                                              IXAudio2VoiceCallback *callback,
                                              const XAUDIO2_VOICE_SENDS *send_list,
                                              const XAUDIO2_EFFECT_CHAIN *effect_chain) {
    auto *const host = static_cast<IXAudio2 *>(forwarder_host(self));
    return host->CreateSourceVoice(voice, source_format, flags & ~console_voice_flags,
                                   max_frequency_ratio, callback, send_list, effect_chain);
}

HRESULT STDMETHODCALLTYPE create_submix_voice(Forwarder *self, IXAudio2SubmixVoice **voice,
                                              UINT32 input_channels, UINT32 input_sample_rate,
                                              UINT32 flags, UINT32 processing_stage,
                                              const XAUDIO2_VOICE_SENDS *send_list,
                                              const XAUDIO2_EFFECT_CHAIN *effect_chain) {
    auto *const host = static_cast<IXAudio2 *>(forwarder_host(self));
    return host->CreateSubmixVoice(voice, input_channels, input_sample_rate,
                                   flags & ~console_voice_flags, processing_stage, send_list,
                                   effect_chain);
}

HRESULT STDMETHODCALLTYPE create_mastering_voice(Forwarder *self, IXAudio2MasteringVoice **voice,
                                                 UINT32 input_channels, UINT32 input_sample_rate,
                                                 UINT32 flags, LPCWSTR device_id,
                                                 const XAUDIO2_EFFECT_CHAIN *effect_chain,
                                                 AUDIO_STREAM_CATEGORY stream_category) {
    auto *const host = static_cast<IXAudio2 *>(forwarder_host(self));
    return host->CreateMasteringVoice(voice, input_channels, input_sample_rate,
                                      flags & ~console_voice_flags, device_id, effect_chain,
                                      stream_category);
}

HRESULT engine_query(Forwarder *self, REFIID iid, void **object) {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IXAudio2)) {
        forwarder_add_ref(self);
        *object = self;
        return S_OK;
    }
    return forwarder_host(self)->QueryInterface(iid, object);
}

// The processor argument names console cores, so the host's default is used instead
HRESULT __cdecl xaudio2_create(void **engine, UINT32 flags, UINT32) {
    if (!engine)
        return E_POINTER;
    *engine = nullptr;
    using Create = HRESULT(__cdecl *)(IXAudio2 **, UINT32, UINT32);
    const auto create =
        host_xaudio2() ? reinterpret_cast<Create>(GetProcAddress(host_xaudio2(), "XAudio2Create"))
                       : nullptr;
    // the host's engine makes its voices through COM, which a console title never starts
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IXAudio2 *host = nullptr;
    const auto result = create ? create(&host, flags & 0x8000, 1) : E_NOTIMPL;
    if (SUCCEEDED(result) && host) {
        *engine = make_forwarder(host, 13, &engine_query,
                                 {{5, reinterpret_cast<void *>(&create_source_voice)},
                                  {6, reinterpret_cast<void *>(&create_submix_voice)},
                                  {7, reinterpret_cast<void *>(&create_mastering_voice)}});
    }
    std::fprintf(stderr, "[Runtime] XAudio2 engine on the host: 0x%08lx\n",
                 static_cast<unsigned long>(result));
    std::fflush(stderr);
    return result;
}

HRESULT __cdecl xaudio2_create_shared(void **engine, UINT32 flags, UINT32 processor, const void *) {
    return xaudio2_create(engine, flags, processor);
}
} // namespace

void install_xaudio2(Registry &registry) {
    const char *const module = "xaudio2_9.dll";
    registry.add(module, "XAudio2Create", reinterpret_cast<void *>(&xaudio2_create));
    registry.add(module, "XAudio2CreateWithSharedContexts",
                 reinterpret_cast<void *>(&xaudio2_create_shared));
    registry.add(module, "CLSID_FXLoudness", const_cast<GUID *>(&clsid_fx_loudness));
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
