#include "runtime/common/com_forward.hpp"
#include "runtime/common/runtime.hpp"
#include "runtime/libs/mmdevapi/mmdevapi.hpp"
#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <windows.h>

#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <unknwn.h>

namespace xv::runtime::modules {
namespace {
class Activation final : public IActivateAudioInterfaceAsyncOperation {
  public:
    Activation(HRESULT result, IUnknown *audio) : result_(result), audio_(audio) {}
    STDMETHODIMP QueryInterface(REFIID iid, void **object) override {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IActivateAudioInterfaceAsyncOperation) &&
            iid != __uuidof(IAgileObject))
            return E_NOINTERFACE;
        *object = this;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --references_;
        if (!left) {
            if (audio_)
                audio_->Release();
            delete this;
        }
        return left;
    }
    void finish(HRESULT result, IUnknown *audio) {
        result_ = result;
        audio_ = audio;
    }
    STDMETHODIMP GetActivateResult(HRESULT *result, IUnknown **audio) override {
        *result = result_;
        *audio = audio_;
        if (audio_)
            audio_->AddRef();
        return S_OK;
    }

  private:
    std::atomic<ULONG> references_{1};
    HRESULT result_;
    IUnknown *audio_;
};

HRESULT STDMETHODCALLTYPE initialize(Forwarder *self, AUDCLNT_SHAREMODE mode, DWORD flags,
                                     REFERENCE_TIME duration, REFERENCE_TIME period,
                                     const WAVEFORMATEX *format, const GUID *session) {
    constexpr DWORD exclude_from_game_dvr_capture = 0x01000000;
    auto *const client = static_cast<IAudioClient *>(forwarder_host(self));
    flags &= ~exclude_from_game_dvr_capture;
    if (mode == AUDCLNT_SHAREMODE_SHARED)
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    const auto result = client->Initialize(mode, flags, duration, period, format, session);
    std::fprintf(stderr,
                 "[Runtime] audio client: %u channels, %lu Hz, %u bits, flags 0x%lx: 0x%08lx\n",
                 format ? format->nChannels : 0, format ? format->nSamplesPerSec : 0,
                 format ? format->wBitsPerSample : 0, flags, static_cast<unsigned long>(result));
    return result;
}
HRESULT STDMETHODCALLTYPE format_supported(Forwarder *, AUDCLNT_SHAREMODE mode,
                                           const WAVEFORMATEX *, WAVEFORMATEX **closest) {
    if (closest)
        *closest = nullptr;
    return mode == AUDCLNT_SHAREMODE_SHARED ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
}
HRESULT STDMETHODCALLTYPE mix_format(Forwarder *self, WAVEFORMATEX **format) {
    if (!format)
        return E_POINTER;
    WAVEFORMATEX *host = nullptr;
    const auto result = static_cast<IAudioClient *>(forwarder_host(self))->GetMixFormat(&host);
    if (FAILED(result))
        return result;
    auto *const mix =
        static_cast<WAVEFORMATEXTENSIBLE *>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    *mix = {};
    mix->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    mix->Format.nChannels = 8;
    mix->Format.nSamplesPerSec = host->nSamplesPerSec;
    mix->Format.wBitsPerSample = 32;
    mix->Format.nBlockAlign = 8 * 4;
    mix->Format.nAvgBytesPerSec = mix->Format.nSamplesPerSec * mix->Format.nBlockAlign;
    mix->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    mix->Samples.wValidBitsPerSample = 32;
    mix->dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
    mix->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    CoTaskMemFree(host);
    *format = &mix->Format;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE client_properties(Forwarder *, const void *) { return S_OK; }
HRESULT STDMETHODCALLTYPE audio_client_ignored(Forwarder *) { return S_OK; }
HRESULT STDMETHODCALLTYPE audio_client_set_event(Forwarder *self, HANDLE event) {
    if (!event) {
        static const HANDLE fallback = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        event = fallback;
    }
    return static_cast<IAudioClient *>(forwarder_host(self))->SetEventHandle(event);
}
HRESULT STDMETHODCALLTYPE audio_client_start(Forwarder *self) {
    __try {
        return static_cast<IAudioClient *>(forwarder_host(self))->Start();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return S_OK;
    }
}
HRESULT STDMETHODCALLTYPE audio_client_stop(Forwarder *self) {
    __try {
        return static_cast<IAudioClient *>(forwarder_host(self))->Stop();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return S_OK;
    }
}
HRESULT audio_client_query(Forwarder *self, REFIID iid, void **object) {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioClient) ||
        iid == __uuidof(IAudioClient2) || iid == __uuidof(IAudioClient3)) {
        forwarder_add_ref(self);
        *object = self;
        return S_OK;
    }
    return forwarder_host(self)->QueryInterface(iid, object);
}
IUnknown *audio_client(IUnknown *host, bool client3 = false) {
    IAudioClient3 *client = nullptr;
    if (!host || FAILED(host->QueryInterface(IID_PPV_ARGS(&client))))
        return host;
    host->Release();
    std::vector<SlotOverride> overrides{{3, reinterpret_cast<void *>(&initialize)},
                                        {7, reinterpret_cast<void *>(&format_supported)},
                                        {8, reinterpret_cast<void *>(&mix_format)},
                                        {10, reinterpret_cast<void *>(&audio_client_start)},
                                        {11, reinterpret_cast<void *>(&audio_client_stop)},
                                        {13, reinterpret_cast<void *>(&audio_client_set_event)},
                                        {16, reinterpret_cast<void *>(&client_properties)}};
    if (!client3) {
        for (const std::size_t slot : {17u, 18u, 19u, 20u})
            overrides.push_back({slot, reinterpret_cast<void *>(&audio_client_ignored)});
    }
    return reinterpret_cast<IUnknown *>(make_forwarder(client, 21, &audio_client_query, overrides));
}

