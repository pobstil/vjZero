# vjZero

**Development checkpoint: `v0.1.0-test9h` (16 December 2026)**

vjZero is a low-fi, four-layer live video mixer for the M5Stack CardputerZero and ARM64 Raspberry Pi hardware. The same C++ application runs in Cardputer, standalone and slave modes. The Cardputer can control a Pi slave over a trusted local network without a browser or Python follower.

> **Status:** Experimental, working device-tested checkpoint, not a production release. The `test9h` tag records the working development baseline. Some output, reconnection and deployment behaviours remain provisional.

## What works

- Four-layer video playback, scenes, dissolves, effects, tempo and mix controls.
- Cardputer LCD, keyboard, camera and Gh0st app switching/return.
- Optional HDMI output; the startup fallback allows LCD operation if HDMI initialisation fails. HDMI operation with and without the former kernel override has been reported working, but mode selection and error-free presentation across displays have not been comprehensively validated.
- Native Cardputer-to-Pi forwarding of scenes, layer controls and resulting clip/opacity/effect changes. The four live layers were confirmed matching after randomisation in testing.
- Authenticated slave HTTP API, diagnostic logging and an editable slave address/token in the Cardputer Settings.
- ARM64 `.deb` built using Debian 13 in Docker on an Apple Silicon Mac and installed on CardputerZero and Pi Zero 2 W.

## Repository layout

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

## Build ARM64 `.deb` on an Apple Silicon Mac

With Docker Desktop running, from the repository root:

```sh
docker build --platform linux/arm64 -t vjzero-builder .
docker run --rm --platform linux/arm64 \
  -v "$PWD:/workspace" -w /workspace vjzero-builder \
  sh -c 'VERSION=0.1.0~test10a ./packaging/build-deb.sh'
```

Use a **new higher version** for any later candidate; do not overwrite the tagged build. Inspect package metadata and payload before installing:

```sh
dpkg-deb --info vjzero_0.1.0~test9h_arm64.deb
dpkg-deb --contents vjzero_0.1.0~test9h_arm64.deb
```

The package installs `/usr/bin/vjzero`, the Gh0st launcher under `/usr/share/APPLaunch/applications/`, a standard desktop launcher and the icon. It does not include your personal media or configuration.

## Runtime paths

| Data | Default location |
|---|---|
| Main configuration | `~/.config/vjzero/config.cfg` |
| Keymap | `~/.config/vjzero/keymap.cfg` |
| Slave API token | `~/.config/vjzero/slave.token` (private, `0600`) |
| Loop media | `~/.local/share/vjzero/loops/` |
| Scenes | `~/.local/share/vjzero/scenes/` |
| Mixes | `~/.local/share/vjzero/mixes/` |

XDG environment variables may override base config/data directories. Keep tokens, personal media, show data and `.deb` files out of the source repository.

## Documentation

- [User guide](docs/USER_GUIDE.md)
- [Current technical state](docs/CURRENT_STATE.md)
- [Next development handover](docs/NEXT_DEVELOPMENT.md)

## Development principles

Keep the latest tested package as rollback. Make one focused change per branch, build on the Mac, test Cardputer and Pi slave, then merge and tag only after validation. Prioritise reliable performance over frame-perfect synchronisation. vjZero Web is a separate Studio + Live preparation/control application; the device remains independently playable.
