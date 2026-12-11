#!/usr/bin/env bash
# Builds and runs the self-test of the XV_TRY / XV_EXCEPT emulation of the MinGW build
# (src/runtime/common/seh.hpp) under Proton. One line per check; the exit code is the
# number of failures.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
source "$HERE/env.sh"
find_proton
mkdir -p "$PREFIX"
DIR=$(mktemp -d); trap 'rm -rf "$DIR"' EXIT
x86_64-w64-mingw32-g++ -std=c++20 -O3 -Wall -Wextra -Wno-volatile -fno-strict-aliasing \
    -I"$REPO/src" -o "$DIR/seh_test.exe" \
    "$HERE/tests/seh_test.cpp" "$REPO/src/runtime/common/seh_mingw.cpp" -static
cd "$DIR"   # the test writes its results next to itself: stdout is lost under `proton run`
code=0
STEAM_COMPAT_DATA_PATH="$PREFIX" STEAM_COMPAT_CLIENT_INSTALL_PATH="$STEAM" \
    timeout 120 "$PROTON/proton" run ./seh_test.exe >/dev/null 2>&1 || code=$?
cat sehtest-out.txt
exit "$code"
