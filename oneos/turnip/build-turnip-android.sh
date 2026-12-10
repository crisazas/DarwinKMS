#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reproducible from-source build of Mesa 26.3.1 Turnip (KGSL) for Android arm64 (Bionic, API 33)
# with static libstdc++ and Snapdragon cntvct_el0 VK_EXT_calibrated_timestamps support.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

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
[ -x "${NDK_BIN}/aarch64-linux-android33-clang" ] || {
    echo "ERROR: ${NDK_BIN}/aarch64-linux-android33-clang not found" >&2
    exit 1
}

MESA_VER="${TURNIP_MESA_VER:-26.3.1}"
if [ "${MESA_VER}" = "26.3.1" ]; then
    MESA_SHA256="${TURNIP_MESA_SHA256:-4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961}"
else
    MESA_SHA256="${TURNIP_MESA_SHA256:-}"
    if [ -z "${MESA_SHA256}" ]; then
        echo "ERROR: TURNIP_MESA_SHA256 is required when overriding TURNIP_MESA_VER (${MESA_VER})" >&2
        exit 1
    fi
fi
MESA_URL="https://archive.mesa3d.org/mesa-${MESA_VER}.tar.xz"

OUT="${REPO_ROOT}/build/turnip-android"
CACHE="${TURNIP_MESA_CACHE:-${REPO_ROOT}/work/cache}"
SRC="${OUT}/src"
BLD="${OUT}/bld"
TAR="${CACHE}/mesa-${MESA_VER}.tar.xz"

mkdir -p "${OUT}" "${CACHE}"

# Find meson >= 1.4.0 (override via MESON=/path/to/meson) or create a pinned venv
meson_ok() {
    command -v "$1" >/dev/null 2>&1 || return 1
    local ver maj min
    ver="$("$1" --version 2>/dev/null || echo 0.0.0)"
    maj="${ver%%.*}"
    min="$(echo "${ver}" | cut -d. -f2)"
    [ "${maj:-0}" -gt 1 ] || { [ "${maj:-0}" -eq 1 ] && [ "${min:-0}" -ge 4 ]; }
}

MESON="${MESON:-}"
if [ -z "${MESON}" ]; then
    for cand in "${OUT}/venv/bin/meson" meson; do
        if meson_ok "${cand}"; then MESON="${cand}"; break; fi
    done
fi
if [ -z "${MESON}" ]; then
    echo "==> Creating pinned Meson venv in ${OUT}/venv"
    python3 -m venv "${OUT}/venv"
    "${OUT}/venv/bin/pip" install -q meson==1.12.1 mako==1.3.10 pyyaml==6.0.2
    MESON="${OUT}/venv/bin/meson"
fi

if [ ! -f "${TAR}" ]; then
    echo "==> Downloading Mesa ${MESA_VER}..."
    curl -fL --retry 3 -o "${TAR}.tmp" "${MESA_URL}"
    mv -f "${TAR}.tmp" "${TAR}"
fi

got_sha="$(sha256sum "${TAR}" | awk '{print $1}')"
if [ "${got_sha}" != "${MESA_SHA256}" ]; then
    echo "ERROR: ${TAR} SHA-256 mismatch (want ${MESA_SHA256}, got ${got_sha})" >&2
    exit 1
fi

if [ ! -f "${SRC}/mesa-${MESA_VER}/meson.build" ]; then
    rm -rf "${SRC}"
    mkdir -p "${SRC}"
    echo "==> Extracting Mesa ${MESA_VER}..."
    tar -C "${SRC}" -xf "${TAR}"
fi

# Deterministic patch: enable calibrated timestamps on Android KGSL using Snapdragon's
# 19.2 MHz cntvct_el0 QTimer (the same always-on counter feeding Adreno RBBM_ALWAYSON_COUNTER).
python3 - "${SRC}/mesa-${MESA_VER}" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
p_knl = root / "src/freedreno/vulkan/tu_knl_kgsl.cc"
s = p_knl.read_text()
old = """static int
kgsl_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   UNREACHABLE("");
   return 0;
}"""
new = """static int
kgsl_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
#if defined(__aarch64__)
   uint64_t cnt = 0;
   __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
   *ts = cnt;
   return 0;
#else
   UNREACHABLE("");
   return 0;
#endif
}"""
if new not in s:
    if old not in s:
        raise SystemExit("ERROR: kgsl_device_get_gpu_timestamp anchor not found")
    p_knl.write_text(s.replace(old, new, 1))

