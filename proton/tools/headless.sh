#!/usr/bin/env bash
# Runs a title off-screen for automated checks: no window on the desktop, no stolen
# keyboard focus, no sound. It runs inside a headless gamescope session.
#
#   headless.sh start <game> [xvboot arguments...]
#                                launch (muted) and wait until the title's surface is up
#   headless.sh press <key> [s]  hold a key for s seconds (default 0.15); space is the A button
#   headless.sh title            the window title (shows the live FPS)
#   headless.sh log              path of this run's XValkyrie log
#   headless.sh shot <file>      a picture of what the title shows now (.png, or .avif as
#                                gamescope makes it)
#   headless.sh stop             end the off-screen instance (and only it)
#
# <game> is what run.sh takes. Any XV_* / PROTON_LOG* variables in the environment reach the
# title as usual, e.g.
#   XV_FRAME_DUMP=/tmp/f.bmp XV_FRAME_DUMP_AT=1200 headless.sh start <game>
# (a screenshot of the off-screen window taken with X tools comes back black; `shot` asks
# gamescope itself, and a frame dump shows a Direct3D 11 title's own back buffer).
# XV_SOUND=1 leaves the sound on; sound-check.sh records it without playing it.
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
source "$HERE/env.sh"
STATE="$WORK/.headless"

display() { sed -n 1p "$STATE/session"; }
window() { DISPLAY=$(display) xdotool search --name "\[.*\] \|" | sed -n 1p; }

case "${1:-}" in
start)
    "$0" stop
    mkdir -p "$STATE" "$LOGS"
    before=$(find "$LOGS" -name '*.log' | wc -l)
    # muted unless XV_SOUND is set (then PULSE_SINK=<sink> picks where the sound goes)
    mute=(XV_MUTE=1)
    [[ -n ${XV_SOUND:-} ]] && mute=()
    env "${mute[@]}" setsid gamescope --backend headless -W 1280 -H 720 -- \
        "$HERE/run.sh" "${@:2}" >"$STATE/gamescope.out" 2>&1 &
    echo $! >"$STATE/pid"
    for _ in $(seq 1 120); do
        sleep 1
        [[ $(find "$LOGS" -name '*.log' | wc -l) -gt $before ]] || continue
        log=$(ls -t "$LOGS"/*.log | sed -n 1p)
        shown=$(grep -a -o "Starting Xwayland on :[0-9]*" "$STATE/gamescope.out" | sed -n 1p | grep -o ":[0-9]*" || true)
        # written as soon as the title is up: `press`, `title` and `log` then work while a
        # slow title is still loading, and for one that never logs its surface
        printf '%s\n%s\n' "$shown" "$log" >"$STATE/session"
        grep -a -Eq "title surface|[0-9]+ frames presented" "$log" && break
    done
    if [[ -z ${log:-} ]] || ! grep -a -Eq "title surface|[0-9]+ frames presented" "$log"; then
        echo "the title's surface never came up; see $STATE/gamescope.out and ${log:-no log}" >&2
        exit 1
    fi
    echo "up: display $shown, log $log"
    ;;
press)
    key=${2:?key name, e.g. space}
    DISPLAY=$(display) xdotool keydown "$key"
    sleep "${3:-0.15}"
    DISPLAY=$(display) xdotool keyup "$key"
    ;;
title)
    DISPLAY=$(display) xdotool getwindowname "$(window)"
    ;;
log)
    sed -n 2p "$STATE/session"
    ;;
shot)
    out=${2:?file to write, .png or .avif}
    # gamescope writes /tmp/gamescope_<time>.avif when it gets SIGUSR2
    marker=$(mktemp)
    kill -USR2 "$(cat "$STATE/pid")"
    shot=""
    for _ in $(seq 1 50); do
        sleep 0.2
        shot=$(find /tmp -maxdepth 1 -name 'gamescope_*.avif' -newer "$marker" -size +0 2>/dev/null | sed -n 1p)
        [[ -n $shot ]] && break
    done
    rm -f "$marker"
    [[ -n $shot ]] || { echo "gamescope wrote no screenshot" >&2; exit 1; }
    sleep 0.3 # let it finish the file
    if [[ $out == *.avif ]]; then
        mv "$shot" "$out"
    else
        magick "$shot" "$out" && rm -f "$shot"
    fi
    ;;
stop)
    # only this work folder's gamescope session (setsid made it a process group): those of
    # other work folders (XV_WORK) and the user's own keep running
    if [[ -s $STATE/pid ]]; then
        kill -- "-$(cat "$STATE/pid")" 2>/dev/null || true
        rm -f "$STATE/pid"
        sleep 1
    fi
    # Wine leaves service processes behind; end those of this prefix only
    for pid in $(pgrep -f 'windows.system32|wineserver|explorer|winedevice|services\.exe|xvboot' || true); do
        # (a process can be gone by now: the braces keep the shell's own complaint quiet)
        if { tr '\0' '\n' <"/proc/$pid/environ"; } 2>/dev/null | grep -q "^WINEPREFIX=$PREFIX"; then
            kill -9 "$pid" 2>/dev/null || true
        fi
    done
    ;;
*)
    sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac
