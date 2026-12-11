# DarwinKMS

**An experimental fork of [tiann/iDroid](https://github.com/tiann/iDroid)** exploring two additions on top of iDroid's native arm64 Darwin userspace layer (`ikernel`):

1. **Experimental macOS ARM64 userspace (`27.2.1` / `MacBookAir10,1`)** running in the unprivileged Android app (no root, no Turnip) up to LoginWindow and Aqua (`WindowServer`, `Finder`, `Dock`, `Terminal.app`) over stock Vulkan (`gpu-host`).
2. **Direct DRM/KMS ("OneOS") mode** (`oneos/`, `macos/`) on a **Samsung Galaxy S25 (`SM-S931B`)** with temporary root (locked bootloader), using a 2-layer architecture that keeps `ikernel` strictly Darwin-generic while Linux host daemons drive `/dev/dri/card0` directly with a native C `/dev/watchdog` and clean One UI recovery.

> **Experimental research project — not a daily-driver replacement for iOS or macOS.**
> There is no CPU emulation and no hypervisor: `ikernel` stands in for XNU by trapping guest `svc #0x80` calls via `seccomp`.
> **No Apple software is included in this repository or in any release.** Users must supply or download official IPSW firmware directly from Apple under Apple's license.

## Two Modes at a Glance

| Mode | Root required? | Target device(s) | Display / GPU path | Status |
| --- | --- | --- | --- | --- |
| **App Mode** (`app/`, `kernel/`, `tools/fwprep/`) | **No** (ordinary Android app) | arm64 Android (LSE, Linux ≥ 5.13, 8 GB+ RAM; tested on Galaxy S25) | Android Surface + `gpu-host` Vulkan (`reims-vgpu` / `metal2vulkan`) or CPU fallback | iOS/watchOS inherited from upstream; macOS 27.2.1 Aqua desktop experimental ([tiann/iDroid#431](https://github.com/tiann/iDroid/pull/431)) |
| **OneOS / KMS Mode** (`oneos/`, `macos/`) | **Yes** (temporary root, pauses `zygote` / `system_server` + SurfaceFlinger) | Samsung Galaxy S25 (`SM-S931B`, Snapdragon 8 Elite / Adreno 830, Android 17 / GKI 6.6.127) | Direct atomic `/dev/dri/card0` (`oneos-ios-drm`, zero-copy PRIME) + private-namespace Turnip KGSL (`oneos-turnip-exec`) | Verified live on S25 with `Vol+ + Vol-` (1.5 s) One UI recovery |

## What Works vs. What Is Still Missing

### Verified today
- **Upstream contributions:** Generic kernel fixes discovered here are submitted back upstream cleanly (e.g., [tiann/iDroid#495](https://github.com/tiann/iDroid/pull/495), merged: fixing `EPERM` from Linux `user.*` xattrs on sockets/FIFOs/symlinks in `set_owner` and `set_guest_flags`).
- **macOS 27.2.1 userspace (App Mode & KMS Mode):**
  - Full `/sbin/launchd` boot with `System Integrity Protection is engaged.`, SSV `EROFS`/`EXDEV` enforcement and read-only (`0444`/`0555`) System backing files.
  - Native Metal-on-Vulkan `WindowServer` rendering (`60–67 FPS` in App Mode on stock Adreno 830 Vulkan; zero-copy linear PRIME in KMS Mode), LoginWindow authentication (`darwin` / `darwin`), Finder, Liquid Glass Dock with real `.app` icons, top MenuBar, Golden Gate wallpaper, and real Darwin↔Linux `termios` PTY translation (`TIOCGETA`/`TIOCSETA`/`W`/`F`) for interactive shells.
  - Landscape display, relative touch-as-trackpad cursor, and keyboard overlay in the Android app.
- **2-Layer Hardware Architecture (`oneos/`):** `ikernel` stays Darwin-generic (zero Android/sysfs code); Samsung/Linux display, thermal, Turnip, and audio hooks live exclusively in Layer 2 host daemons (`oneos-ios-drm`, `oneos-ios-hw`, `oneos-turnip-exec`, `oneos-ios-audio`).

### Known limitations (honest status)
- **Userspace only:** macOS binaries run over `ikernel`, not a real XNU kernel; kernel extensions, virtualization, App Store DRM, and iCloud/Apple ID services do not work.
- **No prebuilt DarwinKMS releases yet:** building from source currently requires Android NDK 29 + Go 1.26 (and macOS/Xcode only if rebuilding `reims-graphics.bundle` locally).
- **macOS gaps:** no CoreAudio output on macOS yet, no external USB/Bluetooth keyboard/mouse passthrough in App Mode yet, first-run in-app `SetupActivity` IPSW download/install for macOS has not yet been tested end-to-end (tested on a prepared root), and some sandboxed `.appex` extensions abort in `secinitd`.

See [KNOWN-ISSUES.md](KNOWN-ISSUES.md), [macos/README.md](macos/README.md), and [oneos/README.md](oneos/README.md) for full details.

## Repository Layout

| Path | Role |
| --- | --- |
| `kernel/` | `ikernel` (C++20 static arm64 binary): BSD syscalls, Mach IPC/MIG, VM/memobj, IOKit, IOSurface |
| `app/` | Android app (plain Java + JNI, no Gradle): setup guide, display relay, touch/trackpad, keyboard overlay |
| `tools/fwprep/` | Go + cgo firmware preparation tool (IPSW/AEA/APFS extraction, dyld shared cache patching, IORegistry, Data volume setup for iOS/watchOS/macOS) |
| `gpu/` | `gpu-host`, patch series for `reims-vgpu` / `metal2vulkan`, Metal bundle compat stubs |
| `guest/` | Guest-side arm64e components (audio driver, DNS bridge, IPA installer) |
| `oneos/` | Layer 2 Android/Linux daemons for OneOS/KMS mode (`oneos-ios-drm`, `oneos-ios-hw`, `oneos-turnip-exec`, `oneos-ios-audio`) |
| `macos/` | OneOS/KMS macOS staging, switching scripts, and track documentation |
| `tests/` | `tests/host/` (host-side unit tests), `tests/guest/` (arm64e guest tests), `tests/abi/` (XNU ABI checks) |
| `docs/` | Architecture, build, and development docs inherited from upstream |

## Building from Source

```sh
# Core kernel and firmware preparation tool (requires Android NDK 29 and Go 1.26)
scripts/build.sh                    # -> build/android/ikernel
scripts/build-fwprep.sh             # -> build/android/fwprep & build/host/fwprep
scripts/build-apk.sh                # -> build/apk/idroid.apk

# Host-side kernel unit tests (pathtest, fdtest, stattest, xattrtest, locktest)
scripts/test-host.sh

# Layer 2 OneOS/KMS daemons (Galaxy S25 only, requires temporary root to run)
./oneos/build.sh
```

See [docs/building.md](docs/building.md) and [macos/README.md](macos/README.md) for complete build and staging instructions.

## Safety Rules (OneOS / KMS Mode)

- Never modify `persist.sys.disable_rescue` (Android Rescue Party stays intact).
- Never write persistently to `/system` or `/vendor`.
- Always keep the native C `/dev/watchdog` feeder and `Vol+ + Vol-` (1.5 s) One UI recovery path intact.

## License, Credits & Trademarks

- Licensed under **GNU GPL v3.0 or later** ([LICENSE](LICENSE); per-directory exceptions in [CONTRIBUTING.md](CONTRIBUTING.md)). Every commit requires DCO sign-off (`git commit -s`).
- Based on **[tiann/iDroid](https://github.com/tiann/iDroid)** and upstream open-source projects credited in [CREDITS.md](CREDITS.md).
- **Trademarks ([TRADEMARKS.md](TRADEMARKS.md)):** DarwinKMS is an independent fork and is not affiliated with or endorsed by iDroid, Apple Inc., or Google LLC. Before publishing any standalone DarwinKMS APK release, the app label, Android package name (`dev.idroid.panel`), launcher icon, and boot animation must be replaced with DarwinKMS's own identity per [TRADEMARKS.md](TRADEMARKS.md).
- Apple, iOS, iPhone, macOS, and Mac are trademarks of Apple Inc.; Android is a trademark of Google LLC.
