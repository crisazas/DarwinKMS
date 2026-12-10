# DarwinKMS — macOS ARM64 Track

<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

Dedicated workspace for the **macOS ARM64** (`27.2.1`, build `26B131`) track inside [`DarwinKMS`](https://github.com/crisazas/DarwinKMS), verified on **Samsung Galaxy S25** (`SM-S931B`, Snapdragon 8 Elite / SM8750 / Adreno 830, `1080x2340@120 Hz` LTPO OLED, Android 15 / One UI, GKI 6.6.127, locked bootloader + temporary `dfroot`).

## Architecture (2-Layer Design)

1. **Layer 2 (`oneos/` — reused unchanged):**
   - `oneos-ios-drm` — direct atomic DRM/KMS scanout on `/dev/dri/card0` (`1080x2340@120 Hz`, zero-copy linear PRIME buffers via `@idroid-display`, native C `/dev/watchdog` feeder, `Vol+ + Vol-` 1.5 s emergency return to One UI).
   - `oneos-turnip-exec` + `gpu-host` (`@macos-gpu`) — private mount-namespace Mesa Turnip KGSL Vulkan driver for Adreno 830 (`reims-vgpu` Metal-to-Vulkan translation; One UI's `/vendor/lib64/hw/vulkan.adreno.so` is never modified).
   - `oneos-ios-audio` — Qualcomm PAL speaker audio bridge.
2. **Layer 1 (`kernel/` — `ikernel`):**
   - Minimal, strictly Darwin-generic diff against upstream `tiann/iDroid` (zero Android/sysfs logic in `ikernel`).
   - Key macOS-enabling Darwin primitives: `kern.hostid` sysctl, `Quarantine` `ENOATTR` semantics, `Sandbox` extension issue/consume (`__mac_syscall("Sandbox", 5/6)`), length-safe `F_GETPATH` copy, lock-free `fsgetpath`/`fsgetpath_ext` inode cache, desktop `IOHIDEventService` keyboard (`IDKY`) and touch-as-trackpad pointer (`IDTC`) routing.

## Repository Layout

```text
DarwinKMS/
├── kernel/, gpu/, guest/   # Upstream tiann/iDroid (minimal Darwin-generic diff)
├── oneos/                  # Shared Layer 2 DRM/KMS, Turnip KGSL & audio daemons (untouched)
├── macos/
│   ├── tools/macprep/      # macOS IPSW extractor, dyld_shared_cache patcher, IORegistry builder, launchd.plist pruner
│   └── scripts/
│       ├── build-macprep.sh    # Build macprep (host + android-arm64)
│       ├── macos-stage.sh      # Stage CLI/GUI rootfs, core apps, and local 'darwin' user onto /data/local/tmp/macos
│       ├── macos-boot-cli.sh   # Phase 1 headless launchd + CLI boot test
│       ├── macos-run.sh        # Run a single macOS ARM64 binary directly under ikernel
│       └── macos-switch.sh     # Live DRM/KMS display takeover on S25 with clean One UI recovery
└── CREDITS.md              # Upstream and MIT acknowledgments
```

## Verified Milestones

### Phase 0 & Phase 1 — Image Prep, `launchd`, and CLI
- Extracted macOS `27.2.1` (`26B131`) IPSW (`UniversalMac_27.2.1_26B131_Restore.ipsw`) with `macprep`, patched `dyld_shared_cache_arm64e`, built Mac `j313ap` IORegistry (`registry.bin`), and pruned `launchd.plist`.
- Booted full `/sbin/launchd` + core system daemons (`logd`, `notifyd`, `cfprefsd`, `opendirectoryd`, `securityd`, `runningboardd`, `diskarbitrationd`, `configd`) and native ARM64 CLI (`/bin/zsh`, `/usr/bin/sw_vers`, `/usr/bin/uname`).

### Phase 2 — Native `WindowServer`, Login Screen, Desktop Session, HID & Live DRM/KMS
- **GPU & Login Screen:** `WindowServer` renders macOS `27.2.1` Liquid Glass Login Screen natively at `1080x2340` on Adreno 830 via Turnip KGSL (`reims-vgpu`).
- **HID & Authentication:** `IDKY` keyboard input and `IDTC` touch-as-trackpad pointer (relative movement + tap-to-click) work end-to-end through `hidd` → `WindowServer`; `authd` + `opendirectoryd` authenticate the local `darwin` (`UID 501`) account (`darwin` / `darwin`).
- **Post-Login Desktop Session (`gui/501`):** `loginwindow` transitions into the per-user `launchd` session and runs `WindowManager`, `Dock`, `Finder`, `ControlCenter`, `SystemUIServer`, `WallpaperAgent`, `Spotlight`, `NotificationCenter`, `iconservicesd`/`iconservicesagent`, and `secinitd` with zero `invalid container extension`, `Quarantine`, or `F_GETPATH` crashes.
- **Live DRM/KMS Takeover on S25:** `macos/scripts/macos-switch.sh` pauses SurfaceFlinger + `vendor.qti.hardware.display.composer`, attaches `oneos-ios-drm` to `/dev/dri/card0` (`1080x2340@120 Hz`, zero-copy linear PRIME atomic+fence_wait via `@idroid-display`), scans out live macOS frames directly to the S25 OLED, and restores One UI cleanly with zero stranded processes.

## Default Credentials & Controls

- **Local macOS user:** `darwin` (UID `501`, GID `20`)
- **Password:** `darwin`
- **Return to One UI from device (works even if USB is unplugged):** hold **Vol+ + Vol- for 1.5 s** (or `Ctrl+C` in the host terminal).

## Reproduction Steps

1. **Build `ikernel` (Android ARM64) and `macprep`:**
   ```bash
   cmake --build build/android --target ikernel -j$(nproc)
   ./macos/scripts/build-macprep.sh
   ```
2. **Stage Phase 1 (CLI) and Phase 2 (GUI + local `darwin` user) onto `/data/local/tmp/macos`:**
   ```bash
   ./macos/scripts/macos-stage.sh cli
   ./macos/scripts/macos-stage.sh gui
   # Or re-provision only the 'darwin' account & Desktop preference seeds:
   ./macos/scripts/macos-stage.sh user
   ```
3. **Switch the Galaxy S25 display live to macOS ARM64:**
   ```bash
   ./macos/scripts/macos-switch.sh --full    # recommended: 0% Android UI, C /dev/watchdog, thermal guard
   # or for quick display testing without stopping zygote:
   ./macos/scripts/macos-switch.sh --fast
   ```

## Safety Rules (Non-Negotiable)

- **Never** modify `persist.sys.disable_rescue` (Android Rescue Party stays intact).
- **Never** write persistently to `/system`, `/vendor`, or `/data/local/tmp/idroid` (everything lives under `/data/local/tmp/macos`).
- Always preserve the native C `/dev/watchdog` feeder (`oneos-ios-drm --watchdog`), S25 `battery/lrp` thermal guard, and `Vol+ + Vol- (1.5 s)` One UI escape.

## Known Phase 3 Polish Items

- **Wallpaper & ExtensionKit (`pkd`):** `/usr/libexec/pkd` requires `PlugInKitDaemon.framework` (absent from the OS `dyld_shared_cache_arm64e`), so live `ExtensionKit` wallpaper plugins (`NeptuneOneWallpaper.appex`) and HEIC dynamic desktop wallpapers are deferred to Phase 3 (Login Screen uses the native macOS blue gradient fallback).
- **MenuBar & Multi-Component Bookmarks:** `Dock` app icon resolution (`NSURL` bookmark parent-chain walking across processes) and top `MenuBar` rendering are tracked for Phase 3.
- **Hardware Cursor Surface:** `WindowServer` currently falls back from hardware cursor textures (`26x26 bpr:128` linear alignment check in Metal) to software cursor rendering.