HRESULT try_host_activate(IMMDevice *device, REFIID iid, DWORD clsctx, PROPVARIANT *params,
                          void **out) {
    __try {
        return device->Activate(iid, clsctx, params, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (out)
            *out = nullptr;
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE mm_device_activate(Forwarder *self, REFIID iid, DWORD clsctx,
                                             PROPVARIANT *params, void **out) {
    if (!out)
        return E_POINTER;
    *out = nullptr;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto *const host = static_cast<IMMDevice *>(forwarder_host(self));
    HRESULT result = try_host_activate(host, iid, clsctx, params, out);
    if (FAILED(result)) {
        IMMDeviceEnumerator *devices = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&devices))) &&
            devices) {
            IMMDevice *fallback = nullptr;
            if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &fallback)) &&
                fallback) {
                result = try_host_activate(fallback, iid, clsctx, nullptr, out);
                fallback->Release();
            }
            devices->Release();
        }
    }
    if (SUCCEEDED(result) && *out &&
        (iid == __uuidof(IAudioClient) || iid == __uuidof(IAudioClient2) ||
         iid == __uuidof(IAudioClient3)))
        *out = audio_client(static_cast<IUnknown *>(*out), iid == __uuidof(IAudioClient3));
    return result;
}
HRESULT mm_device_query(Forwarder *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMDevice)) {
        forwarder_add_ref(self);
        *object = self;
        return S_OK;
    }
    return forwarder_host(self)->QueryInterface(iid, object);
}
HRESULT STDMETHODCALLTYPE mm_collection_item(Forwarder *self, UINT index, IMMDevice **device) {
    if (!device)
        return E_POINTER;
    *device = nullptr;
    const auto hr = static_cast<IMMDeviceCollection *>(forwarder_host(self))->Item(index, device);
    if (SUCCEEDED(hr) && *device)
        *device = static_cast<IMMDevice *>(wrap_mm_device(*device));
    return hr;
}
HRESULT mm_collection_query(Forwarder *self, REFIID iid, void **object) {
    if (!object)
        return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMDeviceCollection)) {
        forwarder_add_ref(self);
        *object = self;
        return S_OK;
    }
    return forwarder_host(self)->QueryInterface(iid, object);
}
IMMDevice *endpoint(IMMDeviceEnumerator *devices, const wchar_t *path) {
    IMMDevice *device = nullptr;
    const std::wstring_view text = path ? path : L"";
    constexpr std::wstring_view marker = L"MMDEVAPI#";
    if (const auto at = text.find(marker); at != text.npos) {
        const auto start = at + marker.size(), end = text.find(L'#', start);
        const std::wstring id(text.substr(start, end - start));
        if (SUCCEEDED(devices->GetDevice(id.c_str(), &device)))
            return device;
    }
    devices->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    return device;
}
HRESULT WINAPI activate_audio_interface(const wchar_t *path, const GUID &iid, PROPVARIANT *,
                                        IActivateAudioInterfaceCompletionHandler *handler,
                                        IActivateAudioInterfaceAsyncOperation **operation) {
    if (!handler || !operation)
        return E_INVALIDARG;
    handler->AddRef();
    auto *const shared = new Activation(E_PENDING, nullptr);
    shared->AddRef();
    std::thread([path = std::wstring(path ? path : L""), iid, handler, shared] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *devices = nullptr;
        IUnknown *audio = nullptr;
        auto result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&devices));
        if (SUCCEEDED(result)) {
            auto *const device = endpoint(devices, path.c_str());
            result = device ? device->Activate(iid, CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void **>(&audio))
                            : E_NOTFOUND;
            if (device)
                device->Release();
            devices->Release();
        }
        wchar_t name[40];
        StringFromGUID2(iid, name, 40);
        std::fprintf(stderr, "[Runtime] audio interface %ls for %ls: 0x%08lx\n", name, path.c_str(),
                     static_cast<unsigned long>(result));
        if (SUCCEEDED(result) && (iid == __uuidof(IAudioClient) || iid == __uuidof(IAudioClient2) ||
                                  iid == __uuidof(IAudioClient3)))
            audio = audio_client(audio, iid == __uuidof(IAudioClient3));
        shared->finish(result, audio);
        handler->ActivateCompleted(shared);
        shared->Release();
        handler->Release();
        CoUninitialize();
    }).detach();
    *operation = shared;
    return S_OK;
}
DWORD_PTR WINAPI set_wasapi_thread_affinity_mask(DWORD_PTR mask) { return mask; }
HRESULT WINAPI enable_spatial_audio() { return S_OK; }
void WINAPI nothing() {}
template <class F> void *erase(F *function) { return reinterpret_cast<void *>(function); }
} // namespace

void *wrap_mm_device(void *device) {
    if (!device)
        return nullptr;
    return make_forwarder(static_cast<IUnknown *>(device), 7, &mm_device_query,
                          {{3, reinterpret_cast<void *>(&mm_device_activate)}});
}

void *wrap_mm_device_collection(void *collection) {
    if (!collection)
        return nullptr;
    return make_forwarder(static_cast<IUnknown *>(collection), 5, &mm_collection_query,
                          {{4, reinterpret_cast<void *>(&mm_collection_item)}});
}

void install_mmdevapi(Registry &registry) {
    registry.forward("mmdevapi.dll", "mmdevapi.dll");
    registry.add("mmdevapi.dll", "ActivateAudioInterfaceAsync", erase(activate_audio_interface));
    registry.add("mmdevapi.dll", "SetWasapiThreadAffinityMask",
                 erase(set_wasapi_thread_affinity_mask));
    registry.add("mmdevapi.dll", "EnableSpatialAudio", erase(enable_spatial_audio));
    for (const auto *name :
         {"DisableBitstreamOut", "RestoreBitstreamOut", "RefreshWasapiDeviceList"})
        registry.add("mmdevapi.dll", name, erase(nothing));
}
} // namespace xv::runtime::modules
