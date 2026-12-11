#pragma once
// XV_TRY / XV_EXCEPT: a block that survives a hardware fault in it (probing a pointer of
// the title, calling the console's own libraries, copying out of memory that may be gone).
//
// Under MSVC they are the compiler's __try / __except. GCC for x86_64-w64-mingw32 has no
// such keywords in C++, and libstdc++ uses the spelling `__try` for something else, so the
// blocks have names of their own and the MinGW build (proton/README.md) emulates them:
// XV_TRY pushes a Frame (a __builtin_setjmp buffer) on a per-thread chain, and a vectored
// handler (seh_mingw.cpp) sends a fault raised while a Frame is active back to it, where
// the filter expression and then the handler block run.
//
// What the emulation does differently, all of it deliberate:
//  - Only faults are intercepted (access violation, illegal instruction, divide by zero,
//    ...). C++ exceptions, breakpoints and RaiseException() codes pass through, so an
//    XV_EXCEPT(EXCEPTION_EXECUTE_HANDLER) does not catch a title's C++ exception.
//  - The vectored handler runs before frame-based handlers, so the innermost XV_TRY wins
//    even over a handler in title code it called.
//  - The filter runs after the stack is unwound to the frame, not at the fault. A filter
//    that needs the faulting stack (execute.cpp's report_fault) cannot be used this way.
//    EXCEPTION_CONTINUE_SEARCH raises the fault again from the filter (its context is
//    lost); EXCEPTION_CONTINUE_EXECUTION is not supported.
//  - As with setjmp: a local that the XV_TRY block changes and the handler, or code after
//    it, reads must be `volatile`.
#ifdef _MSC_VER
#define XV_TRY __try
#define XV_EXCEPT(filter) __except (filter)
#elif defined(__MINGW32__)
#include <excpt.h> // EXCEPTION_EXECUTE_HANDLER, GetExceptionCode

namespace xv_seh {
struct Frame;
}
extern "C" {
void xv_seh_enter(xv_seh::Frame *frame) noexcept;
void xv_seh_leave(xv_seh::Frame *frame) noexcept;
// Returns when the filter's verdict is EXCEPTION_EXECUTE_HANDLER; otherwise does not return.
void xv_seh_accept(xv_seh::Frame *frame, long verdict);
}
namespace xv_seh {
struct Frame {
    void *jump[5]; // __builtin_setjmp buffer
    Frame *outer;  // the enclosing active frame of this thread
    unsigned long code;
    void *pointers[2]; // laid out as an EXCEPTION_POINTERS: copies of the two below
    alignas(16) unsigned char record[160];   // EXCEPTION_RECORD (152 bytes)
    alignas(16) unsigned char context[1232]; // CONTEXT
    Frame() noexcept { xv_seh_enter(this); }
    ~Frame() { xv_seh_leave(this); }
    Frame(const Frame &) = delete;
    Frame &operator=(const Frame &) = delete;
};
} // namespace xv_seh

#define XV_TRY if (::xv_seh::Frame xv_seh_frame; __builtin_setjmp(xv_seh_frame.jump) == 0)
#define XV_EXCEPT(filter) else if (::xv_seh_accept(&xv_seh_frame, (filter)); true)
#undef GetExceptionCode
#undef GetExceptionInformation
#define GetExceptionCode() (xv_seh_frame.code)
#define GetExceptionInformation()                                                                  \
    (reinterpret_cast<struct _EXCEPTION_POINTERS *>(xv_seh_frame.pointers))
#endif
