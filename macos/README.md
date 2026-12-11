# DarwinKMS — macOS ARM64 Track

<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

Documentation for the experimental **macOS ARM64** (`27.2.1`, build `26B131`, `MacBookAir10,1`) userspace target in [`DarwinKMS`](https://github.com/crisazas/DarwinKMS), verified on **Samsung Galaxy S25** (`SM-S931B`, Snapdragon 8 Elite / SM8750 / Adreno 830, `1080x2340@120 Hz` LTPO OLED, Android 17 / One UI, Android 15 GKI 6.6.127 kernel, locked bootloader).

> **Scope & honesty:** This runs macOS ARM64 **userspace** binaries over `ikernel` (a clean-room XNU syscall/Mach/IOKit layer, with no CPU emulation or hypervisor). It is an experimental proof-of-concept, not a daily-driver desktop OS. **No Apple firmware or binaries are included in this repository.**

## Two Ways to Run macOS in DarwinKMS

### 1. Unrooted App Mode (`app/`, `tools/fwprep/`, `kernel/`) — *Recommended*
- Runs inside the ordinary unprivileged Android app — **no root and no Turnip required**.
- Uses the stock Adreno 830 Vulkan driver via `gpu-host` (`reims-vgpu` + `metal2vulkan`, universal `arm64e`/`arm64` `reims-graphics.bundle`).
- Unified firmware preparation lives in `tools/fwprep` (`fwprep data -root DIR` auto-detects macOS roots):
  - Keeps `System Integrity Protection is engaged.` (`B_csrctl` reports SIP active).
  - Enforces macOS SSV (`EROFS` on System writes, `EXDEV` on cross-volume hard links from sealed System, `0444`/`0555` host permissions on sealed backing files, SSV policy fixed once at boot from host-selected `identity`).
  - Preserves original Mac firmware fuse properties and verbatim `com.apple.mobileactivationd` launch policy.
  - Installs zero iDroid jobs under `/System`; desktop backdrop helper runs strictly from Data-volume Aqua LaunchAgent `/Library/LaunchAgents/dev.idroid.macos.desktop.plist`.
  - Idempotent on re-run (`writePlistIfMissing` preserves existing user password hash and Dock customizations).
- Native landscape display (`2340x1080`), relative touch-as-trackpad cursor, and on-screen keyboard overlay.
- Submitted upstream as [tiann/iDroid#431](https://github.com/tiann/iDroid/pull/431).

### 2. OneOS / Direct DRM-KMS Mode (`oneos/`, `macos/`) — *Galaxy S25, Temporary Root*
- Uses a 2-layer design that keeps `ikernel` Darwin-generic while Layer 2 host daemons take over the display directly:
  - `oneos-ios-drm` — atomic DRM/KMS scanout on `/dev/dri/card0` (`1080x2340@120 Hz`, zero-copy linear PRIME buffers via `@idroid-display`, native C `/dev/watchdog` feeder, `Vol+ + Vol-` 1.5 s recovery to One UI).
  - `oneos-turnip-exec` + `gpu-host` — private mount-namespace Mesa Turnip KGSL Vulkan driver (One UI's `/vendor/lib64/hw/vulkan.adreno.so` is never modified).
  - `oneos-ios-hw` — SM8750 thermal/hardware telemetry over `@darwinkms-hw`.
  - `oneos-ios-audio` — Qualcomm PAL speaker bridge (wired for iOS; macOS routing still open).
- **Requires temporary root** (`dfroot`) and pauses `zygote`/`system_server` + SurfaceFlinger in `--full` mode.

## Repository Layout

```text
DarwinKMS/
├── kernel/, app/, gpu/       # ikernel, Android app (landscape + trackpad + keyboard), gpu-host & Metal bundle
├── tools/fwprep/             # Single-source-of-truth firmware preparation (iOS, watchOS, macOS)
├── oneos/                    # Layer 2 DRM/KMS, Turnip KGSL, hardware & audio daemons (S25 root mode)
├── macos/
│   ├── tools/macprep/        # Legacy standalone macOS prep tool (being consolidated into tools/fwprep)
│   └── scripts/
│       ├── macos-stage.sh    # Stage rootfs onto /data/local/tmp/macos (OneOS mode)
│       ├── macos-boot-cli.sh # Headless launchd + CLI boot test
│       ├── macos-run.sh      # Run a single macOS ARM64 binary directly under ikernel
│       └── macos-switch.sh   # Live DRM/KMS display takeover on S25 with One UI recovery
└── CREDITS.md                # Upstream and third-party acknowledgments
```

## Verified Milestones (Galaxy S25)

- **Boot, SIP & Sockets:** Full `/sbin/launchd` + core system daemons boot cleanly with `System Integrity Protection is engaged.`, zero `fchownat()` socket errors (fixed via Linux special-file `user.*` xattr `EPERM` handling — merged upstream in [tiann/iDroid#495](https://github.com/tiann/iDroid/pull/495)), zero idle spin-loops (≤ 8% idle CPU, ~52 °C).
- **Metal-on-Vulkan Aqua Desktop:** `WindowServer` renders macOS `27.2.1` LoginWindow and Aqua Desktop at **60–67 FPS** in the unrooted app on stock Adreno 830 Vulkan (and up to **57.5 FPS** zero-copy linear PRIME in `--full` KMS mode), with Golden Gate wallpaper, top MenuBar (` Finder File Edit View Window Help`), Finder (`Macintosh HD` silver drive icon), and Liquid Glass Dock with **real `.app` bundle icons** (Finder, Terminal, TextEdit, Calculator, Activity Monitor, System Settings, Trash).
- **Core Darwin & Terminal Primitives:** `kern.hostid`, `Quarantine` `ENOATTR`, `Sandbox` extension issue/consume, length-safe `F_GETPATH`, verified `fsgetpath`/`fsgetpath_ext` inode cache (rejects replaced/stale inodes), XNU `getattrlist` volume packing, bounded cross-task `memobj` remote-mapping lifecycle (`task_gone` + `on_unmap` + bounded SIGSEGV wait), and full Darwin↔Linux `termios` translation (`TIOCGETA` / `TIOCSETA` / `TIOCSETAW` / `TIOCSETAF`) verified with real raw/cooked PTY I/O.

## Default Credentials & Controls

- **Local macOS user:** `darwin` (UID `501`, GID `20`)
- **Password:** `darwin` (preserved across re-runs of `fwprep data` if changed)
- **App Mode controls:** Landscape display; slide to move cursor, tap to click, keyboard icon at bottom-right toggles on-screen keyboard.
- **OneOS / KMS Mode escape (works even unplugged):** hold **Vol+ + Vol- for 1.5 s** (or `Ctrl+C` in host terminal) to return cleanly to One UI.

## Safety Rules (OneOS / KMS Mode — Non-Negotiable)

- **Never** modify `persist.sys.disable_rescue` (Android Rescue Party stays intact).
- **Never** write persistently to `/system`, `/vendor`, or `/data/local/tmp/idroid`.
- Always preserve the native C `/dev/watchdog` feeder (`oneos-ios-drm --watchdog`) and `Vol+ + Vol- (1.5 s)` One UI escape.

## Current Limitations / Open Items

- **First-run in-app `SetupActivity` install for macOS:** `fwprep install` and `fwprep data` are implemented and unit-tested, but an end-to-end fresh download + install through Android's `SetupActivity` UI has not yet been tested (verified on a prepared root).
- **CPU-only macOS rendering path:** Only Vulkan hardware rendering has been verified on device; CPU fallback for macOS `WindowServer` is untested.
- **Audio on macOS:** CoreAudio → Android speaker (`App Mode`) and `oneos-ios-audio` (`OneOS Mode`) are not yet wired for macOS.
- **External Hardware Keyboard & Mouse:** Physical USB/Bluetooth keyboard and mouse passthrough in App Mode still needs wiring beyond touch-as-trackpad + on-screen keyboard.
- **Sandboxed `.appex` Extensions (`secinitd`):** Some ExtensionKit extensions (e.g. `WallpaperImageExtension.appex`) still fail container/entitlement checks, which is why the Aqua LaunchAgent sets the static backdrop.
- **Script Consolidation:** `macos/scripts/macos-stage.sh` and `macos/tools/macprep/` should be unified onto `tools/fwprep` so OneOS mode does not duplicate preparation code.