# Verify upstream Mesa 26.3.1 already advertises KHR/EXT_calibrated_timestamps and sets
# timestampPeriod = 1e9 / ALWAYS_ON_FREQUENCY (19.2 MHz -> 52.083 ns, matching cntvct_el0).
p_dev = root / "src/freedreno/vulkan/tu_device.cc"
sd = p_dev.read_text()
for needle in (
    ".KHR_calibrated_timestamps = device->info->props.has_persistent_counter,",
    ".EXT_calibrated_timestamps = device->info->props.has_persistent_counter,",
    "props->timestampPeriod = 1000000000.0 / static_cast<float>(ALWAYS_ON_FREQUENCY);",
):
    if needle not in sd:
        raise SystemExit(f"ERROR: expected calibrated timestamp wiring missing in tu_device.cc: {needle}")

# Allow ONEOS_LINEAR_DISPLAY=1 to force DRM_FORMAT_MOD_LINEAR on Android Native Buffer
# swapchains so msm_drm direct KMS scanout displays zero-copy RGBA_8888 without tiling.
# Must be paired with gpu/host/display_out.hpp setting AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN
# so Qualcomm gralloc allocates the backing AHardwareBuffer in linear layout as well.
p_img = root / "src/freedreno/vulkan/tu_image.cc"
si = p_img.read_text()
old_i = """      plane_layouts = a_plane_layouts;
      modifier = eci.drmFormatModifier;
   }"""
new_i = """      plane_layouts = a_plane_layouts;
      modifier = eci.drmFormatModifier;
      if (getenv("ONEOS_LINEAR_DISPLAY"))
         modifier = DRM_FORMAT_MOD_LINEAR;
   }"""
if new_i not in si:
    if old_i not in si:
        raise SystemExit("ERROR: tu_image.cc ANB modifier anchor not found")
    p_img.write_text(si.replace(old_i, new_i, 1))
PY

cat > "${OUT}/android-aarch64.ini" <<EOF
[binaries]
c = '${NDK_BIN}/aarch64-linux-android33-clang'
cpp = '${NDK_BIN}/aarch64-linux-android33-clang++'
ar = '${NDK_BIN}/llvm-ar'
strip = '${NDK_BIN}/llvm-strip'
pkg-config = 'false'

[built-in options]
c_args = ['-Wno-error=incompatible-function-pointer-types']
cpp_args = ['-Wno-error=incompatible-function-pointer-types']
cpp_link_args = ['-static-libstdc++']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

if [ ! -f "${BLD}/build.ninja" ]; then
    # Note: -Dandroid-stub=true is Mesa's standard flag for cross-compiling Turnip with the
    # standalone Android NDK outside AOSP (uses Mesa's built-in VNDK/libhardware header stubs).
    "${MESON}" setup "${BLD}" "${SRC}/mesa-${MESA_VER}" \
        --cross-file "${OUT}/android-aarch64.ini" \
        --buildtype=release \
        --wrap-mode=nodownload \
        -Dplatforms=android \
        -Dplatform-sdk-version=33 \
        -Dandroid-stub=true \
        -Dgallium-drivers= \
        -Dvulkan-drivers=freedreno \
        -Dfreedreno-kmds=kgsl \
        -Dglx=disabled \
        -Degl=disabled \
        -Dgles1=disabled \
        -Dgles2=disabled \
        -Dopengl=false \
        -Dllvm=disabled \
        -Dvalgrind=disabled \
        -Dlibunwind=disabled \
        -Dlmsensors=disabled \
        -Dzstd=disabled \
        -Dexpat=disabled \
        -Dxmlconfig=disabled \
        -Dcpp_rtti=false
fi

ninja -C "${BLD}" -j"$(nproc)" src/freedreno/vulkan/libvulkan_freedreno.so
cp "${BLD}/src/freedreno/vulkan/libvulkan_freedreno.so" "${OUT}/libvulkan_freedreno.so"
echo "==> Built ${OUT}/libvulkan_freedreno.so ($(du -h "${OUT}/libvulkan_freedreno.so" | cut -f1))"
