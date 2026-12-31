# Displays

The UI is laid out for 800×480 and scaled to whatever panel is connected
(`qml/main.qml`), so a new panel only needs the right video mode and rotation.

| Screen | Connection | Install command |
|---|---|---|
| Raspberry Pi 7" Touchscreen, 800×480 | DSI | `./install.sh` |
| Raspberry Pi Touch Display 2, 720×1280 portrait | DSI | `DASH_ROTATION=90 ./install.sh`, or `270` if mounted the other way up |
| DFRobot DFR0506 7", 1024×600 | HDMI + USB | `DASH_DISPLAY=dfr0506 ./install.sh` |

Reboot afterwards. The choice is remembered: in-app updates don't change it.

- `DASH_ROTATION` is `0`, `90`, `180` or `270`, clockwise. For an upside-down
  DFR0506 use `DASH_DISPLAY=dfr0506 DASH_ROTATION=180 ./install.sh`.
- To go back to an official panel, use `DASH_DISPLAY=default`, plus
  `DASH_ROTATION` if that panel needs it. Switching screens clears the old
  rotation; rerunning the command for the same screen keeps it.

## DFRobot DFR0506

- **Video:** HDMI to the Pi's port next to USB-C (HDMI0). Connect the panel
  before running `install.sh`, which detects the port in use.
- **Touch and power:** the panel's Micro-USB to a Pi USB port. Touch needs no
  driver.
- **Power budget:** the panel is specified at up to 1.2 A, about what all of the
  USB ports of a Pi 3 B (the car's device) or a Pi 4 can supply together, and the CAN adapter and the Uno share
  that. If `vcgencmd get_throttled` isn't `0x0` or touch is unreliable, give
  the panel its own 5 V supply while keeping the USB data connection to the Pi.
- **Brightness:** the control on the back of the panel. Settings → Display has
  no slider for it. If a slider does appear, an official panel is still
  attached and the slider dims that one.
- **Refresh rate:** DFRobot specifies 43 Hz and advises against 60 Hz, so the
  installer selects only the resolution and leaves the timing to the panel.
- Don't add the `hdmi_cvt` / `hdmi_mode` lines from DFRobot's wiki to
  `config.txt`: the KMS driver ignores them.

### Checking it on the Pi

```bash
cat /sys/class/drm/card*-HDMI-A-*/status      # one should say "connected"
cat /sys/class/drm/card*-HDMI-A-*/modes       # should list 1024x600
systemctl show bmw-e46-dash -p Environment    # includes QT_QPA_EGLFS_KMS_CONFIG
vcgencmd get_throttled                        # 0x0 = no undervoltage
```

To see the mode and refresh rate Qt picked, stop the service and run it by hand:

```bash
sudo systemctl stop bmw-e46-dash
QT_QPA_PLATFORM=eglfs QT_QPA_EGLFS_INTEGRATION=eglfs_kms \
QT_QPA_EGLFS_KMS_CONFIG=/etc/race-dash/kms-dfr0506.json \
QT_LOGGING_RULES='qt.qpa.eglfs.kms=true' bin/bmw-e46-dash --kiosk
```

If 1024x600 isn't listed, Qt falls back to the panel's preferred mode.
