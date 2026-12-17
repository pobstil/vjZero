# vjZero user guide

**Applies to the working `v0.1.0-test9h` development checkpoint.** Controls can be remapped using `keymap.cfg`. Treat this as an operating guide, not a promise that every hardware/output combination has been tested.

## 1. What vjZero does

vjZero mixes up to four video layers with clips, opacity, effects, scenes, transitions and musical tempo. On CardputerZero, the LCD and keyboard provide local performance control. An ARM64 Raspberry Pi can run the same application as a slave, following the Cardputer over Wi-Fi without needing a laptop or vjZero Web during a performance.

## 2. Start on CardputerZero

Open **vjZero** from the Gh0st home screen. The installed launcher uses:

```text
/usr/bin/vjzero --mode cardputer --web
```

The application loads your XDG settings and media. If HDMI is enabled, vjZero attempts HDMI output; if initialisation fails, the startup fallback can continue LCD-only. Do not assume live HDMI hot-plugging is supported.

### Common controls

| Action | Default control / behaviour |
|---|---|
| Stage scenes 1–10 | Number keys `1`–`0` |
| Stage scenes 11–20 | `Shift` + number keys |
| Take staged scene on next bar | `Enter` |
| Take immediately | `Shift+Enter` |
| Select clips | `Q`–`P` (other banks with modifier keys) |
| Layer/bank navigation | Fn + arrows (per keymap) |
| Guide and Settings | `Fn+H` |
| Switch away and return | `Fn+Tab` (Gh0st) |
| Exit through Gh0st | Hold Esc for the shell's exit action |

Random controls, opacity, effects and camera actions are defined by the installed keymap. Refer to the on-device guide rather than assuming an older mapping. Scene edits can target the staged cue rather than the live output; check the active view before adjusting layers.

## 3. Prepare media and scenes

Place prepared `.loop` files in:

```text
~/.local/share/vjzero/loops/
```

Scenes belong in `~/.local/share/vjzero/scenes/`; mixes belong in `~/.local/share/vjzero/mixes/`. If a default mix is absent, the application may use a demonstration mix. Video conversion remains a separate preparation workflow, such as Loopsmith; the device is primarily a player.

For master/slave use, **copy the same ordered loop library and compatible scenes to both devices**. The Cardputer's `CAMERA` input is device-specific and cannot be reproduced on a headless slave. Avoid camera-dependent scenes when identical output is required.

## 4. Configure a Pi Zero 2 W slave

Install the matching ARM64 `.deb` on the Pi. Start the slave with its authenticated local-network API:

```sh
vjzero --mode slave --web --web-lan --web-token 'YOUR_PRIVATE_TOKEN'
```

Use a strong token and a trusted private LAN. The API uses HTTP, not TLS. Do not expose port 8765 to the public internet. Keep tokens out of screenshots, terminal histories, Git and shared logs.

On CardputerZero, open Settings and configure:

- **Slave Control:** On
- **Slave Address:** Enter the Pi's IPv4 address
- **Slave Token:** Enter the matching token
- **Slave Link:** Shows command acknowledgements and errors, **not a continuous heartbeat**

Save and restart vjZero to apply connection changes. The token is stored separately in `~/.config/vjzero/slave.token` with restricted permissions. The current editor can show token characters while editing, so avoid entering secrets where the screen is visible to others.

### Check connectivity

From the Cardputer over SSH, using the Pi's actual address:

```sh
curl -sS --max-time 3 \
  -H "X-VJ-Token: $(cat ~/.config/vjzero/slave.token)" \
  http://SLAVE_IP:8765/api/status
```

This should return JSON including `live`, `cue`, `layers` and `effects`. Never share the token itself.

## 5. Perform with master and slave

1. Launch the slave and its API.
2. Launch vjZero from Gh0st on the Cardputer.
3. Check both have matching media and scenes.
4. Stage and take scenes on the Cardputer.
5. Adjust clips, opacity, effects and randomisation. The master forwards actions and can reconcile the resulting four-layer live state.
6. If the slave falls behind, compare `/api/status` on both devices before assuming the network or rendering is broken.

**Synchronisation expectation:** Coordinated musical performance, not frame-perfect video. The approximately 100 ms target is a design aim, not a verified guarantee. The slave continues rendering when the network is unavailable; automatic recovery and complete state reconciliation after reconnection are not yet guaranteed.

## 6. Check layer state

On the Cardputer:

```sh
curl -sS http://127.0.0.1:8765/api/status
```

On the slave (from the Cardputer):

```sh
curl -sS -H "X-VJ-Token: $(cat ~/.config/vjzero/slave.token)" \
  http://SLAVE_IP:8765/api/status
```

Compare `live`, each layer's `name`, `opacity`, `muted`, and `effects`. Values can differ temporarily during transitions or when the Cardputer uses `CAMERA`. Terminal logs may not show every parameter change; API status is the more useful check.

## 7. Troubleshooting

| Symptom | Check |
|---|---|
| Slave Link says NO RESPONSE | Confirm saved IP, token and port; restart after edits; test authenticated curl. |
| Scenes work, other controls differ | Compare actual API layer values. Confirm identical media ordering and allow the queued updates to finish. |
| HDMI black or fails | Verify display mode, cable and output settings. LCD fallback may still work. Do not change boot parameters casually. |
| Missing loops/scenes | Check XDG media directories and permissions. |
| Keyboard unavailable over SSH | Launch from Gh0st to receive its keyboard handoff. |
| Repeated scene transitions | Ensure no old Python follower is running alongside native forwarding. |
| Token entry problems | Check supported characters and `slave.token` permissions; use a private terminal to correct if necessary. |

## 8. Safe operating habits

- Preserve the latest known-good `.deb` before installing a test build.
- Avoid changing HDMI, I²C and other hardware configuration during a performance.
- Keep the slave on a trusted LAN with authentication enabled.
- Avoid running multiple controllers simultaneously.
- Record the version and observed behaviour when reporting a regression.

### 9. Test10a verification and compatibility

- Confirm both effect banks and the bottom-screen feedback after regenerating the keymap.
- Save and reload a scene using invert, posterize and strobe; confirm existing test9h scenes still load.
- For master/slave use, install compatible builds on both devices and compare `/api/status` after changing new effect values.
- Keep a known-working test9h package for rollback.
- This remains an experimental performance build; synchronization is musical rather than frame-perfect.
