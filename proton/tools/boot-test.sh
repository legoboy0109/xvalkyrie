#!/usr/bin/env bash
# Boots a title off-screen, lets it run for a while, then reports: the log's path, whether
# the title is still alive, and the end of the log. The title is LEFT RUNNING so that keys
# can be pressed or more time given; end it with `headless.sh stop`.
#
#   boot-test.sh <game> <seconds> [xvboot arguments...]
#
# <game> is what run.sh takes; XV_* variables pass through. Unlike `headless.sh start` it
# does not wait two minutes on a title that dies early.
set -uo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
source "$HERE/env.sh"
game=${1:?the folder of an unpacked title}
secs=${2:?seconds to let it run}
shift 2

mkdir -p "$WORK/.headless" "$LOGS"
marker=$(mktemp)
("$HERE/tools/headless.sh" start "$game" "$@" >"$WORK/.headless/start.out" 2>&1 &)
sleep "$secs"
log=$(find "$LOGS" -name '*.log' -newer "$marker" | sort | tail -1)
rm -f "$marker"
if [[ -z $log ]]; then
    echo "no log was written; see $WORK/.headless/gamescope.out"
    exit 1
fi
alive=no
for pid in $(pgrep -f 'xvboot\.exe' || true); do
    if { tr '\0' '\n' <"/proc/$pid/environ"; } 2>/dev/null | grep -q "^WINEPREFIX=$PREFIX"; then
        alive=yes
    fi
done
echo "log: $log ($(wc -l <"$log") lines)  alive: $alive"
grep -a -v "placeholder for" "$log" | cut -c1-300 | tail -"${XV_TAIL:-30}"
