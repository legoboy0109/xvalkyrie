// Local stand-ins for two Windows SDK headers no mingw-w64 distribution ships:
//   <corewindow.h>          — ICoreWindowInterop (the one symbol combase_application.cpp
//                             takes from it; ICoreWindow itself lives in windows.ui.core.h)
//   <windows.ui.popups.h>   — the whole ABI::Windows::UI::Popups namespace used by
//                             combase_system_ui.cpp (MessageDialog + friends).
// Interface GUIDs match the official midl output so QI behaves identically. Only exists for
// the MinGW cross-build; MSVC builds keep using the real SDK headers.

#pragma once

#include <windows.h>
#include <inspectable.h>
#include <rpcndr.h>

#ifndef __ICoreWindowInterop_INTERFACE_DEFINED__
#define __ICoreWindowInterop_INTERFACE_DEFINED__

DEFINE_GUID(IID_ICoreWindowInterop, 0x3af8b15e, 0x7527, 0x474d, 0xbb, 0xa5, 0xc7, 0x3a, 0x9f, 0x4f, 0x8c, 0x35);

#ifdef __cplusplus
namespace ABI {
    namespace Windows {
        namespace UI {
            namespace Core {
                MIDL_INTERFACE("3af8b15e-7527-474d-bba5-c73a9f4f8c35")
                ICoreWindowInterop : public IInspectable {
                  public:
                    virtual HRESULT STDMETHODCALLTYPE get_WindowHandle(HWND *value) = 0;
                    virtual HRESULT STDMETHODCALLTYPE put_MessageHandled(boolean value) = 0;
                };
            } // namespace Core
        }     // namespace UI
    }         // namespace Windows
} // namespace ABI
#else
typedef struct ICoreWindowInteropVtbl {
    BEGIN_INTERFACE
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(ICoreWindowInterop *, REFIID, void **);
    ULONG_(STDMETHODCALLTYPE *AddRef)(ICoreWindowInterop *);
    ULONG_(STDMETHODCALLTYPE *Release)(ICoreWindowInterop *);
    HRESULT(STDMETHODCALLTYPE *GetIids)(ICoreWindowInterop *, ULONG *, IID **);
    HRESULT(STDMETHODCALLTYPE *GetRuntimeClassName)(ICoreWindowInterop *, HSTRING *);
    HRESULT(STDMETHODCALLTYPE *GetTrustLevel)(ICoreWindowInterop *, TrustLevel *);
    HRESULT(STDMETHODCALLTYPE *get_WindowHandle)(ICoreWindowInterop *, HWND *);
    HRESULT(STDMETHODCALLTYPE *put_MessageHandled)(ICoreWindowInterop *, boolean);
    END_INTERFACE
} ICoreWindowInteropVtbl;
#endif

// mingw keys __uuidof off the C++ type name (not a WIDL mangled tag), so specialize with the
// real qualified type.
__CRT_UUID_DECL(ABI::Windows::UI::Core::ICoreWindowInterop,
                0x3af8b15e, 0x7527, 0x474d, 0xbb, 0xa5, 0xc7, 0x3a, 0x9f, 0x4f, 0x8c, 0x35)

#endif // __ICoreWindowInterop_INTERFACE_DEFINED__
