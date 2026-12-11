#pragma once
#include "runtime/libs/combase/combase_placeholder.hpp"
#include <wrl.h>

namespace xv::runtime::durango::winrt {
// Base of our WinRT classes. `Derived::name` is the runtime class name. An interface the
// class does not implement is answered by a placeholder, so that the call that needs it
// gets reported instead of the title giving up on the cast.
template <class Derived, class... Interfaces>
class Class
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
                                          Interfaces...> {
    using Base =
        Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
                                     Interfaces...>;

  public:
    STDMETHODIMP QueryInterface(REFIID iid, void **object) override {
        const auto result = Base::QueryInterface(iid, object);
        return result == E_NOINTERFACE ? placeholder_interface(Derived::name, iid, object) : result;
    }
    STDMETHODIMP GetRuntimeClassName(HSTRING *name) override {
        return WindowsCreateString(Derived::name, static_cast<UINT32>(wcslen(Derived::name)), name);
    }
    STDMETHODIMP GetTrustLevel(TrustLevel *level) override {
        *level = BaseTrust;
        return S_OK;
    }
#ifndef _MSC_VER
    // MinGW cross-build: mingw's inspectable.h keeps GetIids pure-virtual (the Windows SDK's
    // WRL supplies a default under RuntimeClassFlags<WinRt>, our nano-COM-backed stub does
    // not), so without this every Class<>-derived type stays abstract. An empty IID list is
    // what the SDK's fallback reports for these placeholder types anyway.
    STDMETHODIMP GetIids(ULONG *count, IID **iids) override {
        if (!count || !iids)
            return E_POINTER;
        *count = 0;
        *iids = nullptr;
        return S_OK;
    }
#endif
};
} // namespace xv::runtime::durango::winrt
