# vjZero

**Development checkpoint: test10b candidate (following tagged v0.1.0-test10a)**

vjZero is a low-fi, four-layer live video mixer for the M5Stack CardputerZero and ARM64 Raspberry Pi hardware. The same C++ application runs in Cardputer, standalone and slave modes. The Cardputer can control a Pi slave over a trusted local network without a browser or Python follower.

> **Status:** Experimental, working device-tested checkpoint, not a production release. The `test9h` tag records the working development baseline. Some output, reconnection and deployment behaviours remain provisional.

### What works

- Four-layer video playback, scenes, dissolves, effects, tempo and mix controls.
- Cardputer LCD, keyboard, camera and Gh0st app switching/return.
- Optional HDMI output; the startup fallback allows LCD operation if HDMI initialisation fails. HDMI operation with and without the former kernel override has been reported working, but mode selection and error-free presentation across displays have not been comprehensively validated.
- Native Cardputer-to-Pi forwarding of scenes, layer controls and resulting clip/opacity/effect changes. The four live layers were confirmed matching after randomisation in testing.
- Authenticated slave HTTP API, diagnostic logging and an editable slave address/token in the Cardputer Settings.
- ARM64 `.deb` built using Debian 13 in Docker on an Apple Silicon Mac and installed on CardputerZero and Pi Zero 2 W.

### Changes since test9h

**test10a (tagged `v0.1.0-test10a`, commit `74c191d`)**
- Added invert, posterize and strobe, plus reset of selected-layer effects.
- Reorganised the default keyboard into scene, clip, layer/control and two effects rows.
- Updated the embedded web controls, guide and status notifications.

**test10b (development candidate)**
- Shift+A/S/D/F solos layers 1–4 without discarding previous mute states; Shift+G restores the saved mix.
- Fn+R/T/Y retains clip-and-FX, FX-only and all-layer randomisation with distinct messages.
- Keymap version 11 removes redundant reverse-effect and preview shortcuts. Shift+J/K adjusts brightness.
- Settings groups playback, performance, camera, display and network options. Feedback and scanlines remain on Shift+B/N but no longer appear as settings entries.
- The on-device guide and status messages have been refined.

### Repository layout

```text
src/spike.cpp                  Main C++ application
src/vjzero_web.h               Embedded HTTP API / legacy web interface
src/vjzero_runtime.h           Runtime-mode detection
src/vjzero_slave_forward.h     Asynchronous slave HTTP forwarding
packaging/build-deb.sh        Debian ARM64 package builder
packaging/vjzero.desktop      Gh0st / desktop launcher
packaging/vjzero.png          App icon
build.sh                      Local C++ build
docs/CURRENT_STATE.md         Architecture, file locations and known limitations
docs/USER_GUIDE.md            Using vjZero on both devices
docs/NEXT_DEVELOPMENT.md      Handover and next increments
Dockerfile                    Debian ARM64 build environment
```

### Build ARM64 .deb on an Apple Silicon Mac

With Docker Desktop running, from the repository root:

```bash
docker build --platform linux/arm64 -t vjzero-builder .
docker run --rm --platform linux/arm64 \
  -v "$PWD:/workspace" -w /workspace vjzero-builder \
  sh -c 'VERSION=0.1.0~test10b ./packaging/build-deb.sh'
```

Use a new, higher version for later builds and retain the tested test10a package for rollback. Inspect the resulting package before installation:

```bash
dpkg-deb --info 'vjzero_0.1.0~test10b_arm64.deb'
dpkg-deb --contents 'vjzero_0.1.0~test10b_arm64.deb'
```

The package installs `/usr/bin/vjzero`, the Gh0st launcher under `/usr/share/APPLaunch/applications/`, a desktop launcher and icon. Personal media and configuration are not bundled.

### Runtime paths

| Data | Default location |
|---|---|
| Main configuration | `~/.config/vjzero/config.cfg` |
| Keymap | `~/.config/vjzero/keymap.cfg` |
| Slave API token | `~/.config/vjzero/slave.token` (private, `0600`) |
| Loop media | `~/.local/share/vjzero/loops/` |
| Scenes | `~/.local/share/vjzero/scenes/` |
| Mixes | `~/.local/share/vjzero/mixes/` |

XDG environment variables may override base config/data directories. Keep tokens, personal media, show data and `.deb` files out of the source repository.

### Keymap migration

Existing `~/.config/vjzero/keymap.cfg` files are retained across upgrades. Back up and rename an older map before launching test10b to regenerate the **version 11** defaults. Confirm the actual configuration path in the application's log, as XDG overrides may apply. The complete keyboard reference is in the user guide.

### Release checkpoints

- `v0.1.0-test9h`: native forwarding and ARM64 Docker baseline.
- `v0.1.0-test10a`: expanded effects and performance keyboard, merged and tagged.
- `test10b`: solo/restore, notifications, settings grouping and keymap v11, pending release checkpoint.

### Documentation

- [User guide](docs/USER_GUIDE.md)
- [Current technical state](docs/CURRENT_STATE.md)
- [Next development handover](docs/NEXT_DEVELOPMENT.md)

### Development principles

Keep the latest tested package as rollback. Make one focused change per branch, build on the Mac, test Cardputer and Pi slave, then merge and tag only after validation. Prioritise reliable performance over frame-perfect synchronisation. vjZero Web is a separate Studio + Live preparation/control application; the device remains independently playable.
