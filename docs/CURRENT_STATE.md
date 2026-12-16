# vjZero technical current state

**Checkpoint:** `v0.1.0-test9h`, 16 December 2026. Working development baseline reported merged into GitHub `main` and tagged. The repository, not historical ZIP candidates, is the source of truth. No remote Git push was performed by this documentation update.

## Architecture

**One C++ player** (`src/spike.cpp` and three headers) supports:

- `--mode cardputer`: CardputerZero LCD, keyboard, optional camera and HDMI; local performance master.
- `--mode standalone`: generic ARM64 Pi rendering without Cardputer hardware.
- `--mode slave`: independent rendering with a remote HTTP control API.

**vjZero Web** remains a separate Studio + Live prototype for show preparation and optional multi-device control. It is not needed for Cardputer-to-slave operation.

## Tested results and their boundaries

| Area | Evidence | Qualification |
|---|---|---|
| ARM64 build | Debian 13 ARM64 Docker builds on M3 Mac; `.deb` installed on both Pis | Exact reproducibility of tagged binary not independently checked |
| Cardputer | LCD, keyboard, scenes, camera and Gh0st lifecycle reported working | Official complete Gh0st audit still a release task |
| HDMI | 720p60 achieved; later with/without display and without kernel override reported working | Full display-mode and EGL error regression deferred |
| Slave | Pi Zero 2 W standalone/slave startup and API scene commands work | HDMI on slave not tested without adapter |
| Native forwarding | Scene stage/take, clip/opacity/effects and random-state reconciliation observed | Complete long-run and reconnect reliability not established |
| Slave settings | IP and token keyboard entry; token visible while editing, saved privately | Restart needed to apply settings; supported token characters limited |
| HTTP diagnostics | Master action acknowledgment/failure logs and slave remote-action logs observed | Slave Link is last-command health, not a heartbeat |
| Musical sync | Coordinated scene changes acceptable in user testing | No guaranteed 100 ms skew or frame sync |

## Source inventory

- `src/spike.cpp`: renderer, LCD/keyboard, scenes, effects, camera, settings, web action handling.
- `src/vjzero_web.h`: embedded HTTP server and legacy web UI.
- `src/vjzero_runtime.h`: mode and device detection.
- `src/vjzero_slave_forward.h`: bounded asynchronous HTTP forwarding worker.
- `build.sh`, `packaging/build-deb.sh`, `packaging/vjzero.desktop`, `packaging/vjzero.png`, `Dockerfile`.

The current Git branch history was consolidated into `main` at test9h. Preserve tag `v0.1.0-test9h` and the matching working `.deb` before future changes.

## Paths and packaging

| Purpose | Location |
|---|---|
| Executable | `/usr/bin/vjzero` |
| Gh0st launcher | `/usr/share/APPLaunch/applications/vjzero.desktop` |
| Standard desktop launcher | `/usr/share/applications/vjzero.desktop` |
| Icon | `/usr/share/icons/hicolor/128x128/apps/vjzero.png` |
| Settings | `~/.config/vjzero/config.cfg` |
| Keymap | `~/.config/vjzero/keymap.cfg` |
| Token | `~/.config/vjzero/slave.token` (mode 0600) |
| Media | `~/.local/share/vjzero/loops/` |
| Scenes | `~/.local/share/vjzero/scenes/` |
| Mixes | `~/.local/share/vjzero/mixes/` |

Example non-secret config:

```ini
slave_enabled = 1
slave_host = 192.168.1.26
slave_port = 8765
```

The address above is **an example from testing**, not a portable default. Do not commit private runtime config or tokens.

## HTTP / control

The slave API is typically port 8765 and must be explicitly exposed to the trusted LAN with token authentication. The master forwards performance actions asynchronously and can publish absolute layer-state changes to avoid independent random results. Scene, cue and live state must remain distinct. The current worker has bounded queueing and diagnostic counters; failed actions may be dropped. Avoid two simultaneous controllers.

## Known limitations

1. No robust reconnect heartbeat or guaranteed snapshot on reconnection.
2. Layer snapshots are sequential commands, not atomic transactions; large updates can take time.
3. No media/show manifest hashes; ordered clip libraries must match. `CAMERA` is Cardputer-specific.
4. Slave Link is not a continuous authenticated health indicator.
5. Musical timing is approximate; frame-accurate sync is explicitly out of scope.
6. Full HDMI hotplug and cross-display error handling not guaranteed.
7. Studio preview, scene/mix export format compatibility and show deployment are experimental.
8. 8Encoder integration remains paused after I²C stability issues; WLED and higher-resolution work deferred.

## Release checklist

- [ ] Fresh Docker build from `main` and package inspection
- [ ] Cardputer: LCD, keyboard, camera, Gh0st switch/exit, HDMI fallback
- [ ] Slave: authenticated API, scene take, random-all, layer reconciliation
- [ ] Disconnect/reconnect and command-loss test
- [ ] Compare full effects and layer state on both devices
- [ ] Audit Gh0st package/lifecycle and ensure no secrets in Git
- [ ] Tag next validated version only after tests

See `docs/NEXT_DEVELOPMENT.md` for prioritised handover.
