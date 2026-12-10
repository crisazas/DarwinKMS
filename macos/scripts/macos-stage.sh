#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Stage macOS 27.2.1 rootfs (cli subset, gui Desktop subset, user provisioning, full, or ikernel)
# onto /data/local/tmp/macos on the Samsung Galaxy S25.
# Uses tar streaming over adb to preserve every symlink and executable permission bit.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ROOT_SRC="${MACOS_ROOT_SRC:-${REPO_ROOT}/work/macos/root}"
DST="/data/local/tmp/macos"
MODE="${1:-cli}"
ADB_ARGS=()
[ -n "${ANDROID_SERIAL:-}" ] && ADB_ARGS=(-s "${ANDROID_SERIAL}")

adb_cmd() {
    adb "${ADB_ARGS[@]}" "$@"
}

# Provision the local macOS desktop user `darwin` (UID 501, GID 20, password `darwin`)
# along with OpenDirectory ShadowHashData, System.keychain, and first-login preference seeds.
provision_darwin_user() {
    local tmpdir
    tmpdir="$(mktemp -d)"
    trap 'rm -rf "${tmpdir}"' RETURN

    python3 - "${tmpdir}" <<'PY'
import hashlib, os, plistlib, sys

out = sys.argv[1]
salt = hashlib.sha256(b"darwinkms-macos-darwin-501").digest()
iterations = 40000
entropy = hashlib.pbkdf2_hmac("sha512", b"darwin", salt, iterations, dklen=128)
shadow = plistlib.dumps({
    "SALTED-SHA512-PBKDF2": {
        "entropy": entropy,
        "iterations": iterations,
        "salt": salt,
    }
}, fmt=plistlib.FMT_BINARY)

account_policy = (
    b'<?xml version="1.0" encoding="UTF-8"?>\n'
    b'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
    b'"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
    b'<plist version="1.0">\n<dict>\n'
    b'\t<key>failedLoginCount</key>\n\t<integer>0</integer>\n'
    b'\t<key>failedLoginTimestamp</key>\n\t<integer>0</integer>\n'
    b'</dict>\n</plist>\n'
)

user_rec = {
    "name": ["darwin"],
    "realname": ["Darwin"],
    "uid": ["501"],
    "gid": ["20"],
    "home": ["/Users/darwin"],
    "shell": ["/bin/zsh"],
    "passwd": ["********"],
    "generateduid": ["DAC00501-0000-4000-8000-000000000501"],
    "record_daemon_version": ["10070000"],
    "authentication_authority": [
        ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2,SRP-RFC5054-4096-SHA512-PBKDF2>"
    ],
    "ShadowHashData": [shadow],
    "accountPolicyData": [account_policy],
}
with open(os.path.join(out, "darwin.plist"), "wb") as f:
    plistlib.dump(user_rec, f, fmt=plistlib.FMT_BINARY)

lw = {
    "SystemVersionStampAsNumber": 453116160,
    "BuildVersionStampAsNumber": 54595680,
    "SystemVersionStampAsString": "27.2.1",
    "BuildVersionStampAsString": "26B131",
    "MiniBuddyLaunchedForBuild": "26B131",
}
with open(os.path.join(out, "loginwindow.plist"), "wb") as f:
    plistlib.dump(lw, f, fmt=plistlib.FMT_BINARY)

sa = {
    "DidSeeAccessibility": True,
    "DidSeeActivationLock": True,
    "DidSeeAppearanceSetup": True,
    "DidSeeApplePaySetup": True,
    "DidSeeCloudSetup": True,
    "DidSeeIntelligence": True,
    "DidSeePrivacy": True,
    "DidSeeScreenTime": True,
    "DidSeeSiriSetup": True,
    "DidSeeTouchIDSetup": True,
    "LastSeenBuddyBuildVersion": "26B131",
    "LastSeenCloudProductVersion": "27.2.1",
    "RunNonInteractive": True,
}
with open(os.path.join(out, "com.apple.SetupAssistant.plist"), "wb") as f:
    plistlib.dump(sa, f, fmt=plistlib.FMT_BINARY)

dock = {
    "version": 1,
    "mod-count": 2,
    "loc": "en_US:US",
    "region": "US",
    "tilesize": 64,
    "show-recents": False,
    "persistent-apps": [
        {
            "GUID": 1000 + i,
            "tile-type": "file-tile",
            "tile-data": {
                "file-label": label,
                "file-type": 41,
                "file-data": {"_CFURLString": url, "_CFURLStringType": 15},
            },
        }
        for i, (label, url) in enumerate([
            ("Terminal", "file:///System/Applications/Utilities/Terminal.app"),
            ("TextEdit", "file:///System/Applications/TextEdit.app"),
            ("Calculator", "file:///System/Applications/Calculator.app"),
            ("Activity Monitor", "file:///System/Applications/Utilities/Activity%20Monitor.app"),
            ("System Settings", "file:///System/Applications/System%20Settings.app"),
        ])
    ],
    "persistent-others": [],
}
with open(os.path.join(out, "com.apple.dock.plist"), "wb") as f:
    plistlib.dump(dock, f, fmt=plistlib.FMT_BINARY)
PY

    echo "==> Provisioning local macOS user 'darwin' (UID 501, password 'darwin') and Desktop seeds..."
    adb_cmd shell "su -c '
        mkdir -p ${DST}/root/private/var/db/dslocal/nodes/Default/users \
                 ${DST}/root/Users/darwin/Desktop \
                 ${DST}/root/Users/darwin/Documents \
                 ${DST}/root/Users/darwin/Downloads \
                 ${DST}/root/Users/darwin/Library/Preferences \
                 ${DST}/root/Library/Keychains
        grep -q \"^darwin:\" ${DST}/root/private/etc/passwd 2>/dev/null || \
            echo \"darwin:*:501:20:Darwin:/Users/darwin:/bin/zsh\" >> ${DST}/root/private/etc/passwd
        if [ ! -f ${DST}/root/Library/Keychains/System.keychain ] && \
           [ -f ${DST}/root/System/Library/Keychains/SystemRootCertificates.keychain ]; then
            cp ${DST}/root/System/Library/Keychains/SystemRootCertificates.keychain \
               ${DST}/root/Library/Keychains/System.keychain
            chmod 644 ${DST}/root/Library/Keychains/System.keychain
        fi
        chmod 755 ${DST}/root/Library/Keychains
        chmod 1777 ${DST}/root/private/tmp ${DST}/root/private/var/tmp
    '"
    adb_cmd push "${tmpdir}/darwin.plist" "${DST}/root/private/var/db/dslocal/nodes/Default/users/darwin.plist" >/dev/null
    adb_cmd push "${tmpdir}/loginwindow.plist" "${DST}/root/Users/darwin/Library/Preferences/loginwindow.plist" >/dev/null
    adb_cmd push "${tmpdir}/loginwindow.plist" "${DST}/root/Users/darwin/Library/Preferences/com.apple.loginwindow.plist" >/dev/null
    adb_cmd push "${tmpdir}/com.apple.SetupAssistant.plist" "${DST}/root/Users/darwin/Library/Preferences/com.apple.SetupAssistant.plist" >/dev/null
    adb_cmd push "${tmpdir}/com.apple.dock.plist" "${DST}/root/Users/darwin/Library/Preferences/com.apple.dock.plist" >/dev/null
    adb_cmd shell "su -c '
        chown 0:0 ${DST}/root/private/var/db/dslocal/nodes/Default/users/darwin.plist
        chmod 600 ${DST}/root/private/var/db/dslocal/nodes/Default/users/darwin.plist
        chown -R 501:20 ${DST}/root/Users/darwin
        chmod 600 ${DST}/root/Users/darwin/Library/Preferences/com.apple.dock.plist
        chmod 644 ${DST}/root/Users/darwin/Library/Preferences/loginwindow.plist \
                  ${DST}/root/Users/darwin/Library/Preferences/com.apple.loginwindow.plist \
                  ${DST}/root/Users/darwin/Library/Preferences/com.apple.SetupAssistant.plist
    '"
}

