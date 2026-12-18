# GPS integrations (RaceBox, Dragy)

The dash takes GPS data (position, ground speed, fix, satellites, UTC time,
and G-force when the device has an IMU) from a BLE GPS. One integration runs at
a time, or none. Pick it in **Settings → Integrations**: one row per device,
with its name on the left and a toggle on the right. Turning one on turns the
other off. The choice is stored as `[Gps] Integration` (`racebox` / `dragy` /
`none`) in `dashboard.conf`.

Defaults:

- **Brand-new device** (no `dashboard.conf` yet): both toggles off
  (`Integration = none` in the generated config). No GPS is scanned for until
  one is switched on.
- **Existing config without `[Gps]`** (a car upgraded from before this
  setting): RaceBox on, as before.

Any toggle change is saved straight away and kept across restarts.

## What the dash uses GPS for

| Data | Used by |
|---|---|
| fix, satellites | status bar, lap timer arming, nearest-track detection |
| lat / lon | finish-line and sector gates, lap path, live delta, session map, uplink |
| ground speed | speed fallback when MK60 wheel speeds are stale (`CanDataModel::setSpeed`), "parked" gate for track detection |
| UTC date/time | Settings → Time → SYNC FROM GPS |
| G-force (IMU) | session MAX G, cloud uplink `gx/gy/gz` |
| battery | status bar |

## Device comparison

| | RaceBox Mini (BLE protocol rev 9) | Dragy DRGLT (BLE Open Protocol v0.1) |
|---|---|---|
| Discovery | name `RaceBox Mini …` | name `DRGLT…` or service `0xFD00` |
| Data | Nordic UART TX notify, UBX `FF/01` (80 B) | `fd02` notify, standard UBX `NAV-PVT 01/07` (92 B) |
| Speed field | payload offset 48 | payload offset 60 (gSpeed) |
| Rate | 25 Hz | 10 Hz default; 25 Hz after Performance Mode |
| Setup on connect | none | Performance Mode check, Four-GNSS, rate (see below) |
| IMU / G-force | yes | **none**: G is reported as unavailable |
| Battery | in every packet, with charging bit | `fd04` read, polled every 60 s; no charging state |
| AGPS | n/a | not used (needs internet; only speeds up the cold start) |

### Gaps when running on Dragy

- **No G-force.** `raceBoxModel.hasImu` is false. Saved sessions leave out
  `maxLatG/maxLonG` (the summary shows `--`), and the uplink sends `gx/gy/gz`
  as `null`. G is never derived from GPS.
- **No charging indicator**, and the battery chip only appears once the
  first `fd04` read has answered.
- **First connection takes about a minute** if the device isn't in Performance
  Mode yet. The status bar shows `CONFIGURING` meanwhile.

## Dragy connection sequence (`DragyProvider`)

1. Subscribe to `fd02`, read the battery from `fd04`.
2. Write the Performance Mode check (CFG-VALGET) to `fd01` and wait up to 2 s.
3. Not in Performance Mode: write the activation, wait 0.5 s, disconnect,
   wait 45 s, reconnect, and check again. After 2 failed attempts the dash
   carries on at the default 10 Hz.
4. Write Four-GNSS (needed on every connection).
5. Read the measurement rate and set `[Dragy] RateHz` (10/20/25, default 25)
   if it differs.

NAV-PVT samples are forwarded throughout. GPS works at 10 Hz while steps 2–5
run.

`dashboard.conf`:

```ini
[Gps]
Integration = none        ; racebox | dragy | none (new devices: none)

[Dragy]
DeviceName = DRGLT        ; BLE name prefix
RateHz = 25               ; 10 | 20 | 25
```

## Mock mode

`--mock` simulates whichever integration is selected. The Dragy mock streams at
25 Hz with no IMU, reports a 72 % battery out of band, and shows `CONFIGURING`
for 3 s on start.

## Bench checklist (first Dragy test on the Pi)

```bash
journalctl -u bmw-e46-dash -f | grep dash.racebox
```

1. Switch Settings → Integrations → DRAGY on. Expect: `Found DRGLT…`,
   `Notifications enabled — MTU n`.
2. Expect `Dragy: Performance Mode reply …` (or `no Performance Mode reply`),
   then on first use the activation, a 45 s gap and a reconnect.
3. Expect `Four-GNSS`, `rate read`, `rate … Hz → setting 25 Hz` (or `already
   25 Hz`), then `Dragy: streaming`. `command accepted (ACK-ACK) for 06/8a`
   lines confirm the device took a configuration command; `ACK-NAK` or
   `GATT error` lines mean it did not.
4. `Dragy UBX frames last 30 s: 01/07:750 …` confirms NAV-PVT at about 25 Hz.
   Other class/IDs listed there are messages the device also sends; they are
   ignored. If `01/07` is missing, the device streams something else and the
   decoder needs extending.
5. Status bar: `DRAGY`, satellites, battery %. Settings → Time → SYNC FROM
   GPS works.
6. Switch back to RACEBOX; it reconnects with no restart.
