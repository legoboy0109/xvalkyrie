// Shadow of mingw-w64's <windows.applicationmodel.activation.h>: mingw's copy predates
// ILaunchActivatedEventArgs, which combase_application.cpp needs. Pull in mingw's version via
// include_next, then add the missing interface with its official GUID/vtable shape.
//
// Shape note: in the SDK generation XValkyrie targets, ILaunchActivatedEventArgs is a direct
// child of IInspectable carrying BOTH get_Arguments and get_TileId (the cppwinrt projection
// from windows-rs confirms: abi_t<ILaunchActivatedEventArgs> exposes exactly those two).
// combase_application.cpp relies on that — it lists ILaunchActivatedEventArgs and
// IActivatedEventArgs side by side and static_casts to IActivatedEventArgs unambiguously.

#pragma once
#include_next <windows.applicationmodel.activation.h>

#ifndef __XV_ILAUNCH_ACTIVATED_EVENT_ARGS_DEFINED__
#define __XV_ILAUNCH_ACTIVATED_EVENT_ARGS_DEFINED__

namespace ABI {
    namespace Windows {
        namespace ApplicationModel {
            namespace Activation {
                DEFINE_GUID(IID_ILaunchActivatedEventArgs, 0x9e7f0ae6, 0x20d0, 0x4c6e, 0x8f, 0xe7, 0xf2, 0x0e, 0xb5, 0x8d, 0xcc, 0x09);
            MIDL_INTERFACE("9e7f0ae6-20d0-4c6e-8fe7-f20eb58dcc09")
                ILaunchActivatedEventArgs : public IInspectable {
                  public:
                    virtual HRESULT STDMETHODCALLTYPE get_Arguments(HSTRING *value) = 0;
                    virtual HRESULT STDMETHODCALLTYPE get_TileId(HSTRING *value) = 0;
                };

            } // namespace Activation
        }     // namespace ApplicationModel
    }         // namespace Windows
} // namespace ABI

#endif // __XV_ILAUNCH_ACTIVATED_EVENT_ARGS_DEFINED__

// Specialize at global scope after everything (template lives in global namespace via
// guiddef.h; specializing from inside ABI::... counted as "a different namespace").
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(ABI::Windows::ApplicationModel::Activation::ILaunchActivatedEventArgs, 0x9e7f0ae6, 0x20d0, 0x4c6e, 0x8f, 0xe7, 0xf2, 0x0e, 0xb5, 0x8d, 0xcc, 0x09);
#endif // __CRT_UUID_DECL
