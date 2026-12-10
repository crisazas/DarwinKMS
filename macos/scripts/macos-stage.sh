#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Stage macOS 27.2.1 rootfs (cli subset or full) and ikernel onto /data/local/tmp/macos on the S25.
# Uses tar streaming over adb to preserve every symlink and executable permission bit.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ROOT_SRC="${MACOS_ROOT_SRC:-${REPO_ROOT}/work/macos/root}"
DST="/data/local/tmp/macos"
MODE="${1:-cli}"

if [ ! -d "${ROOT_SRC}/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld" ]; then
    echo "ERROR: prepared macOS rootfs not found at ${ROOT_SRC}" >&2
    exit 1
fi

adb shell "mkdir -p ${DST}/root ${DST}/scratch"
adb push "${REPO_ROOT}/build/android/ikernel" "${DST}/ikernel" >/dev/null
adb shell "chmod +x ${DST}/ikernel"
if [ -f "${REPO_ROOT}/build/android/macprep" ]; then
    adb push "${REPO_ROOT}/build/android/macprep" "${DST}/macprep" >/dev/null
    adb shell "chmod +x ${DST}/macprep"
fi

case "${MODE}" in
    cli)
        echo "==> Streaming macOS Fase 1 CLI + launchd subset + prepared dyld_shared_cache (~7.8 GiB) -> ${DST}/root ..."
        # Stream top-level symlinks and essential CLI/launchd directories while preserving symlinks
        tar -C "${ROOT_SRC}" -cf - \
            etc var tmp bin sbin \
            private/etc private/var private/tmp \
            Library Users Volumes \
            usr/bin usr/sbin usr/lib usr/libexec usr/share/zoneinfo usr/share/misc usr/share/terminfo \
            System/Cryptexes \
            System/Volumes/Data \
            System/Volumes/VM \
            System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld \
            System/Volumes/Preboot/Cryptexes/OS/usr/lib \
            System/Library/CoreServices/SystemVersion.plist \
            System/Library/CoreServices/rc.trampoline \
            System/Library/Caches/idroid \
            System/Library/Filesystems/apfs.fs \
            System/Library/Sandbox \
            System/Library/UserManagement \
            System/Library/OpenDirectory \
            System/Library/JetsamProperties \
            System/Library/LaunchDaemons \
            System/Library/xpc \
            | adb exec-in "tar -C ${DST}/root -xf -"
        adb shell "mkdir -p ${DST}/disks ${DST}/scratch && if [ ! -f ${DST}/disks/disk0s1 ]; then truncate -s 128G ${DST}/disks/disk0s1 && ${DST}/ikernel --root ${DST}/root --scratch ${DST}/scratch --panel-port 0 /sbin/newfs_apfs -C -v 'Macintosh HD' /dev/disk0s1; fi"
        adb shell "if [ -x ${DST}/macprep ]; then ${DST}/macprep prune-launchd -mode cli ${DST}/root; fi"
        ;;
    gui)
        echo "==> Streaming macOS Fase 2 GUI frameworks/CoreServices/Fonts/HIDPlugins/ICU/Wallpapers (~10.0 GiB) -> ${DST}/root ..."
        tar -C "${ROOT_SRC}" \
            --exclude='System/Library/PrivateFrameworks/CoreRE.framework' \
            --exclude='System/Library/PrivateFrameworks/MediaAnalysis.framework' \
            --exclude='System/Library/PrivateFrameworks/VisualLookUp.framework' \
            --exclude='System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework' \
            --exclude='System/Library/PrivateFrameworks/VoiceServices.framework' \
            --exclude='System/Library/PrivateFrameworks/CoreSceneUnderstanding.framework' \
            --exclude='System/Library/PrivateFrameworks/CVNLP.framework' \
            --exclude='System/Library/PrivateFrameworks/EmbeddingCore.framework' \
            -cf - \
            usr/share/icu \
            usr/share/langid \
            usr/share/zoneinfo.default \
            usr/share/locale \
            usr/share/sandbox \
            "Library/User Pictures" \
            "System/Library/Desktop Pictures/Solid Colors" \
            System/Library/CoreServices \
            System/Library/Frameworks \
            System/Library/PrivateFrameworks \
            System/Library/Fonts \
            System/Library/ColorSync \
            System/Library/Displays \
            System/Library/HIDPlugins \
            System/Library/CoreImage \
            System/Library/Audio \
            System/Library/Security \
            System/Library/Keychains \
            System/Library/LaunchAgents \
            "System/Library/Keyboard Layouts" \
            "System/Library/Input Methods" \
            System/Library/Extensions/AppleMetalOpenGLRenderer.bundle \
            System/Library/Extensions/AppleParavirtGPUMetalIOGPUFamily.bundle \
            System/Library/Extensions/AGXMetalG13X.bundle \
            | adb exec-in "tar -C ${DST}/root -xf -"
        # APFS Data-volume resolver symlink checked by SetupAssistantFramework + .AppleSetupDone + timezone link.
        adb shell "mkdir -p ${DST}/root/.resolve ${DST}/root/private/var/db/timezone && \
            ln -sfn .. ${DST}/root/.resolve/33 && \
            ln -sfn /usr/share/zoneinfo.default ${DST}/root/private/var/db/timezone/zoneinfo && \
            touch ${DST}/root/private/var/db/.AppleSetupDone"
        adb shell "if [ -x ${DST}/macprep ]; then ${DST}/macprep prune-launchd -mode gui ${DST}/root; fi"
        ;;
    full)
        echo "==> Streaming full macOS rootfs -> ${DST}/root ..."
        tar -C "${ROOT_SRC}" -cf - . | adb exec-in "tar -C ${DST}/root -xf -"
        ;;
    ikernel)
        echo "==> Pushed ikernel only to ${DST}/ikernel"
        ;;
    *)
        echo "Usage: macos/scripts/macos-stage.sh [cli|gui|full|ikernel]" >&2
        exit 2
        ;;
esac

echo "==> Done staging (${MODE}) into ${DST}"
