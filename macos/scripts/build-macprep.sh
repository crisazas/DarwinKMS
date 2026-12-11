#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build macos/tools/macprep for host (Linux/macOS) or Android arm64.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

TARGET="${1:-host}"
GO_BIN="${GO_BIN:-}"
if [ -z "${GO_BIN}" ]; then
    for cand in "${REPO_ROOT}"/work/go/pkg/mod/golang.org/toolchain@v0.0.1-go1.26.*/bin/go; do
        [ -x "${cand}" ] && { GO_BIN="${cand}"; break; }
    done
fi
[ -n "${GO_BIN}" ] || GO_BIN="$(command -v go)"

export GOPATH="${GOPATH:-${REPO_ROOT}/work/go}"
export GOCACHE="${GOCACHE:-${REPO_ROOT}/work/gocache}"

if [ "${TARGET}" = "host" ]; then
    mkdir -p "${REPO_ROOT}/build/host"
    HOSTDEV="${REPO_ROOT}/work/hostdev/root/usr/lib/x86_64-linux-gnu"
    EXTRA_LDFLAGS=""
    if [ -d "${HOSTDEV}" ]; then
        EXTRA_LDFLAGS="-B ${HOSTDEV} -L${HOSTDEV}"
    fi
    (cd "${REPO_ROOT}/macos/tools/macprep" && \
        CGO_ENABLED=1 CGO_LDFLAGS="${EXTRA_LDFLAGS}" \
        "${GO_BIN}" build -mod=readonly -trimpath -o "${REPO_ROOT}/build/host/macprep" .)
    ls -lh "${REPO_ROOT}/build/host/macprep"
elif [ "${TARGET}" = "android" ]; then
    NDK="${ANDROID_NDK:-${HOME}/Android/Sdk/ndk/29.0.14206865}"
    CC="$(echo "${NDK}"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang)"
    mkdir -p "${REPO_ROOT}/build/android"
    (cd "${REPO_ROOT}/macos/tools/macprep" && \
        CGO_ENABLED=1 GOOS=android GOARCH=arm64 CC="${CC}" \
        "${GO_BIN}" build -mod=readonly -trimpath -ldflags="-s -w" \
        -o "${REPO_ROOT}/build/android/macprep" .)
    ls -lh "${REPO_ROOT}/build/android/macprep"
else
    echo "Usage: macos/scripts/build-macprep.sh [host|android]" >&2
    exit 2
fi
