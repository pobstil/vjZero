# vjZero current-state technical inventory

**Checkpoint:** `0.1.0~test3` (15 December 2026). This document records observed results and known implementation assumptions. It is not a claim that the full source tree was audited or rebuilt in this session.

## 1. Source-of-truth files

| File | Why it is needed | Status |
|---|---|---|
| `src/spike.cpp` | Main C++ renderer, SDL/EGL/DRM, LCD, keyboard, camera, scenes, effects, mix transport, configuration and HTTP actions | Required. Choose the **actual source** used for test2, not a similarly named older `spike.cpp`. |
| `src/vjzero_web.h` | Embedded lightweight HTTP server and legacy web control | Required by the current C++ source. |
| `src/vjzero_runtime.h` | Mode parsing and Cardputer hardware detection | Required by the refactored source. |
| `packaging/build-deb.sh` | Compile C++ and create an ARM64 `.deb` with resolved shared-library dependencies | Required for future releases; verify current script against test3. |
| `packaging/tidy_vjzero_deb.sh` | Repackage test2 as test3 with corrected launcher and permissions | Historical reproducibility only, **not** a source build. |
| `packaging/vjzero.desktop` | Gh0st launcher entry, direct `Exec` | Required; include in package at two locations. |
| `packaging/vjzero.png` | Original 128×128 application icon | Required. |
| `README.md`, `docs/*`, `.gitignore` | Documentation and safe repository hygiene | Required. |

`build.sh` is useful for rapid local compile. Keep a single tested build script, not multiple numbered experimental scripts. Keep tests only if their dependencies and expectations match the current source.

## 2. Installed Debian package

**Working installed package:** `vjzero_0.1.0~test3_arm64.deb`.

- `/usr/bin/vjzero`: ARM64 executable.
- `/usr/share/APPLaunch/applications/vjzero.desktop`: Gh0st home-screen launcher.
- `/usr/share/applications/vjzero.desktop`: standard desktop launcher.
- `/usr/share/icons/hicolor/128x128/apps/vjzero.png`: application icon.
- `/usr/share/doc/vjzero/README`: package notes.

The tested `test2` package depended on `libc6 (>= 2.38)`, `libegl1`, `libgcc-s1 (>= 3.0)`, `libgles2`, `libsdl2-2.0-0 (>= 2.0.12)` and `libstdc++6 (>= 6)`. `test3` repackaged that binary and updated launcher, permissions and package version. Confirm with `dpkg-deb -f` when releasing a new source build.

**Package build sequence** (on ARM64, not on GitHub Pages):

1. `g++` compiles source using `pkg-config --cflags --libs sdl2 glesv2 egl`.
2. `dpkg-shlibdeps` computes dependencies from the built ELF.
3. Stage files in a temporary Debian package root. Stage build metadata **outside** the package root or remove it before building.
4. Set directories `0755`, executable `0755`, normal files `0644`, owner `root:root`.
5. `dpkg-deb --build --root-owner-group` produces `vjzero_VERSION_arm64.deb`.
6. Check `dpkg-deb --info`, `dpkg-deb --contents`, then install with `sudo apt install ./PACKAGE.deb`.

**Known packaging mistakes already fixed in test3:** unwanted `buildmeta/debian/control` shipped in test2; package root had mode `0700`; `Exec=env SDL_VIDEODRIVER=...` was not recognised by Gh0st's app discovery; an older `/usr/share/APPLaunch/applications/vjzero.desktop` ran `spike --headless`.

## 3. User configuration and media

| Purpose | XDG path | Notes |
|---|---|---|
| Persistent app settings | `$XDG_CONFIG_HOME/vjzero/config.cfg` or `~/.config/vjzero/config.cfg` | `hdmi = 1`, `hdmi_width = 1280`, `hdmi_height = 720`, `hdmi_hz = 60` were confirmed. |
| Keyboard bindings | `~/.config/vjzero/keymap.cfg` | Device log reported 135 bindings. |
| Loop files | `$XDG_DATA_HOME/vjzero/loops/` or `~/.local/share/vjzero/loops/` | Device log reported 21 loops. Named sets may be subfolders. |
| Scene files | `~/.local/share/vjzero/scenes/` | Device log loaded 01–10, 17, 19, 20. |
| Mixes | `~/.local/share/vjzero/mixes/` | `default.mix` was **missing** in a direct-launch test; demo mix was used. |

