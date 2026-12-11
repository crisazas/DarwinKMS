#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reproducible from-source build for DarwinKMS native binaries on Android arm64:
#   - build/oneos/bin/oneos-turnip-exec   (private mount-namespace Turnip HAL injector)
#   - build/oneos/bin/oneos-ios-drm       (zero-copy DRM/KMS + evdev multitouch bridge)
#   - build/oneos/bin/oneos-ios-audio     (native Qualcomm PAL speaker audio bridge)
#   - build/oneos/bin/oneos-ios-hw        (Layer-2 host hardware daemon: backlight, battery, EV_FF haptics)
#   - build/android/ikernel               (iDroid XNU userspace kernel)
#   - build/turnip-android/libvulkan_freedreno.so (with --turnip, or if missing)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

NDK="${ANDROID_NDK:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
if [ -z "${NDK}" ]; then
    for cand in "${ANDROID_HOME:-}/ndk/29.0.14206865" "${HOME}/Android/Sdk/ndk/29.0.14206865"; do
        [ -d "${cand}" ] && { NDK="${cand}"; break; }
    done
fi
[ -n "${NDK}" ] && [ -d "${NDK}" ] || {
    echo "ERROR: Android NDK 29 not found (set ANDROID_NDK=/path/to/ndk/29.0.14206865)" >&2
    exit 1
}
NDK_BINS=("${NDK}"/toolchains/llvm/prebuilt/*/bin)
if [ "${#NDK_BINS[@]}" -ne 1 ] || [ ! -d "${NDK_BINS[0]}" ]; then
    echo "ERROR: expected exactly one NDK prebuilt toolchain dir under ${NDK}, found ${#NDK_BINS[@]}" >&2
    exit 1
fi
NDK_BIN="${NDK_BINS[0]}"
CC="${NDK_BIN}/aarch64-linux-android33-clang"
[ -x "${CC}" ] || { echo "ERROR: ${CC} not found" >&2; exit 1; }

OUT="${REPO_ROOT}/build/oneos/bin"
mkdir -p "${OUT}"

BUILD_TURNIP=0
BUILD_IKERNEL=1
BUILD_GPU_HOST=1
SKIP_TURNIP=0
for arg in "$@"; do
    case "${arg}" in
        --turnip) BUILD_TURNIP=1 ;;
        --no-turnip) SKIP_TURNIP=1 ;;
        --no-ikernel) BUILD_IKERNEL=0 ;;
        --no-gpu-host) BUILD_GPU_HOST=0 ;;
        *) echo "Usage: oneos/build.sh [--turnip] [--no-turnip] [--no-ikernel] [--no-gpu-host]" >&2; exit 2 ;;
    esac
done

echo "==> Building oneos-turnip-exec..."
"${CC}" -O2 -Wall -Wextra -Werror -static \
    "${SCRIPT_DIR}/src/oneos-turnip-exec.c" -o "${OUT}/oneos-turnip-exec"

echo "==> Building oneos-ios-drm..."
"${CC}" -O2 -Wall -Wextra -Werror \
    "${SCRIPT_DIR}/src/oneos-ios-drm.c" -landroid -lnativewindow -o "${OUT}/oneos-ios-drm"

echo "==> Building oneos-ios-audio..."
"${CC}" -O2 -Wall -Wextra -Werror \
    "${SCRIPT_DIR}/src/oneos-ios-audio.c" -ldl -o "${OUT}/oneos-ios-audio"

echo "==> Building oneos-ios-hw..."
"${CC}" -O2 -Wall -Wextra -Werror \
    "${SCRIPT_DIR}/src/oneos-ios-hw.c" -o "${OUT}/oneos-ios-hw"

if [ "${BUILD_GPU_HOST}" = "1" ]; then
    RVG="${REPO_ROOT}/work/src/reims-vgpu"
    CXX="${NDK_BIN}/aarch64-linux-android33-clang++"
    RVG_LIB_DIR=""
    if [ -f "${REPO_ROOT}/build/gpu/dist/lib/libreims_vgpu.so" ]; then
        RVG_LIB_DIR="${REPO_ROOT}/build/gpu/dist/lib"
    elif [ -f "${REPO_ROOT}/build/from-apk/lib/arm64-v8a/libreims_vgpu.so" ]; then
        RVG_LIB_DIR="${REPO_ROOT}/build/from-apk/lib/arm64-v8a"
    fi
    if [ ! -d "${RVG}" ] || [ -z "${RVG_LIB_DIR}" ]; then
        cat >&2 <<EOF
ERROR: Cannot build gpu-host because reims-vgpu sources or libreims_vgpu.so are missing.
  Expected sources : ${RVG}
  Expected library : ${REPO_ROOT}/build/gpu/dist/lib/libreims_vgpu.so
Run the upstream reproducible GPU build first:
  sh scripts/gpu-sources.sh
  ANDROID_NDK="${NDK}" sh scripts/build-gpu.sh lib
Or pass --no-gpu-host if you only want to compile the OneOS C tools (e.g. CI).
EOF
        exit 1
    fi
    echo "==> Building gpu-host (with ONEOS_LINEAR_DISPLAY support)..."
    "${CXX}" -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
        -I "${RVG}/crates/reims-vgpu-c/include" \
        -I "${RVG}/crates/reims-vgpu-graphics/include" \
        -I "${RVG}/guest/kext/src" \
        -I "${REPO_ROOT}/kernel" \
        "${REPO_ROOT}/gpu/host/gpu-host.cpp" -o "${OUT}/gpu-host" \
        -L "${RVG_LIB_DIR}" -lreims_vgpu -lmediandk -lnativewindow -landroid -static-libstdc++ \
        -Wl,-rpath,'$ORIGIN/../lib'
fi

if [ "${BUILD_IKERNEL}" = "1" ]; then
    echo "==> Building ikernel..."
    ANDROID_NDK="${NDK}" sh "${REPO_ROOT}/scripts/build.sh"
fi

if [ "${SKIP_TURNIP}" = "0" ] && { [ "${BUILD_TURNIP}" = "1" ] || [ ! -f "${REPO_ROOT}/build/turnip-android/libvulkan_freedreno.so" ]; }; then
    echo "==> Building Mesa 26.3.1 Turnip KGSL (Android arm64)..."
    ANDROID_NDK="${NDK}" bash "${SCRIPT_DIR}/turnip/build-turnip-android.sh"
fi

BUILT=("${OUT}/oneos-turnip-exec" "${OUT}/oneos-ios-drm" "${OUT}/oneos-ios-audio" "${OUT}/oneos-ios-hw")
[ "${BUILD_GPU_HOST}" = "1" ] && BUILT+=("${OUT}/gpu-host")
[ "${BUILD_IKERNEL}" = "1" ] && BUILT+=("${REPO_ROOT}/build/android/ikernel")
[ "${SKIP_TURNIP}" = "0" ] && BUILT+=("${REPO_ROOT}/build/turnip-android/libvulkan_freedreno.so")

echo "==> OneOS iDroid build complete:"
ls -lh "${BUILT[@]}"
