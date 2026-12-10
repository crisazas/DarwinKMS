# DarwinKMS — macOS Track

Dedicated workspace directory for the **macOS** track inside the [`DarwinKMS`](https://github.com/crisazas/DarwinKMS) repository.

## Repository Layout

```text
DarwinKMS/
├── kernel/, gpu/, guest/   # Upstream tiann/iDroid (minimal Darwin-generic diff)
├── oneos/                  # Shared host DRM/KMS, Mesa Turnip KGSL, audio & hardware daemons (iOS)
├── macos/                  # Self-contained macOS workspace (this folder)
└── CREDITS.md              # Shared upstream and MIT acknowledgments
```

## Working Guidelines

- Keep all macOS-specific code, build scripts, configs, and docs under `macos/` so both iOS and macOS coexist cleanly in the same repository without merge conflicts against upstream `tiann/iDroid`.
- Use branch prefixes `macos/<topic>` when developing macOS features in parallel with `ios/<topic>` branches.
- Shared host primitives (DRM/KMS, Turnip KGSL, Qualcomm PAL audio, thermal/hardware daemons) live under `oneos/` and may be referenced from here as needed.
