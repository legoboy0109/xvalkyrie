// The run-time half of the XV_TRY / XV_EXCEPT emulation of seh.hpp (MinGW build only).
// See that header for what is emulated and how it differs from the compiler's own.
#include "runtime/common/seh.hpp"
#include <windows.h>

#include <winternl.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static_assert(sizeof(EXCEPTION_RECORD) <= sizeof(xv_seh::Frame::record));
static_assert(sizeof(CONTEXT) <= sizeof(xv_seh::Frame::context));
static_assert(sizeof(EXCEPTION_POINTERS) == sizeof(xv_seh::Frame::pointers));

namespace {
using xv_seh::Frame;

// The innermost active Frame of each thread lives in a Win32 TLS slot, not a C++
// thread_local: the handler below runs at arbitrary fault points (possibly with the heap
// lock held), and GCC's emulated TLS may allocate on a thread's first access.
// The slot is read straight from the TEB because TlsGetValue() resets the thread's last
// error, which a title could observe through one of our wrappers.
DWORD slot_index() {
    static const DWORD index = TlsAlloc();
    return index;
}
void **slot() {
    constexpr DWORD inline_slots = 64; // TEB::TlsSlots, at 0x1480 on x64
    const auto index = slot_index();
    if (index < inline_slots)
        return reinterpret_cast<void **>(reinterpret_cast<std::uint8_t *>(NtCurrentTeb()) +
                                         0x1480) +
               index;
    return nullptr;
}
Frame *top() {
    if (auto **const direct = slot())
        return static_cast<Frame *>(*direct);
    const auto error = GetLastError();
    auto *const frame = static_cast<Frame *>(TlsGetValue(slot_index()));
    SetLastError(error);
    return frame;
}
void set_top(Frame *frame) {
    if (auto **const direct = slot())
        *direct = frame;
    else
        TlsSetValue(slot_index(), frame);
}

// Where the handler sends the faulting thread: back into the function that holds the frame.
[[noreturn, gnu::noinline]] void resume(Frame *frame) { __builtin_longjmp(frame->jump, 1); }

// What a hardware fault looks like. Everything else (C++ exceptions, breakpoints, debug
// output, thread names, RaiseException codes) is left to whoever it was meant for.
bool is_fault(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_GUARD_PAGE:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW:
        return true;
    default:
        return false;
    }
}

// Registered LAST in the vectored chain: XValkyrie's own handlers (write watches, promoted
// pages, breakpoints...) repair and resume their faults before this one is asked.
LONG CALLBACK on_fault(EXCEPTION_POINTERS *info) {
    const auto *const record = info->ExceptionRecord;
    if (!is_fault(record->ExceptionCode))
        return EXCEPTION_CONTINUE_SEARCH;
    auto &context = *info->ContextRecord;
    const auto *const tib = reinterpret_cast<const NT_TIB *>(NtCurrentTeb());
    const auto low = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
    const auto high = reinterpret_cast<std::uintptr_t>(tib->StackBase);
    const auto sp = static_cast<std::uintptr_t>(context.Rsp);
    // A fault with the stack pointer somewhere else (a fiber, a corrupted rsp) is not one
    // we can walk back from.
    if (sp < low + 0x2000 || sp >= high)
        return EXCEPTION_CONTINUE_SEARCH;
    // Frames below the faulting stack pointer belong to calls that have already returned
    // without their destructor (a foreign unwind went through them).
    auto *frame = top();
    while (frame && reinterpret_cast<std::uintptr_t>(frame) < sp)
        frame = frame->outer;
    if (!frame || reinterpret_cast<std::uintptr_t>(frame) >= high) {
        set_top(nullptr);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // The filter and the handler block run outside the frame: a fault in them is the
    // enclosing frame's.
    set_top(frame->outer);
    frame->code = record->ExceptionCode;
    std::memcpy(frame->record, record, sizeof *record);
    std::memcpy(frame->context, &context, sizeof context);
    frame->pointers[0] = frame->record;
    frame->pointers[1] = frame->context;
    // Continue this thread in resume(frame), on the stack below the fault, as if called.
    context.Rsp = ((sp - 0x200) & ~std::uintptr_t{15}) - 8;
    context.Rip = reinterpret_cast<DWORD64>(&resume);
    context.Rcx = reinterpret_cast<DWORD64>(frame);
    context.EFlags &= ~0x500ul; // trap and direction flags
    return EXCEPTION_CONTINUE_EXECUTION;
}
} // namespace

extern "C" void xv_seh_enter(Frame *frame) noexcept {
    static const void *const installed = AddVectoredExceptionHandler(0, &on_fault);
    (void)installed;
    // The stack grows down, so every live frame is above this call. One below it belongs to
    // a call that returned without its destructor (a foreign unwind went through it).
    // Not `<= frame`: two frames nested in one function can lie either way round.
    const auto here = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    auto *outer = top();
    while (outer && reinterpret_cast<std::uintptr_t>(outer) < here)
        outer = outer->outer;
    frame->outer = outer;
    frame->code = 0;
    set_top(frame);
}

extern "C" void xv_seh_leave(Frame *frame) noexcept {
    if (top() == frame)
        set_top(frame->outer);
}

extern "C" void xv_seh_accept(Frame *frame, long verdict) {
    if (verdict == EXCEPTION_EXECUTE_HANDLER)
        return;
    const auto *const record = reinterpret_cast<const EXCEPTION_RECORD *>(frame->record);
    if (verdict == EXCEPTION_CONTINUE_SEARCH) {
        // The filter declined. The faulting stack is gone, so the fault is raised again
        // from here for the enclosing frame or the unhandled-exception filter.
        std::fprintf(stderr,
                     "[SEH] fault 0x%08lx at %p declined by a filter; raised again from it\n",
                     record->ExceptionCode, record->ExceptionAddress);
        std::fflush(stderr);
        RaiseException(record->ExceptionCode, EXCEPTION_NONCONTINUABLE, record->NumberParameters,
                       record->ExceptionInformation);
    }
    std::fprintf(stderr,
                 "[SEH] fault 0x%08lx at %p: a filter asked to continue execution, "
                 "which this build cannot do\n",
                 record->ExceptionCode, record->ExceptionAddress);
    std::fflush(stderr);
    std::abort();
}
