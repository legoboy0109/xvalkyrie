#!/usr/bin/env bash
# Does a title make sound? Boots it off-screen with its audio routed to a temporary silent
# output (nothing reaches the speakers), records that output and reports how loud it was.
#
#   sound-check.sh <game> <boot seconds> [record seconds] [keys to press first...]
#
# Prints the recording's path and its peak / average level per 10 seconds; a peak of
# 0.000000 means silence. The title is stopped afterwards. <game> is what run.sh takes.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
game=${1:?the folder of an unpacked title}
boot=${2:?seconds to wait before recording}
secs=${3:-10}
shift; shift; [[ $# -gt 0 ]] && shift
out=${XV_SOUND_OUT:-$(mktemp --suffix=.wav)}

sink=xv_sound_check_$$
module=$(pactl load-module module-null-sink sink_name="$sink" sink_properties=device.description=XValkyrie-sound-check) || exit 1

# PULSE_SINK covers most streams, but not all: one opened on a named device (a movie's
# sound through WASAPI) or one the sound server remembers another output for lands on the
# speakers. So every stream of the game is moved over as soon as it shows up.
herd() {
    while sleep 0.3; do
        pactl -f json list sink-inputs 2>/dev/null | python3 -c '
import json, sys
for stream in json.load(sys.stdin):
    if stream.get("properties", {}).get("application.name") == "xvboot.exe":
        print(stream["index"])' | while read -r input; do
            pactl move-sink-input "$input" "$sink" 2>/dev/null
        done
    done
}
herd &
herder=$!
trap 'kill "$herder" 2>/dev/null; "$HERE/headless.sh" stop >/dev/null 2>&1; pactl unload-module "$module"' EXIT

XV_SOUND=1 PULSE_SINK=$sink XV_TAIL=3 "$HERE/boot-test.sh" "$game" "$boot"
for key in "$@"; do
    "$HERE/headless.sh" press "$key"
    sleep 2
done
timeout "$secs" parec -d "$sink.monitor" --file-format=wav "$out"
echo "recording: $out"
for ((from = 0; from < secs; from += 10)); do
    printf '%3ss: ' "$from"
    sox "$out" -n trim "$from" 10 stat 2>&1 | grep -E "Maximum amplitude|RMS     amplitude" |
        sed 's/ amplitude: */ /; s/Maximum/peak/; s/RMS    /average/' | tr '\n' ' '
    echo
done
