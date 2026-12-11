// Force-included into every C++ file of the MinGW cross-build (proton/build.sh): what the
// Windows SDK and MSVC give XValkyrie's code and mingw-w64 with GCC does not.
#pragma once

// mingw declares but never defines _ReturnAddress() (an MSVC intrinsic); the loggers use it
// everywhere for "where did this call come from". Builtin frame-address fetch is the same
// thing at -O2 without tail-call frames; good enough for logging. Must be extern "C":
// intrin.h declares its own prototype inside an extern "C" block.
extern "C" {
inline void *_ReturnAddress() { return __builtin_return_address(0); }
}

// Win32 error codes mingw-w64 doesn't declare (SDK-only). Values match the SDK.
#ifndef E_ILLEGAL_METHOD_CALL
#define E_ILLEGAL_METHOD_CALL _HRESULT_TYPEDEF_(0x8000000EL)
#endif
// Thread wait-chain node cap; lives in the SDK's wct.h, absent from mingw's (see wct.h there).
#ifndef WCT_MAX_NODE_COUNT
#define WCT_MAX_NODE_COUNT 15
#endif

// mingw-w64's windows.foundation.h declares IReference<BYTE> and then IReference<boolean>.
// Both are `unsigned char` here, so the second is the first again and does not compile:
// this has the header leave it out.
#define ____FIReference_1_boolean_INTERFACE_DEFINED__
