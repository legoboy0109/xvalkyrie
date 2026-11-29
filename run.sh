#!/usr/bin/env bash
set -euo pipefail

CONFIG="Release"
BUILD_ARGS=()

while [[ $# -gt 0 ]]; do
    case "${1}" in
        [Dd]ebug)
            CONFIG="Debug"
            shift
            ;;
        [Rr]elease)
            CONFIG="Release"
            shift
            ;;
        --vulkan|--reconfigure)
            BUILD_ARGS+=("${1}")
            shift
            ;;
        --)
            shift
            break
            ;;
        *)
            break
            ;;
    esac
done

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
"${ROOT_DIR}/build.sh" "${CONFIG}" --target xvalkyrie "${BUILD_ARGS[@]}"

PLATFORM="linux"
if [[ "$(uname -s)" == "Darwin" ]]; then
    PLATFORM="macos"
fi

exec "${ROOT_DIR}/build/${PLATFORM}/xvalkyrie" "$@"
