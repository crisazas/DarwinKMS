# DarwinKMS (Direct DRM/KMS + Mesa Turnip KGSL on Rooted Android)

Direct DRM/KMS + Mesa Turnip runtime for Darwin/iOS 27.2.1 (`24B156`, `iPhone14,7`) on **Samsung Galaxy S25 (`SM-S931B`, Snapdragon 8 Elite / Adreno 830, Android 15 / One UI)** — **based on [`tiann/iDroid`](https://github.com/tiann/iDroid), inspired by OneOS**.

Runs directly on Android's Linux kernel, Bionic, gralloc, `/dev/dri/card0`, and Qualcomm PAL HAL without SurfaceFlinger, Zygote, or an installed Android host APK — **including on a locked bootloader using temporary root from [`dfroot`](https://github.com/diabl0w) (`diabl0w`)**, with no bootloader unlock, custom kernel, or custom ROM required.

## Architecture & What Works

- **Locked-Bootloader Friendly (Temporary Root via `dfroot`):** Everything stages under `/data/local/tmp` and uses a private mount namespace (`oneos-turnip-exec`) so `/vendor` and `/system` are never modified. Tested live on a locked-bootloader Galaxy S25 (`SM-S931B`) using temporary root from `dfroot` (`diabl0w`).
- **Real Adreno 830 GPU via Mesa Turnip 26.3.1 (KGSL):** Built from source with Android NDK 29 (`oneos/turnip/build-turnip-android.sh`, pinned and SHA-256 verified unconditionally, using Mesa's standard NDK cross-build flag `-Dplatforms=android -Dandroid-stub=true`). Enables Vulkan 1.4, `VK_EXT_attachment_feedback_loop_layout`, and `VK_KHR_dynamic_rendering_local_read` (fixing Qualcomm's stock Android 15 driver `FramebufferFetch` refusal on `luma_boost_lph`). Replaces Mesa KGSL's `UNREACHABLE` `kgsl_device_get_gpu_timestamp()` stub with an ARM64 `cntvct_el0` monotonic fallback *(19.2 MHz QTimer matching `ALWAYS_ON_FREQUENCY`; note that stock KGSL does not expose a GPU timestamp ioctl, so this fallback is not calibrated against hardware `RBBM_ALWAYSON_COUNTER` register readback)*.
- **Zero-Copy 120 FPS DRM Atomic Scanout (`ONEOS_LINEAR_DISPLAY=1`):** Pairs two matching changes so Qualcomm gralloc and Turnip agree on linear layout **only** on `gpu-host`'s final presented `AHardwareBuffer` swapchain (keeping hardware UBWC on all internal iOS render targets):
  1. `gpu/host/display_out.hpp` switches the `AImageReader` usage to `AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN` so gralloc allocates linear (probed on S25 `/dev/dri/card0` Plane 94: `IN_FORMATS` exposes only modifier `0x0` linear for standard `ADDFB2`).
  2. `tu_image.cc` sets `modifier = DRM_FORMAT_MOD_LINEAR` on ANB import when `ONEOS_LINEAR_DISPLAY=1`.
  - `oneos-ios-drm` imports the linear DMA-BUF via `DRM_IOCTL_PRIME_FD_TO_HANDLE` + `DRM_IOCTL_MODE_ADDFB2` (`DRM_FORMAT_XBGR8888`) and flips asynchronously via **DRM Atomic Modesetting (`DRM_IOCTL_MODE_ATOMIC` + `DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT`)** with GPU fence synchronization + a 1-frame CMD-mode safe release delay (zero partial-frame flicker; hardware `IN_FENCE_FD` is available via `ONEOS_DRM_IN_FENCE=1`). On Samsung LTPO panels, `oneos-ios-switch.sh` clears stale `vrr_lfd` `vid max=30` clamps and triggers a real `80HS → 120HS` timing transition so the OLED scans out at true **120 Hz** (`/sys/class/lcd/panel/vrr = 120 1`).
  - *Note on fallback:* If Atomic or `ADDFB2` fails on another device, `oneos-ios-drm` automatically falls back to legacy `PAGE_FLIP` / scalar CPU `mmap` blit (~20–40 FPS compatibility mode).
- **1:1 Native Panel Resolution (`--panel 1080x2340`):** `ikernel` accepts `--panel WxH[@PPI]` (defaulting to iPhone 14 `1170x2532@460` when omitted), allowing pixel-perfect `1080x2340` rendering on S25 (`360x780 pt @3x`, ~15% fewer pixels and zero GPU rescaling).
- **Native Speaker Audio in `--mode full` (`oneos-ios-audio` via Qualcomm PAL):** Bridges `ikernel`/`audiomxd`'s PCM link (`127.0.0.1:27043`, `'IDAU'`, 48 kHz stereo 16-bit) directly to Qualcomm PAL (`/vendor/lib64/libpalclient.so` → `vendor.qti.hardware.pal.IPAL/default`, `PAL_DEVICE_OUT_SPEAKER`) with SmartPA speaker protection active and zero dependency on Android's `system_server` or `AudioPolicyService` (which block `libaaudio.so` when Zygote is stopped). Hardware volume keys control iOS volume, and the PAL stream auto-closes after 1.5 s of silence.
- **Real Display Brightness & OLED Lock/Wake (`AppleARMBacklight` + `oneos-ios-drm`):** `kernel/iokit.cpp` publishes `AppleARMBacklight` with iOS 27 `CoreBrightness` calibration (`BrightnessMilliNits`, 17-point Q16.16 `backlight-marketing-table`, `Lmax/Lmid/LminProduct`), driving `/sys/class/backlight/panel0-backlight/brightness` smoothly from 0% to 100% via the iOS Control Center / Settings slider (`DARWINKMS_NO_BACKLIGHT=1` opts out). Locking via the physical Power button (`pmic_pwrkey`, `LockKeyDelay = 0`) sleeps Samsung's touch IC (`sec/tsp/enabled`) and blanks the OLED to pure black (`0x00000000`) on `IDPW (off)`, while hardware double-tap (`sec_touchscreen` `KEY_WAKEUP`) wakes iOS cleanly.
- **Live Real Battery (`AppleSmartBattery` / `IOPMPowerSource`):** `kernel/iokit.cpp` publishes `AppleSmartBattery` backed by `/sys/class/power_supply/battery/*` (`capacity`, `status`, `voltage_now`, `current_now`, `temp`, `charge_full_design`, `cycle_count`/`battery_cycle`, `usb`/`ac`/`wireless`/`pogo`) and pushes live `kIOPMMessageBatteryStatusHasChanged` (`0xe0024100`) complex Mach notifications so iOS updates battery percentage and charging state in real time on USB plug/unplug.
- **Private Mount-Namespace Isolation (`oneos-turnip-exec`):** Bind-mounts Turnip over `/vendor/lib64/hw/vulkan.adreno.so` strictly inside `gpu-host`'s private mount namespace (`CLONE_NEWNS` + `MS_REC | MS_PRIVATE`). One UI's global Vulkan HAL is never touched.
- **Direct Socket Link (No `display-relay`, No Android Host APK):** `gpu-host --display @idroid-display` connects directly to `oneos-ios-drm`'s abstract `AF_UNIX` `SOCK_SEQPACKET` socket without spawning `display-relay` or `run-as dev.idroid.panel`.
- **Full-Takeover Mode (`--mode full`, default) with USB-Safe Detached Supervisor, Native C Watchdog & S25 `lrp` Thermal Guard:** Stops `zygote` / `system_server`, `surfaceflinger`, and `vendor.qti.hardware.display.composer` (freeing ~7.6 GB RAM on 12 GB S25) **without** modifying `persist.sys.disable_rescue` (Android Rescue Party stays intact across reboots). Runs the on-device supervisor detached (`setsid`, `HUP`-immune) so unplugging USB never strands the phone and **Vol+ + Vol- (1.5 s)** always restores One UI cleanly untethered. Hardware `/dev/watchdog` keepalive runs **natively in C inside `oneos-ios-drm --watchdog`** (`O_CLOEXEC`, `oom_score_adj = -1000`, 2 s pings inside the main `poll()` loop, magic-close `'V'` on exit — no fragile shell subshell), preventing the S25's ~120 s SoC reset when `system_server`/`bootchecker` are stopped. While kernel/AOP hardware thermal protection (`tsens`, `thermal-engine`, BCL) remains active, a 0.5 s stepped Snapdragon 8 Elite thermal guard monitors Samsung's case thermistor (`/sys/class/power_supply/battery/lrp`, fallback `sec-ap-thermistor`), battery cell temperature, and a 3-sample minimum window of SoC junction zones with a 10 s release dwell timer (80% nominal → 70% + GPU `pwrlevel 2` at ≥80 °C SoC3 / ≥44.0 °C case / ≥45.0 °C bat → 55% + GPU `pwrlevel 4` at ≥88 °C SoC3 / ≥46.5 °C case / ≥47.0 °C bat). On exit, restores `vrr_lfd`, panel backlight, `cpufreq_max_limit`, and `thermal_pwrlevel` cleanly.
- *Note on Samsung sysfs paths:* `/sys/class/lcd/panel/vrr_lfd`, `/sys/class/sec/tsp/enabled`, `/sys/class/power_supply/battery/lrp`, and `/sys/class/backlight/panel0-backlight` are proprietary Samsung One UI kernel interfaces guarded as optional; they may change across future One UI updates or differ on non-Samsung devices.
- **Native Multitouch, Edge Gestures, Double-Tap Wake & Self-Recovering Return Chord (`oneos-ios-drm` + `kernel/iokit.cpp`):** Selects a single primary touchscreen (`ONEOS_TOUCH_NAME` override, defaulting to `sec_touchscreen` priority), sets `EVIOCSCLOCKID(CLOCK_MONOTONIC)` for true hardware touch timestamps at 120 Hz, handles `SYN_DROPPED`, validates Qualcomm `lp` (`LP1 → ON`) with `TEST_ONLY` before atomic modeset, forwards hardware volume and Power (`pmic_pwrkey`) keys plus OLED `KEY_WAKEUP` double-tap wake over `hostlink` (`127.0.0.1:27042`), automatically re-opens `evdev` nodes on `ENODEV`/`POLLHUP` so the **Vol+ + Vol- (1.5 s)** return chord never stops working, and suppresses volume key leaks during the escape chord.

## Building from Source

```sh
# 1. Fetch & build upstream reims-vgpu / metal2vulkan (required for gpu-host)
sh scripts/gpu-sources.sh
ANDROID_NDK=~/Android/Sdk/ndk/29.0.14206865 sh scripts/build-gpu.sh lib

# 2. Build OneOS binaries + gpu-host + ikernel + Mesa 26.3.1 Turnip KGSL (Android arm64)
ANDROID_NDK=~/Android/Sdk/ndk/29.0.14206865 bash oneos/build.sh --turnip

# 3. Push and launch on Galaxy S25 in full-takeover mode (default)
#    Hold Vol+ + Vol- for 1.5 s (or Ctrl+C) to return cleanly to One UI
bash oneos/scripts/oneos-ios-switch.sh --push --mode full
```

Optional environment variables:
- `ANDROID_NDK`: Path to Android NDK 29 (`29.0.14206865`).
- `TURNIP_MESA_CACHE`: Directory to cache/reuse `mesa-26.3.1.tar.xz` (default: `work/cache`).
- `MESON`: Path to `meson >= 1.4.0` (otherwise a pinned venv is created in `build/turnip-android/venv`).
- `ONEOS_TOUCH_NAME`: Substring override for primary touchscreen selection in `oneos-ios-drm`.

Available modes for `oneos/scripts/oneos-ios-switch.sh`:
- `--mode full` *(default, recommended)*: Stops `zygote`/`system_server` + display services for maximum free RAM, no Android `system_server` watchdog reboots, and clean One UI restore on exit.
- `--mode fast`: Stops only `surfaceflinger` + `composer` (faster return, but Samsung `system_server` watchdog may trigger after ~70 s).
- `--mode freeze` *(experimental / discouraged)*: Sends `SIGSTOP` to `u0_a*` processes; can hang Android Binder if a stopped app holds a live transaction.

## Known Limitations

- **No hardware peripherals or connectivity:** No **Internet / Wi-Fi / cellular data**, no **cameras**, no **Bluetooth**, no **GPS/location**, no **telephony/baseband**, and no **biometrics (Face ID / Touch ID)** or encrypted App Store downloads.
- **AssistiveTouch actions inactive:** `fwprep` disables `com.apple.AccessibilityUIServer` by default, so AssistiveTouch menu actions (e.g. virtual Home button) do not fire; native bottom-edge Home and App Switcher swipes work normally.
- **No speaker audio on non-Qualcomm PAL devices yet:** `oneos-ios-audio` currently targets Qualcomm PAL (`/vendor/lib64/libpalclient.so`, SM8750 / Android 15); non-Qualcomm SoCs will need a TinyALSA/AAudio fallback backend.
- **`Settings > General > About` hangs:** Synchronous XPC calls wait on baseband/activation daemons (`CommCenter`, `mobileactivationd`) disabled by `fwprep`.
- **iOS guest arm64e binaries require macOS/Xcode:** While all Android host binaries (`oneos-*`, `gpu-host`, `libreims_vgpu.so`, `ikernel`, Mesa Turnip) compile from source on Linux, the guest iOS arm64e binaries (`reims-graphics.bundle`, `iDroidAudio.driver`, `idroid-installd`) still require macOS/Xcode (or the repo's GitHub Actions `apk.yml` workflow) and must be staged into `/data/local/tmp/idroid/root`.
- **Respring (`kill -9 SpringBoard`):** Killing `SpringBoard` with `SIGKILL` under `ikernel` leaves the screen on the respring spinner rather than cleanly relaunching the Home Screen; use **Vol+ + Vol- (1.5 s)** and relaunch instead.

## License & Credits

All new files under `oneos/` are licensed under `GPL-3.0-or-later`, matching `tiann/iDroid`. See [`CREDITS.md`](../CREDITS.md) for upstream and MIT-licensed hardware research acknowledgments, and `TRADEMARKS.md` for branding requirements on derivative distributions.
