# Credits & Acknowledgments

DarwinKMS builds on open-source work from multiple communities. All original DarwinKMS additions are licensed under `GPL-3.0-or-later`; adapted ideas and protocols from MIT-licensed projects retain their attribution below.

## Core Upstream

- **[tiann/iDroid](https://github.com/tiann/iDroid)** (`GPL-3.0-or-later`, weishu / tiann and contributors) — `ikernel` Linux userspace Darwin/Mach/IOKit layer, `reims-vgpu`, guest bundles, and firmware tooling.
- **[Mesa / Freedreno Turnip](https://mesa3d.org/)** (`MIT`) — Adreno KGSL Vulkan driver (`26.3.1`) compiled for Android via `oneos/turnip/build-turnip-android.sh`.
- **dfroot** (by **diabl0w**) — Temporary root access used to run DarwinKMS on locked-bootloader Galaxy S25 devices.

## Hardware & S25 Techniques Adapted from OneiOS (MIT)

DarwinKMS uses a different kernel architecture (`ikernel` C++ translator) than OneiOS (`xnuhost` Rust + XNU), so no XNU kernel/kext or non-MIT code is imported. The following host-side Galaxy S25 (`SM-S931B` / `SM8750`) hardware protocols, property schemas, and reliability techniques were studied and cleanly re-implemented in C/C++/shell from MIT-licensed OneiOS documentation and host bridges (`Copyright (c) 2026 akshaynexus and OneiOS contributors`):

| Source | Author(s) & License | What was adapted | Where in DarwinKMS |
|---|---|---|---|
| [akshaynexus/OneiOS](https://github.com/akshaynexus/OneiOS) (`drivers/brightness/README.md`, `runtime/bridges/brightness/`) | **akshaynexus & OneiOS contributors** (MIT; references `iOSPlus10` / `UniXNU-sheng` CoreBrightness findings) | iOS 27 `CoreBrightness` `AppleARMBacklight` calibration schema (`BrightnessMilliNits`, 17-point Q16.16 `backlight-marketing-table`, `Lmax/Lmid/LminProduct`), squared slider curve, non-zero awake floor, and Samsung `sec/tsp/enabled` (`2,0`/`2,1` & `1,0`/`1,1`) power sequencing | `oneos/src/oneos-ios-hw.c`, `kernel/host_hw.cpp`, `kernel/iokit.cpp` |
| [akshaynexus/OneiOS](https://github.com/akshaynexus/OneiOS) (`drivers/battery/README.md`, `runtime/bridges/battery/`) & [NoNameBuilder/OneiOS](https://github.com/NoNameBuilder/OneiOS) (`docs/s25.md`) | **akshaynexus & OneiOS contributors**, **NoNameBuilder** (MIT) | S25 `max77775` / `cps4038` `battery_cycle` fallback, `wireless`/`pogo` supply checks, and µV/µA unit normalization feeding upstream `idroid::battery` | `oneos/src/oneos-ios-hw.c`, `kernel/host_hw.cpp` |
| [akshaynexus/OneiOS](https://github.com/akshaynexus/OneiOS) (`drivers/vibrator/`, `runtime/bridges/vibrator/`) | **akshaynexus & OneiOS contributors** (MIT) | Linux `EV_FF` (`FF_PERIODIC` + `FF_SINE`, ~166 Hz CS40L26A LRA resonance) host vibrator daemon and `vibrator` IOService pattern schema | `oneos/src/oneos-ios-hw.c`, `kernel/host_hw.cpp`, `kernel/iokit.cpp` |
| [akshaynexus/OneiOS](https://github.com/akshaynexus/OneiOS) PRs `#198` (`15a8119`), `#202` (`247e765`), `#203` (`14e3a9d`) | **akshaynexus & OneiOS contributors** (MIT) | Automatic `evdev` re-open for reliable `Vol+ + Vol-` return chord, Qualcomm SDE `lp` (`LP1 → ON`) `DRM_MODE_ATOMIC_TEST_ONLY` validation, and native `sec_touchscreen` `KEY_WAKEUP` double-tap wake while guest display is off | `oneos/src/oneos-ios-drm.c` |
| [akshaynexus/OneiOS](https://github.com/akshaynexus/OneiOS) (`runtime/bridges/thermal/`), [NoNameBuilder/OneiOS](https://github.com/NoNameBuilder/OneiOS), & `YumikoHayamato/OneiOS` | **akshaynexus**, **NoNameBuilder**, **YumikoHayamato (Stiven)** (MIT) | S25 case thermistor (`/sys/class/power_supply/battery/lrp` with `sec-ap-thermistor` fallback), multi-sample SoC minimum smoothing for SM8750 junction spikes, thermal release dwell timer, and `LockKeyDelay = 0` for instant power-key response | `oneos/scripts/oneos-ios-switch.sh`, `kernel/iokit.cpp` |
