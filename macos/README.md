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
   - Key macOS-enabling Darwin primitives: `kern.hostid` sysctl, `Quarantine` `ENOATTR` semantics, `Sandbox` extension issue/consume (`__mac_syscall("Sandbox", 5/6)`), length-safe `F_GETPATH` copy, lock-free `fsgetpath`/`fsgetpath_ext` inode cache, XNU `getattrlist` volume-attribute ABI ordering + real parent-inode resolution, Darwin PTY ioctls (`TIOCGETA`..`TIOCSPGRP`), and desktop `IOHIDEventService` keyboard (`IDKY`) + rotatable touch-as-trackpad pointer (`IDTC`, `--touch-rotate 0|90|180|270`).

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

### Phase 3 — Landscape GPU Rotation, SW Arrow Cursor, Top MenuBar, LaunchServices, Real Apps & Wallpaper
- **Landscape Orientation (`270°` CCW = `2340x1080` / `1170x540 @2x` Retina):** `SLSSetDisplayRotation(CGMainDisplayID(), 270)` rotates `WindowServer` directly on the Adreno 830 GPU via `reims-graphics`'s `RgfxRotatedSurface` into the `1080x2340` physical `AHardwareBuffer` (zero changes to `oneos-ios-drm`), paired with `ikernel --touch-rotate 270` for matching landscape trackpad movement.
- **Native Metal Software Arrow Cursor on Layer 1:** Advertising `IOMFBNumLayers = {MaxNumLayers: 1, FullFrameRequired: true}` in `macprep` (`registry.go`) + `CAUseSWCursor = true` + `CA_DISABLE_SCL_CURSOR = 1` composites the native macOS arrow cursor directly into the Layer 1 swapchain (zero-copy PRIME compatible).
- **Top macOS MenuBar & Desktop Wallpaper:** Disabling `MenuBar/MenuBarQFA` via `/Library/Preferences/FeatureFlags/Domain/MenuBar.plist` restores the classic top MenuBar (` Finder/Terminal File Edit View Window Help`). Both the Login Screen and Aqua Desktop display `DefaultAerial.jpg` (Golden Gate sunset) in landscape.
- **LaunchServices (`lsd`), RunningBoard & Real macOS GUI Apps:** Fixed XNU `getattrlist` volume-attribute ABI packing (`kVolOrder[]`), real `parent_ino` lookup, unified writable `"Macintosh HD"` mount (eliminating Finder's home-folder alert), and Darwin PTY ioctls (`TIOCGETA`..`TIOCSPGRP`). `lsd` indexes 174 bundles & 209 plugins with zero crashes, and `/usr/bin/open` launches real macOS apps (`Calculator.app`, `Terminal.app`, etc.) via `runningboardd`.
- **Live `--full` Mode Verified on S25:** Verified up to **57.5 fps** zero-copy linear PRIME (`1080x2340@120 Hz` OLED, `0% Android UI`, native C `/dev/watchdog`, S25 thermal guard) with clean `Vol+ + Vol-` One UI recovery.

## Default Credentials & Controls

- **Local macOS user:** `darwin` (UID `501`, GID `20`)
- **Password:** `darwin`
- **Orientation & Trackpad:** Landscape `270°` CCW (camera left, USB-C right); slide to move cursor, tap to click (`--touch-rotate 0|90|180|270` on `macos-switch.sh`).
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

## Open Items / Help Wanted

Contributions welcome! The biggest remaining polish items are:

- **Dock `.app` Bundle Icons (`IconServices` / `Dock`):** Finder's `Macintosh HD` icon and Dock's Trash render in full color, while `.app` tiles in the Dock still draw dashed rounded-square placeholders even with `IconServices/debug_placeholder_icons = false`.
- **Sandboxed `.appex` / `.xpc` Extensions (`secinitd`):** App extensions such as `WallpaperImageExtension.appex` and `WindowManagerControlsExtension.appex` currently abort in `libsystem_secinit.dylib` with `AppSandboxUtilRealPathForPath(mainExecutableBundlePath) failed` (fixing `secinitd` path resolution will unlock native `ExtensionKit` wallpapers and widgets).
- **Interactive Shell inside `Terminal.app`:** PTY ioctls (`forkpty`) succeed and `Terminal.app` opens cleanly, while `/usr/bin/login -fp darwin` session handoff to `/bin/zsh` still needs polish.
- **Hardware Input & Audio:** External USB/Bluetooth keyboard & mouse passthrough and CoreAudio → `oneos-ios-audio` (Qualcomm PAL) routing.
