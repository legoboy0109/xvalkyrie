#!/usr/bin/env bash
# Runs an unpacked Xbox One title with XValkyrie (the xvboot.exe of build.sh) under
# GE-Proton. Makes its Proton prefix on first use.
#
#   proton/run.sh <game> [--backend d3d11|d3d12|vulkan] [more xvboot arguments...]
#
# <game> is the folder of an unpacked title (it, or a version folder in it, holds Mount/),
# or the name of such a folder under build/proton/games. XV_WORK and XV_PROTON: see env.sh.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/env.sh"
find_proton
find_game "${1:?the folder of an unpacked title}"
shift
[[ -f $BIN/xvboot.exe ]] || { echo "no $BIN/xvboot.exe: run proton/build.sh first" >&2; exit 1; }

export STEAM_COMPAT_DATA_PATH="$PREFIX"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$STEAM"
SYS32="$PREFIX/pfx/drive_c/windows/system32"

# XValkyrie hands a title's imports of the C++ runtime (vccorlib140, msvcp140,
# vcruntime140, concrt140) to the host's System32: it expects the ordinary Visual C++
# 2015-2022 redistributable of a Windows desktop. Wine has no vccorlib140 at all, so
# Microsoft's own set goes into the prefix and has to win over Wine's.
# The console's vccorlib140 or kernelx out of a dump's EmbeddedXvd will not do: those would
# run against Wine's ntdll without emulation (they need exports Wine lacks and fault in its
# exception paths).
CRT=(vccorlib140 msvcp140 msvcp140_1 msvcp140_2 msvcp140_atomic_wait msvcp140_codecvt_ids
     vcruntime140 vcruntime140_1 concrt140)

is_microsoft_dll() { [[ -f $1 ]] && strings -el "$1" 2>/dev/null | grep -q "Microsoft Corporation"; }

if ! is_microsoft_dll "$SYS32/vccorlib140.dll"; then
    mkdir -p "$PREFIX"
    if [[ ! -d $SYS32 ]]; then
        echo "Creating the Proton prefix (first run)..." >&2
        (cd "$BIN" && "$PROTON/proton" run wineboot -u >/dev/null 2>&1) || true
    fi
    # any Steam game that installed the redistributable has the files
    donor=""
    for candidate in "$STEAM"/steamapps/compatdata/*/pfx/drive_c/windows/system32; do
        if is_microsoft_dll "$candidate/vccorlib140.dll"; then donor=$candidate; break; fi
    done
    if [[ -z $donor ]]; then
        echo "No Microsoft Visual C++ runtime found in a Steam prefix." >&2
        echo "Install it into this one with: WINEPREFIX=$PREFIX/pfx winetricks vcrun2022" >&2
        exit 1
    fi
    for name in "${CRT[@]}"; do cp "$donor/$name.dll" "$SYS32/$name.dll"; done
    echo "Installed the Microsoft Visual C++ runtime from $donor" >&2
fi

# The frame rate is capped at 60 (dxvk.conf): XValkyrie's Direct3D 11 path does not pace
# frames itself, so on a faster display a 60 FPS title would run fast.
export DXVK_CONFIG_FILE="${DXVK_CONFIG_FILE:-$BIN/dxvk.conf}"

crt_list=$(IFS=,; echo "${CRT[*]}")
export WINEDLLOVERRIDES="${crt_list}=n,b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"

cd "$BIN"
exec "$PROTON/proton" run ./xvboot.exe exec "$GAME" "$@"
