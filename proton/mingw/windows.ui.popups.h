// Local stand-in for the Windows SDK's <windows.ui.popups.h>, which no mingw-w64 distribution
// ships (checked arch/MSYS2/niXman/winlibs bundles). Provides exactly the ABI::Windows::UI::Popups
// surface combase_system_ui.cpp uses. GUIDs are self-consistent (DEFINE_GUID matches
// MIDL_INTERFACE); they don't need to match the official SDK values because nothing outside
// this cross-build asks for these IIDs by number — QI goes through our own placeholder path.

#pragma once

#include <inspectable.h>
#include <rpcndr.h>
#include <windows.foundation.h>

#ifndef __XV_WINDOWS_UI_POPUPS_DEFINED__
#define __XV_WINDOWS_UI_POPUPS_DEFINED__

namespace ABI {
namespace Windows {
namespace UI {
namespace Popups {

enum MessageDialogOptions {
    MessageDialogOptions_None = 0,
    MessageDialogOptions_AcceptUICompleted = 0x1
};

struct IUICommand; // forward: IUICommandInvokedHandler::Invoke takes it before IUICommand is defined

DEFINE_GUID(IID_IUICommandInvokedHandler, 0x097a7d0e, 0x1f5b, 0x4f2a, 0x9c, 0x3e, 0x58, 0xd2, 0x41, 0xa7, 0x6b, 0x11);

MIDL_INTERFACE("097a7d0e-1f5b-4f2a-9c3e-58d241a76b11")
IUICommandInvokedHandler : public IInspectable {
  public:
    virtual HRESULT STDMETHODCALLTYPE Invoke(IUICommand *command) = 0;
};
DEFINE_GUID(IID_IUICommand, 0x2fc8ec4d, 0xca76, 0x4866, 0xbf, 0x20, 0x07, 0xea, 0x2f, 0x6c, 0xdb, 0x4e);

MIDL_INTERFACE("2fc8ec4d-ca76-4866-bf20-07ea2f6cdb4e")
IUICommand : public IInspectable {
  public:
    virtual HRESULT STDMETHODCALLTYPE get_Label(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Label(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Invoked(IUICommandInvokedHandler **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Invoked(IUICommandInvokedHandler *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Id(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Id(IInspectable *value) = 0;
};

DEFINE_GUID(IID_IMessageDialog, 0xc2cf08c1, 0x17f0, 0x4a3a, 0x9d, 0x67, 0x5a, 0x31, 0xe4, 0x3b, 0x21, 0x77);

MIDL_INTERFACE("c2cf08c1-17f0-4a3a-9d67-5a31e43b2177")
IMessageDialog : public IInspectable {
  public:
    virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Title(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Commands(
        ABI::Windows::Foundation::Collections::IVector<IUICommand *> **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_DefaultCommandIndex(UINT32 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_DefaultCommandIndex(UINT32 value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CancelCommandIndex(UINT32 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_CancelCommandIndex(UINT32 value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Content(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Content(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE ShowAsync(
        ABI::Windows::Foundation::IAsyncOperation<IUICommand *> **operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Options(MessageDialogOptions *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Options(MessageDialogOptions value) = 0;
};

DEFINE_GUID(IID_IUICommandFactory, 0x7b1db17c, 0x6ba9, 0x4967, 0x9f, 0x3f, 0x1d, 0x6d, 0x1e, 0xd4, 0x43, 0x1d);

MIDL_INTERFACE("7b1db17c-6ba9-4967-9f3f-1d6d1ed4431d")
IUICommandFactory : public IInspectable {
  public:
    virtual HRESULT STDMETHODCALLTYPE Create(HSTRING label, IUICommand **command) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateWithHandler(
        HSTRING label, IUICommandInvokedHandler *handler, IUICommand **command) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateWithHandlerAndId(
        HSTRING label, IUICommandInvokedHandler *handler, IInspectable *id,
        IUICommand **command) = 0;
};

DEFINE_GUID(IID_IMessageDialogFactory, 0xe338fad0, 0x1498, 0x42ad, 0xad, 0xd0, 0x47, 0xb1, 0x7f, 0xe1, 0x86, 0x93);

MIDL_INTERFACE("e338fad0-1498-42ad-add0-47b17fe18693")
IMessageDialogFactory : public IInspectable {
  public:
    virtual HRESULT STDMETHODCALLTYPE Create(HSTRING content, IMessageDialog **dialog) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateWithTitle(HSTRING content, HSTRING title,
                                                     IMessageDialog **dialog) = 0;
};

__CRT_UUID_DECL(ABI::Windows::UI::Popups::IUICommandInvokedHandler, 0x097a7d0e, 0x1f5b, 0x4f2a, 0x9c, 0x3e, 0x58, 0xd2, 0x41, 0xa7, 0x6b, 0x11);
__CRT_UUID_DECL(ABI::Windows::UI::Popups::IUICommand, 0x2fc8ec4d, 0xca76, 0x4866, 0xbf, 0x20, 0x07, 0xea, 0x2f, 0x6c, 0xdb, 0x4e);
__CRT_UUID_DECL(ABI::Windows::UI::Popups::IMessageDialog, 0xc2cf08c1, 0x17f0, 0x4a3a, 0x9d, 0x67, 0x5a, 0x31, 0xe4, 0x3b, 0x21, 0x77);
__CRT_UUID_DECL(ABI::Windows::UI::Popups::IUICommandFactory, 0x7b1db17c, 0x6ba9, 0x4967, 0x9f, 0x3f, 0x1d, 0x6d, 0x1e, 0xd4, 0x43, 0x1d);
__CRT_UUID_DECL(ABI::Windows::UI::Popups::IMessageDialogFactory, 0xe338fad0, 0x1498, 0x42ad, 0xad, 0xd0, 0x47, 0xb1, 0x7f, 0xe1, 0x86, 0x93);

} // namespace Popups
} // namespace UI
} // namespace Windows
} // namespace ABI

#endif // __XV_WINDOWS_UI_POPUPS_DEFINED__
