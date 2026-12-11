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

# Phase 3 feature-flag overrides (classic MenuBar, non-debug IconServices, classic wallpaper path)
with open(os.path.join(out, "ff-MenuBar.plist"), "wb") as f:
    plistlib.dump({"MenuBarQFA": {"Enabled": False}}, f, fmt=plistlib.FMT_XML)
with open(os.path.join(out, "ff-IconServices.plist"), "wb") as f:
    plistlib.dump({
        "EnhancedGlass": {"Enabled": False},
        "debug_placeholder_icons": {"Enabled": False},
        "interior_debug_content": {"Enabled": False},
    }, f, fmt=plistlib.FMT_XML)
with open(os.path.join(out, "ff-NeptuneWallpaper.plist"), "wb") as f:
    plistlib.dump({"one": {"Enabled": False}}, f, fmt=plistlib.FMT_XML)

# Force Metal Layer-1 software arrow cursor (avoids uncomposited Layer-2 HW cursor plane)
with open(os.path.join(out, "swcursor.plist"), "wb") as f:
    plistlib.dump({"CAUseSWCursor": True}, f, fmt=plistlib.FMT_BINARY)

# LaunchAgent for 270° CCW GPU landscape rotation (LoginWindow + Aqua) and Aqua Desktop wallpaper
desktop_agent = {
    "Label": "com.darwinkms.desktop",
    "LimitLoadToSessionType": ["LoginWindow", "Aqua"],
    "ProcessType": "Interactive",
    "ProgramArguments": [
        "/usr/bin/ruby",
        "/Library/Application Support/DarwinKMS/desktop-init.rb",
    ],
    "RunAtLoad": True,
    "StandardOutPath": "/dev/null",
    "StandardErrorPath": "/dev/null",
}
with open(os.path.join(out, "com.darwinkms.desktop.plist"), "wb") as f:
    plistlib.dump(desktop_agent, f, fmt=plistlib.FMT_XML)
PY

    cat <<'RUBY' > "${tmpdir}/desktop-init.rb"
#!/usr/bin/ruby
# SPDX-License-Identifier: GPL-3.0-or-later

# Daemon mode: wait for Finder in gui/501 via launchd IPC, then launch Aqua desktop backdrop immediately.
if ARGV.include?("--daemon")
  240.times do
    out = `/bin/launchctl print gui/501/com.apple.Finder 2>/dev/null`
    if out.include?("state = running")
      exec("/bin/launchctl", "asuser", "501", "/usr/bin/ruby",
           "/Library/Application Support/DarwinKMS/desktop-init.rb", "--aqua")
    end
    sleep 0.25
  end
  exit 0
end

require "fiddle"
$stdout.sync = true
$stderr.sync = true

cg = Fiddle.dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
sl = Fiddle.dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight")
main_id_fn = Fiddle::Function.new(cg["CGMainDisplayID"], [], Fiddle::TYPE_INT)
rot_fn = Fiddle::Function.new(sl["SLSSetDisplayRotation"], [Fiddle::TYPE_INT, Fiddle::TYPE_INT], Fiddle::TYPE_INT)
w_fn = Fiddle::Function.new(cg["CGDisplayPixelsWide"], [Fiddle::TYPE_INT], Fiddle::TYPE_SIZE_T)
h_fn = Fiddle::Function.new(cg["CGDisplayPixelsHigh"], [Fiddle::TYPE_INT], Fiddle::TYPE_SIZE_T)

# Wait for WindowServer display to come online, then rotate to 270 deg CCW landscape if portrait
15.times do
  did = main_id_fn.call
  if did != 0
    break if w_fn.call(did) > h_fn.call(did)
    r = rot_fn.call(did, 270)
    break if r == 0
  end
  sleep 0.5
end

# LoginWindow renders DefaultAerial.jpg natively; host Desktop backdrop in Aqua user session.
exit 0 if Process.uid == 0 && !ARGV.include?("--aqua")
# Avoid duplicate backdrop if Stage-2 LaunchAgent also runs later.
if File.exist?("/tmp/darwinkms-backdrop.pid")
  old = File.read("/tmp/darwinkms-backdrop.pid").to_i
  exit 0 if old > 1 && old != Process.pid && (Process.kill(0, old) rescue false)
end
File.write("/tmp/darwinkms-backdrop.pid", Process.pid.to_s) rescue nil

objc = Fiddle.dlopen("/usr/lib/libobjc.A.dylib")
Fiddle.dlopen("/System/Library/Frameworks/Foundation.framework/Foundation")
Fiddle.dlopen("/System/Library/Frameworks/AppKit.framework/AppKit")

