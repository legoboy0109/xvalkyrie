#!/usr/bin/env bash
set -euo pipefail

CONFIG="Release"
CONFIG_LOWER="release"
RUN_TESTS=0
VULKAN="OFF"
RECONFIGURE=0
TARGET=""
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

usage() {
    echo "Usage: ./build.sh [Debug|Release] [--test] [--vulkan] [--reconfigure] [--target NAME]"
}

while [[ $# -gt 0 ]]; do
    case "${1}" in
        [Dd]ebug)
            CONFIG="Debug"
            CONFIG_LOWER="debug"
            shift
            ;;
        [Rr]elease)
            CONFIG="Release"
            CONFIG_LOWER="release"
            shift
            ;;
        --vulkan)
            VULKAN="ON"
            shift
            ;;
        --test)
            RUN_TESTS=1
            shift
            ;;
        --reconfigure)
            RECONFIGURE=1
            shift
            ;;
        --target)
            [[ $# -ge 2 ]] || { usage >&2; exit 2; }
            TARGET="${2}"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: ${1}" >&2
            usage >&2
            exit 2
            ;;
    esac
done

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "${ROOT_DIR}"

PLATFORM="linux"
if [[ "$(uname -s)" == "Darwin" ]]; then
    PLATFORM="macos"
fi

TMP_DIR="${ROOT_DIR}/tmp/${PLATFORM}/${CONFIG_LOWER}"
OUT_DIR="${ROOT_DIR}/build/${PLATFORM}"
CACHE="${TMP_DIR}/CMakeCache.txt"

if command -v ninja >/dev/null 2>&1; then
    GENERATOR="Ninja"
else
    GENERATOR="Unix Makefiles"
fi

if [[ ! -f "${CACHE}" ]]; then
    RECONFIGURE=1
elif ! grep -q "^XV_VULKAN:BOOL=${VULKAN}$" "${CACHE}"; then
    RECONFIGURE=1
fi

if [[ "${RECONFIGURE}" -eq 1 ]]; then
    cmake -S . -B "${TMP_DIR}" -G "${GENERATOR}" \
        -DCMAKE_BUILD_TYPE="${CONFIG}" \
        -DXV_OUTPUT_DIR="${OUT_DIR}" \
        -DXV_VULKAN="${VULKAN}" \
        -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
fi

BUILD_TARGETS=()
if [[ -n "${TARGET}" ]]; then
    BUILD_TARGETS=(--target "${TARGET}")
elif [[ "${RUN_TESTS}" -eq 1 ]]; then
    BUILD_TARGETS=(--target xvalkyrie xvboot xv_tests)
    if [[ "${VULKAN}" == "ON" ]]; then
        BUILD_TARGETS+=(xvalkyrie-vk-check)
    fi
fi

cmake --build "${TMP_DIR}" --parallel "${JOBS}" "${BUILD_TARGETS[@]}"

if [[ "${RUN_TESTS}" -eq 1 ]]; then
    ctest --test-dir "${TMP_DIR}" --output-on-failure --parallel "${JOBS}"
fi

echo "Built: ${OUT_DIR}/xvalkyrie and ${OUT_DIR}/xvboot"