if [ "${MODE}" != "ikernel" ] && [ "${MODE}" != "user" ] && \
   [ ! -d "${ROOT_SRC}/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld" ]; then
    echo "ERROR: prepared macOS rootfs not found at ${ROOT_SRC}" >&2
    exit 1
fi

adb_cmd shell "mkdir -p ${DST}/root ${DST}/scratch"
if [ -f "${REPO_ROOT}/build/android/ikernel" ]; then
    adb_cmd push "${REPO_ROOT}/build/android/ikernel" "${DST}/ikernel" >/dev/null
    adb_cmd shell "chmod 755 ${DST}/ikernel"
fi
if [ -f "${REPO_ROOT}/build/android/macprep" ]; then
    adb_cmd push "${REPO_ROOT}/build/android/macprep" "${DST}/macprep" >/dev/null
    adb_cmd shell "chmod 755 ${DST}/macprep"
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
            | adb_cmd exec-in "tar -C ${DST}/root -xf -"
        adb_cmd shell "mkdir -p ${DST}/disks ${DST}/scratch && if [ ! -f ${DST}/disks/disk0s1 ]; then truncate -s 128G ${DST}/disks/disk0s1 && ${DST}/ikernel --root ${DST}/root --scratch ${DST}/scratch --panel-port 0 /sbin/newfs_apfs -C -v 'Macintosh HD' /dev/disk0s1; fi"
        adb_cmd shell "if [ -x ${DST}/macprep ]; then ${DST}/macprep prune-launchd -mode cli ${DST}/root; fi"
        ;;
    gui)
        echo "==> Streaming macOS Fase 2 GUI frameworks/CoreServices/Fonts/HIDPlugins/ICU/Apps (~10.0 GiB) -> ${DST}/root ..."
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
            "System/Applications/Utilities/Terminal.app" \
            "System/Applications/TextEdit.app" \
            "System/Applications/Calculator.app" \
            "System/Applications/Utilities/Activity Monitor.app" \
            "System/Applications/System Settings.app" \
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
            | adb_cmd exec-in "tar -C ${DST}/root -xf -"
        # Stage guest Metal bundle (reims-graphics.bundle) if prepared on host.
        if [ -d "${REPO_ROOT}/work/macos/reims-graphics.bundle" ]; then
            tar -C "${REPO_ROOT}/work/macos" -cf - reims-graphics.bundle \
                | adb_cmd exec-in "tar -C ${DST}/root/System/Library/Extensions -xf -"
        fi
        # APFS Data-volume resolver symlink checked by SetupAssistantFramework + .AppleSetupDone + timezone link.
        adb_cmd shell "su -c '
            mkdir -p ${DST}/root/.resolve ${DST}/root/private/var/db/timezone
            ln -sfn .. ${DST}/root/.resolve/33
            ln -sfn /usr/share/zoneinfo.default ${DST}/root/private/var/db/timezone/zoneinfo
            touch ${DST}/root/private/var/db/.AppleSetupDone
            if [ -x ${DST}/macprep ]; then ${DST}/macprep prune-launchd -mode gui ${DST}/root; fi
            chmod 644 ${DST}/root/System/Library/xpc/launchd.plist
            chown 0:0 ${DST}/root/System/Library/xpc/launchd.plist
        '"
        provision_darwin_user
        ;;
    user)
        provision_darwin_user
        ;;
    full)
        echo "==> Streaming full macOS rootfs -> ${DST}/root ..."
        tar -C "${ROOT_SRC}" -cf - . | adb_cmd exec-in "tar -C ${DST}/root -xf -"
        ;;
    ikernel)
        echo "==> Pushed ikernel only to ${DST}/ikernel"
        ;;
    *)
        echo "Usage: macos/scripts/macos-stage.sh [cli|gui|user|full|ikernel]" >&2
        exit 2
        ;;
esac

echo "==> Done staging (${MODE}) into ${DST}"
