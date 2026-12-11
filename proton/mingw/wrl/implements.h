// Local replacement for the Windows SDK's classic wrl/implements.h (absent from every mingw
// distribution checked). Maps onto WSL's nano-COM wrladapter, which already provides
// Microsoft::WRL::{ComPtr, Make, Details::RuntimeClassImpl, ChainInterfaces, ComPtrRef}.
// Missing pieces XValkyrie needs: the RuntimeClass<Flags, Interfaces...> template itself and
// its flag enums — both tiny, defined here. See event.h sibling for provenance notes.

#pragma once

// Pull in the flags + EventSource from the sibling stub first (it owns the nano-COM include
// order dance), then extend with the RuntimeClass template.
#include <wrl/event.h>

namespace Microsoft {
namespace WRL {

template <class T>
struct ImplementsMarker;

// Classic-WRL shape: RuntimeClass<Flags, I0, I1, ...> = a COM object implementing those
// interfaces with standard QI/AddRef/Release, constructible only through Make<T>().
// wrladapter's Base<TInterfaces...> already is exactly that minus the flags parameter, so
// forward to it (RuntimeClassImpl already carries DontUseNewUseMake protection). Flags is a
// runtime-classifier TYPE (RuntimeClassFlags<F>) in the real header; we ignore it — nothing
// here distinguishes them.
template <class Flags, class... TInterfaces>
class RuntimeClass : public Details::RuntimeClassImpl<TInterfaces...> {
  public:
    typedef Details::RuntimeClassImpl<TInterfaces...> Base;
    using Base::Base;

    // The real header exposes GetValues/SetValues-style helpers only under WinRT flags;
    // nothing in XValkyrie calls them, so no extra surface here.
};

} // namespace WRL
} // namespace Microsoft
