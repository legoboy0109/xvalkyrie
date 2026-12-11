#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/xaudio2_9/xaudio2_9.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <tuple>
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

// XMA2, the console's compressed sound: XMA2WAVEFORMATEX is 52 bytes, BytesPerBlock at 28.
constexpr WORD format_xma2 = 0x166;
constexpr std::size_t xma2_format_bytes = 52, xma2_block_at = 28;
constexpr std::uint32_t xma2_packet_bytes = 2048;

HRESULT STDMETHODCALLTYPE create_source_voice(Forwarder *self, IXAudio2SourceVoice **voice,
                                              const WAVEFORMATEX *source_format, UINT32 flags,
                                              float max_frequency_ratio,
                                              IXAudio2VoiceCallback *callback,
                                              const XAUDIO2_VOICE_SENDS *send_list,
                                              const XAUDIO2_EFFECT_CHAIN *effect_chain) {
    auto *const host = static_cast<IXAudio2 *>(forwarder_host(self));
    // The host's engine (FAudio) hands XMA2 to its decoder a block of the title's size at a
    // time, and the decoder (Wine's, over FFmpeg) takes one XMA packet of 2048 bytes at a
    // time and silently drops anything else: every voice was silent. A block of one packet
    // is what both agree on; the data is whole packets whatever the title's block size is.
    std::uint32_t title_block = 0;
    std::array<std::byte, xma2_format_bytes> adapted{};
    if (source_format && source_format->wFormatTag == format_xma2 &&
        sizeof(WAVEFORMATEX) + source_format->cbSize >= xma2_format_bytes) {
        std::memcpy(adapted.data(), source_format, adapted.size());
        std::memcpy(&title_block, adapted.data() + xma2_block_at, sizeof title_block);
        std::memcpy(adapted.data() + xma2_block_at, &xma2_packet_bytes, sizeof xma2_packet_bytes);
        auto *const format = reinterpret_cast<WAVEFORMATEX *>(adapted.data());
        format->cbSize = static_cast<WORD>(xma2_format_bytes - sizeof(WAVEFORMATEX));
        source_format = format;
    }
    const auto result =
        host->CreateSourceVoice(voice, source_format, flags & ~console_voice_flags,
                                max_frequency_ratio, callback, send_list, effect_chain);
    // Once per kind of sound a title plays: a format the host cannot decode shows here as a
    // failure, or as a voice that stays silent.
    if (source_format) {
        static std::mutex mutex;
        static std::set<std::tuple<unsigned, unsigned, unsigned, unsigned, std::uint32_t, HRESULT>>
            seen;
        const std::lock_guard lock{mutex};
        if (seen.emplace(source_format->wFormatTag, source_format->nChannels,
                         source_format->nSamplesPerSec, source_format->wBitsPerSample, title_block,
                         result)
                .second) {
            std::fprintf(stderr,
                         "[Runtime] XAudio2 source voice: format tag 0x%x, %u channels, %lu Hz, "
                         "%u bits, XMA2 block %lu: 0x%08lx\n",
                         source_format->wFormatTag, source_format->nChannels,
                         static_cast<unsigned long>(source_format->nSamplesPerSec),
                         source_format->wBitsPerSample, static_cast<unsigned long>(title_block),
                         static_cast<unsigned long>(result));
            std::fflush(stderr);
        }
    }
    return result;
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

long create_xaudio2_engine(void **engine, std::uint32_t flags) {
    return xaudio2_create(engine, flags, 0);
}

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
