# Sourced by the scripts in this folder: where things are.
#   XV_WORK    everything built or created (default: build/proton in the repository)
#   XV_PROTON  the Proton to run under (default: the newest GE-Proton that Steam has)
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK="${XV_WORK:-$REPO/build/proton}"
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
BIN="$WORK/bin"         # xvboot.exe and what it loads
PREFIX="$WORK/prefix"   # the Proton prefix: the title's saves and XValkyrie's logs are in it
LOGS="$PREFIX/pfx/drive_c/users/steamuser/AppData/Roaming/xvalkyrie/logs"
STEAM="${XV_STEAM:-$HOME/.local/share/Steam}"

find_proton() {
    if [[ -n ${XV_PROTON:-} ]]; then
        PROTON=$XV_PROTON
    else
        PROTON=$(find "$STEAM/compatibilitytools.d" -maxdepth 1 -name 'GE-Proton*' 2>/dev/null |
            sort -V | tail -1)
    fi
    if [[ -z $PROTON || ! -x $PROTON/proton ]]; then
        echo "No GE-Proton found in $STEAM/compatibilitytools.d; set XV_PROTON to one." >&2
        exit 1
    fi
}

# The folder of a title's files (the one with its executable): a path to a dump, or the
# name of one under $WORK/games. Either the folder itself or a version folder inside it
# holds Mount/.
find_game() {
    local root=$1
    [[ -d $root ]] || root="$WORK/games/$1"
    [[ -d $root ]] || { echo "no game at '$1' or under $WORK/games" >&2; exit 1; }
    if [[ -d $root/Mount ]]; then
        GAME="$root/Mount"
    else
        GAME=$(find -L "$root" -mindepth 2 -maxdepth 3 -type d -name Mount | head -1)
        [[ -n $GAME ]] || { echo "no Mount/ found under $root" >&2; exit 1; }
    fi
}
