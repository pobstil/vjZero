# vjZero next-development handover

**Resume from:** `main`, tagged `v0.1.0-test9h` (16 December 2026). The user has merged the working branch and cleaned up older Git branches. Preserve the tagged `.deb` and current private show/config data.

## Product direction

vjZero is a lo-fi performance instrument, not a frame-accurate video wall. One C++ player runs on CardputerZero and ARM64 Pi; one separate vjZero Web app handles Studio preparation and optional Live control. Cardputer should remain fully usable without a browser. Approximate musical coordination is acceptable; avoid overbuilding distributed clock sync.

## Most recent verified milestone

Native master/slave forwarding works on the Cardputer through Gh0st with the Pi Zero 2 W as slave. Scene stage/take, clip/opacity/effect forwarding, random-state reconciliation, visible token entry and remote-action logs have been reported working. The user tagged the resulting baseline as test9h. This is a **working development checkpoint**, not a fully audited release.

## Recommended next increments (in order)

### 1. Connection recovery and honest status

Implement an authenticated `/api/status` heartbeat in the background worker every ~2 seconds, distinct from command acknowledgement. Report OFF, CONNECTING, CONNECTED, AUTH FAILED, OFFLINE and ERROR. On reconnect, send a bounded current-state snapshot **once**, not a replay of stale take commands. Verify after 10–30 seconds of Wi-Fi loss and reconnect. Preserve local playback.

### 2. Efficient reconciliation

Replace ~dozens of per-parameter HTTP requests with a versioned state snapshot endpoint, validating clip indices, layer count, scene/cue target and show identity. Apply coherently on the renderer thread. Add explicit sequence numbers and idempotency for absolute state; never blindly retry toggles or scene takes. Check that random-all produces matching clip, opacity and full effects arrays across all four layers.

### 3. Show identity and deployment

Define a lightweight manifest with stable clip IDs, filenames, hashes, scene definitions and mix entries. Validate that both devices have the same show before arming slave control. Provide a simple copy/verify workflow, not a complex fleet manager. Keep personal media out of public Git.

### 4. vjZero Web Studio

Develop offline four-layer video preview and scene/mix authoring. Preserve the existing multi-device Live prototype. Validate `.scene` and `.mix` exports against the actual C++ parsers before promising device-ready bundles. Web is optional during performances.

### Later / deferred

- HDMI hotplug, higher resolutions and advanced output management.
- WLED, MIDI, 8Encoder (I²C investigation paused), complex timelines.
- Frame-perfect synchronisation, genlock, sub-10 ms timing, elaborate clock daemons.

## Workflow

```sh
git switch main
git pull --ff-only origin main
git switch -c next-focused-change
# edit, then build using Docker on M3 Mac
docker run --rm --platform linux/arm64 -v "$PWD:/workspace" \
  -w /workspace vjzero-builder \
  sh -c 'VERSION=0.1.0~test10 ./packaging/build-deb.sh'
```

Use a new version for each candidate. Inspect `.deb`, copy to both Pis, test, commit, merge and tag only after validation. Never modify a working device build solely to test speculative functionality. Keep changes focused and fully buildable.

## First test next session

1. Confirm `git status` clean and `v0.1.0-test9h` exists.
2. Confirm both devices' installed versions and back up the working `.deb`.
3. Start slave authenticated LAN API; launch Cardputer from Gh0st.
4. Record current master/slave `/api/status` and `Slave Link` counters.
5. Disconnect slave Wi-Fi for 15 seconds, change master scene, reconnect.
6. Observe whether slave catches up. **Expected limitation:** automatic recovery is not yet guaranteed. Use this as baseline evidence before implementing a heartbeat/snapshot.

## Critical cautions

- Keep token in `~/.config/vjzero/slave.token` with mode 0600; never commit or print it.
- `Slave Link` counters describe prior commands, not live connectivity.
- Same clip names do not prove matching media bytes or scene definitions.
- The Cardputer's CAMERA input cannot be reproduced on the headless slave.
- The tested 100 ms musical-sync goal is a preference, not a measured guarantee.
- The GitHub source tree is authoritative; historical Copilot patch ZIPs are not.
