#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run a macOS ARM64 binary under ikernel on the S25 in /data/local/tmp/macos
# (does NOT touch One UI, SurfaceFlinger, DRM, or /data/local/tmp/idroid).
set -euo pipefail

DST="/data/local/tmp/macos"
if [ $# -lt 1 ]; then
    echo "Usage: macos/scripts/macos-run.sh [ikernel flags...] /guest/program [args...]" >&2
    exit 2
fi

ARGS=""
for a in "$@"; do
    ARGS="${ARGS} $(printf '%q' "$a")"
done

adb shell "${DST}/ikernel --root ${DST}/root --scratch ${DST}/scratch --panel-port 0 ${ARGS}"