get_cls = Fiddle::Function.new(objc["objc_getClass"], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
sel_reg = Fiddle::Function.new(objc["sel_registerName"], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
msg0 = Fiddle::Function.new(objc["objc_msgSend"], [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
msg1 = Fiddle::Function.new(objc["objc_msgSend"], [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
msg1_i = Fiddle::Function.new(objc["objc_msgSend"], [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP, Fiddle::TYPE_LONG], Fiddle::TYPE_VOIDP)
msg_rect_init = Fiddle::Function.new(
  objc["objc_msgSend"],
  [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP,
   Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE,
   Fiddle::TYPE_LONG, Fiddle::TYPE_LONG, Fiddle::TYPE_CHAR],
  Fiddle::TYPE_VOIDP
)
msg_rect_only = Fiddle::Function.new(
  objc["objc_msgSend"],
  [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP,
   Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE, Fiddle::TYPE_DOUBLE],
  Fiddle::TYPE_VOIDP
)

nsstr = ->(s) { msg1.call(get_cls.call("NSString"), sel_reg.call("stringWithUTF8String:"), s) }

app = msg0.call(get_cls.call("NSApplication"), sel_reg.call("sharedApplication"))
# NSApplicationActivationPolicyProhibited = 2 (no Dock icon, no MenuBar takeover)
msg1_i.call(app, sel_reg.call("setActivationPolicy:"), 2)

did = main_id_fn.call
pw = w_fn.call(did).to_f
ph = h_fn.call(did).to_f
pw = 1170.0 if pw < 100.0
ph = 540.0 if ph < 100.0

win = msg_rect_init.call(
  msg0.call(get_cls.call("NSWindow"), sel_reg.call("alloc")),
  sel_reg.call("initWithContentRect:styleMask:backing:defer:"),
  0.0, 0.0, pw, ph,
  0, # NSWindowStyleMaskBorderless
  2, # NSBackingStoreBuffered
  0
)
# Layer -2147483610: above WallpaperAgent/WindowManager fallback (-2147483623/-2147483624), below Finder desktop icons (-2147483603)
msg1_i.call(win, sel_reg.call("setLevel:"), -2147483610)
msg1_i.call(win, sel_reg.call("setIgnoresMouseEvents:"), 1)
# CanJoinAllSpaces (1) | Stationary (16) | IgnoresCycle (64) = 81
msg1_i.call(win, sel_reg.call("setCollectionBehavior:"), 81)
msg1_i.call(win, sel_reg.call("setHasShadow:"), 0)

img_path = File.exist?("/Library/Application Support/DarwinKMS/wallpaper.jpg") ? "/Library/Application Support/DarwinKMS/wallpaper.jpg" : "/System/Library/Wallpapers/.default/DefaultAerial.jpg"
img = msg1.call(
  msg0.call(get_cls.call("NSImage"), sel_reg.call("alloc")),
  sel_reg.call("initWithContentsOfFile:"),
  nsstr.call(img_path)
)
img_h = img_path.end_with?("wallpaper.jpg") ? ph : (pw * 9.0 / 16.0)
img_y = (ph - img_h) / 2.0
root_v = msg_rect_only.call(
  msg0.call(get_cls.call("NSView"), sel_reg.call("alloc")),
  sel_reg.call("initWithFrame:"),
  0.0, 0.0, pw, ph
)
iv = msg_rect_only.call(
  msg0.call(get_cls.call("NSImageView"), sel_reg.call("alloc")),
  sel_reg.call("initWithFrame:"),
  0.0, img_y, pw, img_h
)
msg1_i.call(iv, sel_reg.call("setImageScaling:"), 1)
msg1.call(iv, sel_reg.call("setImage:"), img)
msg1.call(root_v, sel_reg.call("addSubview:"), iv)
msg1.call(win, sel_reg.call("setContentView:"), root_v)
msg1.call(win, sel_reg.call("orderFrontRegardless"), nil)
msg0.call(app, sel_reg.call("run"))
RUBY

    echo "==> Provisioning local macOS user 'darwin' (UID 501, password 'darwin'), Desktop seeds, and Phase 3 display/FeatureFlag config..."
    adb_cmd shell "su -c '
        mkdir -p ${DST}/root/private/var/db/dslocal/nodes/Default/users \
                 ${DST}/root/Users/darwin/Desktop \
                 ${DST}/root/Users/darwin/Documents \
                 ${DST}/root/Users/darwin/Downloads \
                 ${DST}/root/Users/darwin/Library/Preferences \
                 ${DST}/root/Library/Keychains \
                 ${DST}/root/Library/Preferences/FeatureFlags/Domain \
                 ${DST}/root/private/var/empty/Library/Preferences \
                 \"${DST}/root/Library/Application Support/DarwinKMS\" \
                 ${DST}/root/System/Library/LaunchAgents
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
    adb_cmd push "${tmpdir}/ff-MenuBar.plist" "${DST}/root/Library/Preferences/FeatureFlags/Domain/MenuBar.plist" >/dev/null
    adb_cmd push "${tmpdir}/ff-IconServices.plist" "${DST}/root/Library/Preferences/FeatureFlags/Domain/IconServices.plist" >/dev/null
    adb_cmd push "${tmpdir}/ff-NeptuneWallpaper.plist" "${DST}/root/Library/Preferences/FeatureFlags/Domain/NeptuneWallpaper.plist" >/dev/null
    adb_cmd push "${tmpdir}/swcursor.plist" "${DST}/root/Library/Preferences/.GlobalPreferences.plist" >/dev/null
    adb_cmd push "${tmpdir}/swcursor.plist" "${DST}/root/private/var/empty/Library/Preferences/.GlobalPreferences.plist" >/dev/null
    adb_cmd push "${tmpdir}/swcursor.plist" "${DST}/root/Library/Preferences/com.apple.windowserver.plist" >/dev/null
    adb_cmd push "${tmpdir}/desktop-init.rb" "${DST}/root/Library/Application Support/DarwinKMS/desktop-init.rb" >/dev/null
    # Pre-scale 6016x3384 DefaultAerial.jpg -> 2340x1080 aspect-fill JPEG (~250 KB) for instant Aqua wallpaper load
    if [ -f "${ROOT_SRC}/System/Library/Wallpapers/.default/DefaultAerial.jpg" ]; then
        python3 - "${ROOT_SRC}/System/Library/Wallpapers/.default/DefaultAerial.jpg" "${tmpdir}/wallpaper.jpg" <<'PY' 2>/dev/null || true
import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert("RGB")
tw, th = 2340, 1080
scale = max(tw / im.width, th / im.height)
nw, nh = int(round(im.width * scale)), int(round(im.height * scale))
im = im.resize((nw, nh), Image.Resampling.LANCZOS)
x0, y0 = (nw - tw) // 2, (nh - th) // 2
im.crop((x0, y0, x0 + tw, y0 + th)).save(sys.argv[2], quality=90, optimize=True)
PY
        [ -f "${tmpdir}/wallpaper.jpg" ] && adb_cmd push "${tmpdir}/wallpaper.jpg" "${DST}/root/Library/Application Support/DarwinKMS/wallpaper.jpg" >/dev/null
    fi
    # Stage Internal.icns as .VolumeIcon.icns so Finder renders the Macintosh HD disk icon without kextd
    if [ -f "${ROOT_SRC}/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Internal.icns" ]; then
        adb_cmd push "${ROOT_SRC}/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Internal.icns" \
            "${DST}/root/System/Volumes/Data/.VolumeIcon.icns" >/dev/null
        adb_cmd shell "su -c 'cp \"${DST}/root/System/Volumes/Data/.VolumeIcon.icns\" \"${DST}/root/.VolumeIcon.icns\" && chmod 644 \"${DST}/root/System/Volumes/Data/.VolumeIcon.icns\" \"${DST}/root/.VolumeIcon.icns\"'"
    fi
    adb_cmd push "${tmpdir}/com.darwinkms.desktop.plist" "${DST}/root/System/Library/LaunchAgents/com.darwinkms.desktop.plist" >/dev/null
    # Ensure WindowServer disables Layer-2 SCL HW cursor via EnvironmentVariables
    if adb_cmd pull "${DST}/root/System/Library/LaunchDaemons/com.apple.WindowServer.plist" "${tmpdir}/ws.plist" >/dev/null 2>&1; then
        python3 - "${tmpdir}/ws.plist" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, "rb") as f:
    d = plistlib.load(f)
env = d.setdefault("EnvironmentVariables", {})
env["CA_DISABLE_SCL_CURSOR"] = "1"
with open(p, "wb") as f:
    plistlib.dump(d, f, fmt=plistlib.FMT_XML)
PY
        adb_cmd push "${tmpdir}/ws.plist" "${DST}/root/System/Library/LaunchDaemons/com.apple.WindowServer.plist" >/dev/null
    fi
    adb_cmd shell "su -c '
        chown 0:0 ${DST}/root/private/var/db/dslocal/nodes/Default/users/darwin.plist \
                  ${DST}/root/System/Library/LaunchAgents/com.darwinkms.desktop.plist \
                  ${DST}/root/System/Library/LaunchDaemons/com.apple.WindowServer.plist
        chmod 600 ${DST}/root/private/var/db/dslocal/nodes/Default/users/darwin.plist
        chmod 644 ${DST}/root/System/Library/LaunchAgents/com.darwinkms.desktop.plist \
                  ${DST}/root/System/Library/LaunchDaemons/com.apple.WindowServer.plist \
                  ${DST}/root/Library/Preferences/FeatureFlags/Domain/*.plist \
                  ${DST}/root/Library/Preferences/.GlobalPreferences.plist \
                  ${DST}/root/private/var/empty/Library/Preferences/.GlobalPreferences.plist \
                  ${DST}/root/Library/Preferences/com.apple.windowserver.plist
        chmod 755 \"${DST}/root/Library/Application Support/DarwinKMS/desktop-init.rb\"
        chown -R 501:20 ${DST}/root/Users/darwin
        chmod 600 ${DST}/root/Users/darwin/Library/Preferences/com.apple.dock.plist
        chmod 644 ${DST}/root/Users/darwin/Library/Preferences/loginwindow.plist \
                  ${DST}/root/Users/darwin/Library/Preferences/com.apple.loginwindow.plist \
                  ${DST}/root/Users/darwin/Library/Preferences/com.apple.SetupAssistant.plist
    '"
}

if [ "${MODE}" != "ikernel" ] && [ "${MODE}" != "user" ] && [ "${MODE}" != "gpu" ] && \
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
            "System/Library/Wallpapers/.default/DefaultAerial.jpg" \
            "System/Applications/Utilities/Terminal.app" \
            "System/Applications/TextEdit.app" \
            "System/Applications/Calculator.app" \
            "System/Applications/Utilities/Activity Monitor.app" \
            "System/Applications/System Settings.app" \
            System/Volumes/Preboot/Cryptexes/OS/System/Library/CoreServices \
            System/Volumes/Preboot/Cryptexes/OS/System/Library/Frameworks \
            System/Volumes/Preboot/Cryptexes/OS/System/Library/PrivateFrameworks \
            System/Library/CoreServices \
            System/Library/Frameworks \
            System/Library/PrivateFrameworks \
            System/Library/LifecyclePolicy \
            System/Library/RunningBoard \
            System/Library/FeatureFlags \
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
        # Stage guest Metal bundle (reims-graphics.bundle) and updated IORegistry if prepared on host.
        if [ -d "${REPO_ROOT}/work/macos/reims-graphics.bundle" ]; then
            tar -C "${REPO_ROOT}/work/macos" -cf - reims-graphics.bundle \
                | adb_cmd exec-in "tar -C ${DST}/root/System/Library/Extensions -xf -"
        fi
        if [ -f "${REPO_ROOT}/work/macos/registry-j313ap.bin" ]; then
            adb_cmd push "${REPO_ROOT}/work/macos/registry-j313ap.bin" \
                "${DST}/root/System/Library/Caches/idroid/registry.bin" >/dev/null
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
    gpu)
        if [ ! -x "${REPO_ROOT}/build/gpu/host/bin/gpu-host" ]; then
            echo "ERROR: built gpu-host not found at ${REPO_ROOT}/build/gpu/host/bin/gpu-host (run scripts/build-gpu.sh lib host)" >&2
            exit 1
        fi
        echo "==> Staging isolated macOS gpu-host stack -> ${DST}/gpu (leaving /data/local/tmp/idroid-gpu untouched)..."
        adb_cmd shell "mkdir -p ${DST}/gpu/bin ${DST}/gpu/lib ${DST}/gpu/tmp ${DST}/gpu/turnip"
        adb_cmd push "${REPO_ROOT}/build/gpu/host/bin/gpu-host" "${DST}/gpu/bin/gpu-host" >/dev/null
        adb_cmd push "${REPO_ROOT}/build/gpu/host/bin/reims-vgpu-compile" "${DST}/gpu/bin/reims-vgpu-compile" >/dev/null
        adb_cmd push "${REPO_ROOT}/build/gpu/host/lib/libreims_vgpu.so" "${DST}/gpu/lib/libreims_vgpu.so" >/dev/null
        adb_cmd shell "chmod 755 ${DST}/gpu/bin/gpu-host ${DST}/gpu/bin/reims-vgpu-compile ${DST}/gpu/lib/libreims_vgpu.so && \
            if [ ! -f ${DST}/gpu/turnip/libvulkan_freedreno.so ] && [ -d /data/local/tmp/idroid-gpu/turnip ]; then \
                cp -a /data/local/tmp/idroid-gpu/turnip/* ${DST}/gpu/turnip/; \
            fi"
        ;;
    ikernel)
        echo "==> Pushed ikernel only to ${DST}/ikernel"
        ;;
    *)
        echo "Usage: macos/scripts/macos-stage.sh [cli|gui|user|gpu|full|ikernel]" >&2
        exit 2
        ;;
esac

echo "==> Done staging (${MODE}) into ${DST}"
