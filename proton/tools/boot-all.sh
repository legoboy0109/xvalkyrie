#!/usr/bin/env bash
# Boots each title off-screen in turn and says, in one line each, whether it is still alive
# after a while and how fast it draws: the check that a change broke none of them.
#
#   boot-all.sh <seconds> <game> [<game>...]
#
# <game> is what run.sh takes; XV_* variables pass through to every title. With
# XV_SHOTS=<folder> a picture of each title's window is left there as <game>.png.
set -uo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
secs=${1:?seconds to let each title run}
shift
[[ $# -gt 0 ]] || { echo "usage: boot-all.sh <seconds> <game> [<game>...]" >&2; exit 2; }

for game in "$@"; do
    out=$(XV_TAIL=400 "$HERE/tools/boot-test.sh" "$game" "$secs" 2>&1)
    alive=$(grep -o 'alive: [a-z]*' <<<"$out" | head -1)
    fps=$("$HERE/tools/headless.sh" title 2>/dev/null | grep -o '[0-9]* FPS' | tail -1)
    frames=$(grep -a 'frames presented' <<<"$out" | tail -1 | grep -o '[0-9]* frames')
    faults=$(grep -a -c -E 'guest fault|unhandled exception' <<<"$out")
    printf '%-16s %-10s %-8s %-14s faults: %s\n' "$game" "${alive:-no log}" "${fps:-? FPS}" \
        "${frames:-no frames}" "$faults"
    if [[ -n ${XV_SHOTS:-} ]]; then
        mkdir -p "$XV_SHOTS"
        "$HERE/tools/headless.sh" shot "$XV_SHOTS/$game.png" >/dev/null 2>&1
    fi
    "$HERE/tools/headless.sh" stop >/dev/null 2>&1
    sleep 2
done
