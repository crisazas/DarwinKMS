# iOS App Mode (Waydroid-Style Per-App Windows)

Design and roadmap for running individual iOS apps directly as Android windows/tasks without booting into the full iOS Home Screen experience.

## Why iOS needs a minimal background runtime

Unlike standalone CLI binaries, iOS UIKit apps do not render directly to a framebuffer or receive raw touch events on their own:

- **`backboardd`** runs `CARenderServer` (compositing every app's `CAContext`/`CALayer` tree into `IOMobileFramebufferShim`) and the HID event router (`IOHIDEventSystem`).
- **`SpringBoard` / `FrontBoard` + `runningboardd`** manage app lifecycle assertions and create/activate `FBSScene` / `UIWindowScene` instances. Without a scene host, UIKit apps remain suspended or never attach a `UIWindow`.
- **Core daemons** (`launchd`, `lsd`, `containermanagerd`, `cfprefsd`, `notifyd`, `securityd`, `tccd`, `trustd`, `audiomxd`, `idroid-dns`, `dev.idroid.installd`) provide XPC lookup, app sandbox containers, preferences, and audio/network plumbing.

Therefore, Waydroid-style app mode in iDroid consists of a **minimal headless iOS runtime** in the background plus an **Android launcher & window bridge** that opens each iOS app in its own Android task/window.

---

## Architecture

### Phase 1: Minimal Runtime + Android App Launcher + Per-App Task

Each iOS app gets its own Android `Activity` task (`documentLaunchMode="intoExisting"`), while sharing the active display pipeline (`DisplayLink` / `PanelLink`) when in the foreground:

1. **Minimal `launchd` profile (`tools/fwprep/launchd.go`)**
   - Keep `launchdCoreKeepLabels` (and `SpringBoard` as a headless `FrontBoard` scene host) while disabling or deferring Home/Desktop-only daemons (`PosterBoard`, `chronod`, `dasd`, `assistantd`, Spotlight/widgets) to cut boot time and RAM usage.
   - Expose a profile/flag (e.g. `fwprep job -app-mode` or runtime toggle) so full-system mode remains intact.

2. **Guest app-bridge daemon (`guest/appd/` or `guest/installer/`)**
   - Uses `LSApplicationWorkspace` (similar to `guest/installer/idroid-installd.m`) to enumerate installed system and user apps (`bundleId`, display name, icon).
   - Exposes a local control socket/IPC so Android can request:
     - **List apps** (cached JSON/metadata + extracted PNG icons in shared storage).
     - **Launch / activate app** by `bundleId` via `FBSSystemService` / `SBSLaunchApplicationWithIdentifier` without showing the Home Screen.
     - **Terminate / background** notifications back to the Android host.

3. **Android Launcher & Per-App Window (`app/src/dev/idroid/panel/`)**
   - **`AppLauncherActivity`**: Native Android grid/list of installed iOS apps, with support for pinning home-screen shortcuts (`ShortcutManager`).
   - **`AppWindowActivity`**: Dedicated activity per `bundleId` (using `taskAffinity` / `documentLaunchMode="intoExisting"` in `app/AndroidManifest.xml`). On `onResume`, ensures `Kernel.boot()` is running in app-mode, asks the guest app-bridge to bring `bundleId` to the foreground, and attaches `PanelView` / `DisplayLink`.

---

### Phase 2: True Concurrent Multi-Window (Split-Screen / Freeform / DeX)

Multiple iOS apps rendered simultaneously into separate Android `Surface`s:

1. **Multi-channel display and input**
   - Generalize `kernel/display_link.h` (`idroid-display-<winId>`), `gpu/host/display_out.hpp` (multiple `DisplayOut` / `AImageReader` instances), and `kernel/hostlink.h` (route `IDTC`/`IDKY` input by `windowId`).
   - Remove the single-`owner` assumption in `app/src/dev/idroid/panel/DisplayLink.java` and `app/jni/display.c` so each `AppWindowActivity` binds its own `Surface`.

2. **Per-app surface separation in iOS**
   - **Preferred (Virtual Displays):** Expose `disp0..dispN` as `IOMobileFramebufferShim` devices in `kernel/iokit.cpp` and bind each app's `UIWindowScene` to its own virtual display.
   - **Alternative (Per-`CAContext` `IOSurface`):** Extract per-PID / per-`CAContext` composited surfaces from `CARenderServer` inside `backboardd` if `FrontBoard` restricts arbitrary scene-to-display assignment.
