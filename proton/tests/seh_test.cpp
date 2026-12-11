#include "runtime/common/seh.hpp"
#include <windows.h>
#include <cstdio>
#include <stdexcept>
#include <thread>
static FILE *out;
static int failures = 0;
#define CHECK(what, ok) do { bool r = (ok); std::fprintf(out, "%s %s\n", r ? "ok  " : "FAIL", what); if (!r) ++failures; std::fflush(out); } while (0)

__attribute__((noinline)) int read_at(volatile int *p) { return *p; }
__attribute__((noinline)) int deep(int n, volatile int *p) { return n ? deep(n - 1, p) + 1 : read_at(p); }

int probe(volatile int *p) {
    XV_TRY {
        return read_at(p);
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
int av_only(int a, volatile int b, volatile int *p) {
    XV_TRY {
        if (p) return *p;
        return a / b;
    } XV_EXCEPT (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return -2;
    }
}
int nested(volatile int b) {
    XV_TRY {
        return av_only(1, b, nullptr); // divide fault: inner declines, raised again
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode() == EXCEPTION_INT_DIVIDE_BY_ZERO ? -3 : -4;
    }
}
int counted(volatile int *p) {
    volatile int count = 0;
    XV_TRY {
        for (; count < 10; count = count + 1)
            if (count == 7) read_at(p);
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}
unsigned long long info_address(volatile int *p) {
    XV_TRY {
        return read_at(p);
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
        auto *info = GetExceptionInformation();
        return info->ExceptionRecord->ExceptionInformation[1] + (info->ContextRecord->Rip ? 0 : 1000);
    }
}
int handler_faults(volatile int *p) {
    XV_TRY {
        XV_TRY {
            return read_at(p);
        } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
            return read_at(p) + 5; // a fault in the handler is the outer frame's
        }
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
        return -6;
    }
}
int cxx_through() {
    XV_TRY {
        throw std::runtime_error("x");
    } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) {
        return -7; // must not happen: C++ exceptions are not faults
    }
}
int main() {
    out = std::fopen("sehtest-out.txt", "w");
    int value = 42;
    CHECK("no fault returns the value", probe(&value) == 42);
    CHECK("null read is caught", probe(nullptr) == -1);
    CHECK("unmapped read is caught", probe(reinterpret_cast<int *>(0x10)) == -1);
    CHECK("caught again after a catch", probe(nullptr) == -1 && probe(&value) == 42);
    XV_TRY { CHECK("fault 40 calls deep", deep(40, nullptr) == 12345); } XV_EXCEPT (EXCEPTION_EXECUTE_HANDLER) { CHECK("fault 40 calls deep", true); }
    CHECK("filter accepts an access violation", av_only(1, 1, nullptr) == 1 && av_only(1, 1, reinterpret_cast<int *>(8)) == -2);
    CHECK("declined fault reaches the outer frame with its code", nested(0) == -3);
    CHECK("volatile local keeps its value", counted(nullptr) == 7);
    CHECK("exception information is the fault's", info_address(reinterpret_cast<int *>(0x1230)) == 0x1230);
    CHECK("fault inside a handler goes to the outer frame", handler_faults(nullptr) == -6);
    SetLastError(1234);
    probe(&value); probe(nullptr);
    CHECK("last error survives", GetLastError() == 1234);
    bool caught = false;
    try { cxx_through(); } catch (const std::runtime_error &) { caught = true; }
    CHECK("C++ exception passes through", caught);
    CHECK("frames are popped after a C++ unwind", probe(nullptr) == -1 && probe(&value) == 42);
    int from_thread = 0;
    std::thread([&] { from_thread = probe(nullptr) + nested(0); }).join();
    CHECK("works on another thread", from_thread == -4);
    const auto start = GetTickCount64();
    long long sum = 0;
    for (int i = 0; i < 2000000; ++i) sum += probe(&value);
    const auto clean = GetTickCount64() - start;
    for (int i = 0; i < 20000; ++i) sum += probe(nullptr);
    const auto faulting = GetTickCount64() - start - clean;
    CHECK("loops", sum == 2000000ll * 42 - 20000);
    std::fprintf(out, "2M clean passes %llu ms, 20k faults %llu ms\n", clean, faulting);
    std::fprintf(out, "failures %d\n", failures);
    std::fclose(out);
    return failures;
}
