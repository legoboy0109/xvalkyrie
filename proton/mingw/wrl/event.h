// Minimal local replacements for the two classic-WRL headers that ship with the Windows SDK
// but not with any mingw-w64 distribution (checked: arch extra, MSYS2 ucrt64, niXman, winlibs —
// all carry only wrl/{client,internal,module}.h). Only the surface XValkyrie actually uses is
// implemented; this file exists so `cmake --build` under MinGW can cross-build xvboot.exe for
// Proton. MSVC builds keep using the real SDK headers untouched.
//
// Used by: src/runtime/libs/combase/*.{hpp,cpp} (via <wrl.h>, <wrl/event.h>),
//          src/runtime/libs/d3d11_x/d3d11_x_device.cpp (<wrl/implements.h>),
//          src/runtime/libs/d3d12_x/d3d12_x_detail.hpp (<wrl/implements.h>).

#pragma once

// Include mingw's own wrl headers FIRST so their include guards claim ComPtr & friends;
// wsl/wrladapter.h then re-declares only what's missing. (client.h has no #pragma-once
// guard beyond _WRL_CLIENT_H_, which is why order matters here.)
#include <wrl/client.h>
#include <wsl/wrladapter.h> // Microsoft::WRL::{Make,ChainInterfaces,Details::*} from WSL's nano-COM
#include <wrl/module.h>
#include <wrl/wrappers/corewrappers.h>
#include <eventtoken.h> // EventRegistrationToken (mingw ships it separately)
#include <cstdint>
#include <vector>

namespace Microsoft {
namespace WRL {

// ---- RuntimeClassFlags ----------------------------------------------------
// Classic WRL packs flags into an enum-like struct; the real header defines many, we define
// the two used here (WinRt enables IInspectable-style QI extras; ClassicCom disables them).
// The enumerators must live at namespace scope so `WRL::ClassicCom` resolves.
enum XVRuntimeClassFlagValues : unsigned int {
    InhibitQI = 0x0000,
    ClassicCom = 0x0001,
    WinRt = 0x0080 | InhibitQI /* placeholder value; only presence matters */,
};

template <unsigned int f>
struct RuntimeClassFlags {};

// ---- EventSource ----------------------------------------------------------
// Enough of classic WRL's EventSource<TDelegate> for combase_application.cpp:
// Add/Remove/InvokeAll plus copy semantics on the token. Handlers are stored raw with
// manual AddRef/Release — same lifetime model as the real one when handlers outlive events,
// which they do here (tokens never released before ExitProcess anyway).
template <class TDelegate>
class EventSource {
  public:
    EventSource() = default;
    EventSource(const EventSource &) = delete;
    EventSource &operator=(const EventSource &) = delete;

    HRESULT Add(TDelegate *handler, EventRegistrationToken *token) {
        if (!handler)
            return E_POINTER;
        handler->AddRef();
        const auto id = ++next_;
        entries_.push_back({id, handler});
        if (token)
            token->value = id;
        return S_OK;
    }

    HRESULT Remove(EventRegistrationToken token) {
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->id == token.value) {
                it->handler->Release();
                entries_.erase(it);
                return S_OK;
            }
        }
        return NTE_NOT_FOUND;
    }

    // Invoke every live handler with the given arguments. Signature must match TDelegate's
    // Invoke method (ITypedEventHandler takes sender+args, IEventHandler takes one arg — the
    // call sites in combase_application.cpp pass exactly what each expects).
    template <class... Args>
    HRESULT InvokeAll(Args... args) {
        HRESULT result = S_OK;
        for (const auto &[id, handler] : entries_) {
            const auto hr = handler->Invoke(args...);
            if (FAILED(hr))
                result = hr;
        }
        return result;
    }

  private:
    struct Entry {
        std::uint64_t id;
        TDelegate *handler;
    };
    std::vector<Entry> entries_;
    std::uint64_t next_ = 0;
};

} // namespace WRL
} // namespace Microsoft
