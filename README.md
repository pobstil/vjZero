# vjZero

**Current checkpoint:** `0.1.0~test3`, 15 December 2026. Experimental, device-tested on M5Stack CardputerZero running Gh0st OS. Not yet a general-purpose Raspberry Pi release.

vjZero is a low-fi, four-layer C++/OpenGL ES VJ instrument. One ARM64 application is intended to run on a CardputerZero or a normal Raspberry Pi, with optional remote/slave operation. **vjZero Web** is a separate, unified browser application for offline Studio preparation and live control.

## Status at this checkpoint

| Area | Evidence / status |
|---|---|
| ARM64 package | `vjzero_0.1.0~test3_arm64.deb` successfully built/installed and reported working on the CardputerZero. |
| Gh0st launcher | Works with a direct executable `Exec=/usr/bin/vjzero --mode cardputer --web`; `Exec=env ...` prevented discovery. |
| LCD, keyboard, scenes, camera, web control | User-tested in the current development line. App switching/return also tested. |
| HDMI | 1280×720 at 60 Hz; 60.0 fps in a busy four-layer test, with LCD preview. Requires the **temporary kernel boot override** `video=HDMI-A-1:1280x720@60e` to reliably select 720p. |
| HDMI settings | On/Off, 720p/1080p and 30/60 Hz saved in `config.cfg`; automatic DRM card 0 selection on CardputerZero verified from direct launch. App-only DRM modesetting is **not yet proven**. |
| Loop sets and mixes | `--set` and `--mix-mode` were present in the latest merged development branch. Verify the exact source used for the installed package before claiming these options in test3. |
| Standalone/slave on standard Pi | Runtime-mode scaffolding exists; independent hardware and sync tests outstanding. |
| 8Encoder | Paused. I²C tests affected the shared keyboard bus. Do not run hardware polling in this checkpoint. |

**Source provenance warning:** test3 was created by *repacking the already built test2 binary*, not recompiling C++. Before tagging GitHub, verify that the source in the repository reproduces the installed binary's behaviour. A Git tag describes a source snapshot; a working `.deb` alone does not prove which local `spike.cpp` produced it.

## Repository layout to keep

```text
vjzero/
  README.md                  # this document
  docs/
    CURRENT_STATE.md         # precise inventory, paths, release gates
    CLEANUP_AND_GITHUB.md   # safe tidy and snapshot process
  src/
    spike.cpp                # exact source used to build the tested binary
    vjzero_web.h             # embedded legacy control UI / API
    vjzero_runtime.h         # hardware-mode selection
  packaging/
    build-deb.sh             # source -> ARM64 .deb (needs verification)
    tidy_vjzero_deb.sh      # test2 -> test3 repack, archival only
    vjzero.desktop           # direct Exec, Gh0st-compatible
    vjzero.png               # original app icon
  tests/                     # only tests actually retained and run
  .gitignore
```

Do **not** rename the executable's source file just for aesthetics until the build script is updated and tested. `spike.cpp` is an implementation filename; installed binary and package are `vjzero`.

## Build dependencies

On Debian 13 arm64 / Gh0st OS:

```sh
sudo apt install build-essential pkg-config dpkg-dev binutils libsdl2-dev libgles-dev libegl-dev
```

Build a test executable from the repository root:

```sh
g++ -O2 -std=c++17 -Wall -Wextra -pthread -o spike src/spike.cpp \
  $(pkg-config --cflags --libs sdl2 glesv2 egl) -Isrc
```

The **source-to-.deb** script belongs in `packaging/build-deb.sh`. Do not confuse it with `tidy_vjzero_deb.sh`, which only repackages an existing `.deb`. The last validated build used `dpkg-shlibdeps` to resolve runtime dependencies and `dpkg-deb` to assemble the package. See `docs/CURRENT_STATE.md` for the installed paths and checks.

## Installation and launcher

The installed binary is `/usr/bin/vjzero`. Gh0st discovers the desktop entry at `/usr/share/APPLaunch/applications/vjzero.desktop`; standard desktops use `/usr/share/applications/vjzero.desktop`. Both should be owned by the `.deb`, not installed manually.

```ini
[Desktop Entry]
Type=Application
Name=vjZero
Comment=Low-fi live visual mixer
Exec=/usr/bin/vjzero --mode cardputer --web
Icon=/usr/share/icons/hicolor/128x128/apps/vjzero.png
Terminal=false
X-Gh0st-Background=true
```

Do not restore the legacy `install_app.sh`: its `Exec=.../spike --headless` suppresses HDMI and conflicts with package ownership. Do not use `Exec=env ...` in the Gh0st launcher; that form was not discovered on the tested system.

## User data

- `~/.config/vjzero/config.cfg`: persistent settings, including HDMI.
- `~/.config/vjzero/keymap.cfg`: keyboard mapping.
- `~/.local/share/vjzero/loops/`: `.loop` assets, optionally in named sets.
- `~/.local/share/vjzero/scenes/`: saved scenes.
- `~/.local/share/vjzero/mixes/`: playlists, including `default.mix` when supplied.

No personal media or configuration belongs in the `.deb` or public Git repository. Back up the working directories separately.

## Known limitations

- HDMI mode is currently stabilized by a system boot parameter, not independently by vjZero's SDL/KMSDRM mode selection.
- Embedded web control remains in the C++ application. The separate vjZero Web Studio/Remote is a prototype.
- The generic Pi standalone/slave and show-bundle workflow are not release-validated.
- The official Gh0st source and package audit still needs to be run against the exact release snapshot.

## Next work

1. Freeze the exact test3 source and record checksums of source, package and installed executable.
2. Validate source-to-.deb reproducibility, launcher and non-root Gh0st lifecycle.
3. Replace the temporary HDMI kernel workaround with reliable app-controlled DRM mode selection.
4. Test the same package on a standard ARM64 Pi, including slave mode.
5. Consolidate vjZero Web Studio + Live, and implement validated show bundles and synchronisation.
6. Revisit 640×360, WLED and 8Encoder only after the core release is stable.
