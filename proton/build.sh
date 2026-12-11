#!/usr/bin/env bash
# Cross-builds XValkyrie's Windows programs (xvboot.exe, xvalkyrie.exe) on Linux with MinGW
# GCC, to run them under Proton (run.sh). See README.md in this folder.
#
#   proton/build.sh                    builds into build/proton/bin
#   XV_WORK=/some/dir proton/build.sh  a work folder of its own (build, prefix, games)
#   XV_JOBS=8 proton/build.sh
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/env.sh"
WINRT="$WORK/winrt-headers"
BUILD="$WORK/cmake"

[[ -f $WINRT/winrt/base.h ]] || "$HERE/winrt-headers.sh" "$WINRT"

# XValkyrie is written for MSVC. Besides the headers GCC lacks, it needs its "the standard
# says this cannot happen" optimizations off, because the runtime calls into objects of the
# *title* through interfaces GCC believes it sees every implementation of:
#   -fno-devirtualize*   REQUIRED. Without it GCC turns calls through COM interfaces of an
#                        anonymous namespace (the title's IIterable in combase_storage.cpp)
#                        into `call __cxa_pure_virtual`, a jump to a null weak symbol: the
#                        title dies the first time it lists its save containers.
#   -fno-strict-aliasing, -fwrapv, -fno-delete-null-pointer-checks
#                        MSVC never exploits these; the code reads title memory as any type.
#   -g1                  function names and line tables, so addr2line works on a crash address.
CXXFLAGS="-include $HERE/mingw/compat.h -I$HERE/dx-headers -I$HERE/mingw"
CXXFLAGS+=" -fpermissive -DINITGUID"
CXXFLAGS+=" -fno-devirtualize -fno-devirtualize-speculatively -fno-strict-aliasing"
CXXFLAGS+=" -fwrapv -fno-delete-null-pointer-checks -g1"
# GCC and MSVC disagree on how a COM method returns a struct (the "XV patch" notes in
# dx-headers/d3d12.h handle Direct3D 12). This puts mingw-w64's own headers in the explicit
# form that agrees with MSVC as well.
CXXFLAGS+=" -DWIDL_EXPLICIT_AGGREGATE_RETURNS"

# Precompiled headers go stale silently when the flags or the force-included header change.
if [[ -f $BUILD/CMakeCache.txt ]]; then
    if ! grep -qF -- "CMAKE_CXX_FLAGS:STRING=$CXXFLAGS" "$BUILD/CMakeCache.txt" ||
        [[ -n $(find "$BUILD" -name '*.gch' ! -newer "$HERE/mingw/compat.h" -print -quit) ]]; then
        find "$BUILD" -name '*.gch' -delete
    fi
fi

# TRY_COMPILE as a static library: -municode (xvboot defines wmain) makes CMake's own "does
# the compiler work" program fail to link.
cmake -S "$REPO" -B "$BUILD" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
    -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ \
    -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
    -DXV_OUTPUT_DIR="$BIN" \
    -DXV_WINRT_INCLUDE_DIR="$WINRT" \
    -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="-municode -static-libgcc -static-libstdc++"

cmake --build "$BUILD" -j "${XV_JOBS:-$(nproc)}"

# the MinGW runtime DLLs the programs still load (where they are depends on the distribution)
for dll in libssp-0.dll libwinpthread-1.dll; do
    file=$(find /usr/x86_64-w64-mingw32 /usr/lib/gcc/x86_64-w64-mingw32 -name "$dll" 2>/dev/null |
        grep -v win32 | head -1)
    [[ -n $file ]] || { echo "ERROR: $dll of MinGW not found" >&2; exit 1; }
    cp -u "$file" "$BIN/"
done
cp -u "$HERE/dxvk.conf" "$BIN/"

# A check for the miscompile described above: no direct call to the pure-virtual trap may
# be left in the WinRT code. (Guarded `TLS init function` weak calls elsewhere are fine.)
if x86_64-w64-mingw32-objdump -d -C "$BIN/xvboot.exe" |
    awk '/^[0-9a-f]+ <.*>:$/ {f=$0} /call +100000000 / {print f}' |
    grep -q 'durango::winrt'; then
    echo "ERROR: devirtualized pure-virtual calls are back in the WinRT code" >&2
    exit 1
fi
echo "Built: $BIN/xvboot.exe"
