# OneOS iDroid (Direct DRM/KMS + Mesa Turnip KGSL on Galaxy S25)

Reproducible from-source layer on top of `tiann/iDroid` that runs iOS 27.2.1 (`24B156`, `iPhone14,7`) natively on rooted **Samsung Galaxy S25 (`SM-S931B`, Snapdragon 8 Elite / Adreno 830, Android 15 / One UI)** without SurfaceFlinger or an Android host app.

## What Works

- **Real Adreno 830 GPU via Mesa Turnip 26.3.1 (KGSL):** Built from source with Android NDK 29 (`oneos/turnip/build-turnip-android.sh`), pinned and SHA-256 verified, enabling Vulkan 1.4, `VK_EXT_attachment_feedback_loop_layout`, `VK_KHR_dynamic_rendering_local_read`, and `VK_EXT_calibrated_timestamps` (via ARM64 `cntvct_el0` 19.2 MHz QTimer). Solves Qualcomm's stock Android 15 driver `FramebufferFetch` refusal (`luma_boost_lph`).
- **Zero-Copy 120 FPS Linear Scanout (`ONEOS_LINEAR_DISPLAY=1`):** Forces `DRM_FORMAT_MOD_LINEAR` only on `gpu-host`'s final presented `AHardwareBuffer` swapchain (`tu_image.cc` + `gpu/host/display_out.hpp`), keeping hardware UBWC compression on all internal iOS render targets. Presented directly to `/dev/dri/card0` (`DSI-1`, `1080x2340@120Hz`) via `DRM_IOCTL_PRIME_FD_TO_HANDLE`, `DRM_IOCTL_MODE_ADDFB2` (`DRM_FORMAT_XBGR8888`), and non-blocking `DRM_IOCTL_MODE_PAGE_FLIP` with `DRM_MODE_PAGE_FLIP_EVENT` (**118–122 FPS**).
- **Private Mount-Namespace Isolation (`oneos-turnip-exec`):** Bind-mounts Turnip over `/vendor/lib64/hw/vulkan.adreno.so` strictly inside `gpu-host`'s private mount namespace (`CLONE_NEWNS` + `MS_REC | MS_PRIVATE`). One UI's global Vulkan HAL is never touched.
- **Full-Takeover Mode (`--mode full`) with Watchdog & Thermal Guard:** Stops `zygote` / `system_server`, `surfaceflinger`, and `vendor.qti.hardware.display.composer` (freeing **~7.6 GB RAM** for iOS), runs a `/dev/watchdog` `"V"` feeder to keep Samsung's `WatchdogSoftdog` disarmed without reboots, and applies an all-core thermal guard (80% nominal clocks, 60% + GPU `pwrlevel 3` above 78 °C, release at 68 °C) keeping SoC temperatures around **51–55 °C**.
- **Native Multitouch & Clean One UI Return (`oneos-ios-drm`):** Forwards `sec_touchscreen` multitouch (with `CLOCK_MONOTONIC` `'IDTM'` timestamps and 3.5% rim snap on `DOWN`), volume keys, and power button over `hostlink` (`127.0.0.1:27042`). Hold **Vol+ + Vol- for 1.5 s** to cleanly restore One UI and full CPU/GPU clocks.
- **UI & Graphics:** Wallpaper, Lock Screen, Control Center, Back edge swipe, and full-color app icons all render with hardware GPU acceleration.

## Reproducible Build from Source

```sh
# 1. Build OneOS binaries + gpu-host + ikernel + Mesa 26.3.1 Turnip KGSL (Android arm64)
ANDROID_NDK=~/Android/Sdk/ndk/29.0.14206865 bash oneos/build.sh --turnip

# 2. Push and launch on Galaxy S25 in full-takeover mode
#    (hold Vol+ + Vol- for 1.5 s to return cleanly to One UI)
bash oneos/scripts/oneos-ios-switch.sh --push --mode full
```

Available modes for `oneos/scripts/oneos-ios-switch.sh`:
- `--mode full` *(recommended)*: Stops `zygote`/`system_server` + display services for maximum free RAM (~7.6 GB), zero Android watchdog reboots, and clean One UI restore on exit.
- `--mode fast`: Stops only `surfaceflinger` + `composer` (faster return, but Samsung `system_server` watchdog may trigger after ~70 s).
- `--mode freeze`: Freezes Android user processes with `SIGSTOP` (experimental; watch Samsung `/dev/watchdog`).

## Known Limitations

- **No hardware peripherals or connectivity:** No **Internet / Wi-Fi / cellular data**, no **cameras**, no **Bluetooth**, no **GPS/location**, no **telephony/baseband**, and no **biometrics (Face ID / Touch ID)** or encrypted App Store downloads.
- **Home gesture & AssistiveTouch Home (in progress):** Control Center (top-right swipe), Back (left-edge swipe), and Lock Screen unlock (bottom swipe) work, but swiping up from the bottom bar inside an app (and AssistiveTouch → Home) can fail to return to the Home Screen when `SpringBoard` gets wedged in a workspace transition. Under investigation.
- **No speaker audio yet in OneOS DRM mode:** `ikernel` exposes PCM audio on `127.0.0.1:27043` (`'IDAU'`, 48 kHz stereo 16-bit), but a standalone native AAudio bridge daemon is not yet included under `oneos/`.
- **`Settings > General > About` hangs:** Synchronous XPC calls wait on baseband/activation daemons (`CommCenter`, `mobileactivationd`) disabled by `fwprep`.
- **iOS guest arm64e binaries:** `reims-graphics.bundle`, `iDroidAudio.driver`, and `idroid-installd` require macOS/Xcode (or the repo's GitHub Actions macOS workflow) to compile from source; on Linux-only builds they must be staged separately into `/data/local/tmp/idroid/root`.
- **Respring (`kill -9 SpringBoard`):** Killing `SpringBoard` with `SIGKILL` under `ikernel` leaves the screen on the respring spinner rather than cleanly relaunching the Home Screen; use **Vol+ + Vol- (1.5 s)** and relaunch instead.

## License

All new files under `oneos/` are licensed under `GPL-3.0-or-later`, matching `tiann/iDroid`. See `TRADEMARKS.md` for branding requirements on derivative distributions.