`--dir PATH` is a legacy data-directory override. Verify any user-config overrides against the current source before documenting them as stable. **Do not commit** actual media, scenes, private configuration, or access tokens without deliberately curating examples and checking rights.

Suggested local checks:

```sh
find ~/.config/vjzero -maxdepth 1 -type f -printf '%f\n'
find ~/.local/share/vjzero -maxdepth 2 -type f -printf '%P\n' | head -50
grep -E '^hdmi(_width|_height|_hz)?[[:space:]]*=' ~/.config/vjzero/config.cfg
```

## 4. Runtime and output modes

- `--mode cardputer`: Cardputer LCD/keyboard, optional camera and HDMI.
- `--mode standalone`: intended for a standard ARM64 Pi, no required Cardputer LCD/keyboard; **not yet tested**.
- `--mode slave`: same executable and renderer under remote control; command API exists, but deterministic clock synchronisation is **not yet complete**.
- `--headless`: surfaceless/offscreen EGL, **not** an HDMI flag.
- `--web`: lightweight command server, default localhost port `8765`. `--web-lan` requires a strong token and trusted LAN; never expose directly to the internet.

HDMI hardware on tested Zero: `/dev/dri/card0` HDMI-A-1; LCD `/dev/dri/card1` SPI-1 and `/dev/fb_lcd`. HDMI worked at 1280×720, integer scale 4×, with no repeated EGL errors after adding the temporary kernel parameter. A busy four-layer benchmark reported 60.0 fps, frame 16.7 ms, GPU wait 10.3 ms, LCD read 3.2 ms, blit 0.8 ms, swap 0.7 ms.

The preferred 1920×1200 mode caused repeated `EGL_BAD_ALLOC` in `dri2_swap_buffers` despite visible output. SDL/KMSDRM did not reliably enumerate 720p as an exact SDL mode. The current fallback uses the boot-selected 720p mode. **Do not remove the temporary `video=HDMI-A-1:1280x720@60e` parameter until app-level modesetting has been tested without it.**

## 5. Gh0st lifecycle and permissions

- Confirmed runs as `pi` without sudo when launched directly.
- LCD, keyboard, camera, scenes, web, Fn+Tab switching and return were reported working.
- Gh0st launcher uses `/usr/share/APPLaunch/applications/`, with a direct `Exec=/usr/bin/vjzero --mode cardputer --web`.
- Do not grab evdev input exclusively or override Gh0st's long-Esc exit.
- Keep camera and GPU resources bounded when backgrounded.
- Official Gh0st `gh0st-app`, `gh0st-app-port` and `gh0st-app-audit` checks remain a release gate. Do not claim Store readiness yet.

## 6. Open technical items

**Before the next release:** source/package provenance; source-to-deb build script cleanup; Gh0st audit; installed launcher regression; real app-controlled HDMI modesetting; missing default mix and graceful absent-asset behaviour.

**Architecture:** one vjZero C++ executable/.deb for Cardputer and generic Pi; one vjZero Web application with Studio and Live modes. Studio prepares media and shows off-device. The device performs playback, local keyboard control and a minimal authenticated API. Slave accepts remote commands but renders locally.

**Later:** full show bundle manifest, clip IDs/hashes, scene authoring, multiple mixes, beat/clock sync and reconnect snapshots, 640×360 composition, WLED, MIDI, 8Encoder. 8Encoder direct I²C is paused after timeouts affected the shared keyboard bus.

## 7. Freeze / reproduce checkpoint

On the Cardputer, record these **before deleting any files**:

```sh
mkdir -p ~/vjzero-release-records
sha256sum ~/vjZero/vjzero_0.1.0~test3_arm64.deb /usr/bin/vjzero \
  > ~/vjzero-release-records/test3.sha256
cp /usr/share/APPLaunch/applications/vjzero.desktop \
  ~/vjzero-release-records/vjzero.desktop
cp /usr/share/applications/vjzero.desktop \
  ~/vjzero-release-records/vjzero-standard.desktop
cp ~/.config/vjzero/config.cfg ~/vjzero-release-records/config.cfg.private
cp ~/.config/vjzero/keymap.cfg ~/vjzero-release-records/keymap.cfg.private
```

**Do not commit `vjzero-release-records` to public GitHub** because it includes private configuration. Make a private backup, then remove or redact secrets before publishing documentation.

Tag the source repository only after verifying that its source, headers, icon and packaging scripts match the binary you intend to support. Suggested *provisional* tag: `v0.1.0-test3` with a note that this is a package checkpoint and that the source-to-binary provenance remains to be confirmed.
