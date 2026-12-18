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

1. Subscribe to `fd02` (plus, for diagnostics, any other notifiable
   characteristic of 0xFD00), read the battery from `fd04`.
2. Write the Performance Mode check (CFG-VALGET) to `fd01` and wait up to 2 s.
   The reply is logged only: the Dragy did not answer it on the bench.
3. Write Four-GNSS (needed on every connection) and set `[Dragy] RateHz`
   (10/20/25, default 25).
4. Wait 1.5 s, then count NAV-PVT for 5 s. At ≥ 80 % of the target rate the
   handshake is done.
5. Below that: write the Performance Mode activation, wait 0.5 s, disconnect,
   wait 45 s, reconnect, and start again. After 2 activations the dash
   carries on at the rate the device gives.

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

1. Switch Settings → Integrations → DRAGY on. Expect: `Found DRGLT…`, a
   `services:` line, one `characteristic …` line per characteristic of
   0xFD00, `Notifications enabled — MTU n`, and `also subscribing to …` for
   any other notifiable characteristic (the doc lists only 4 of 5).
2. `Dragy → Performance Mode detect <hex>`, then either `Performance Mode
   reply …` or `no Performance Mode reply within 2 s`. Informational only:
   the first bench run never got a reply on fd02.
3. `Four-GNSS`, `rate set 25 Hz`, then after ~6.5 s `NAV-PVT at <x> Hz`.
   At ≥ 20 Hz: `target 25 Hz reached`, `streaming`. Below: activation, a 45 s
   gap, a reconnect and another measurement (at most 2 activations per run).
   `ACK-ACK for 06/8a` lines confirm a configuration command was taken.
4. Diagnostics to send back when something is off: `Dragy fd02 raw:` (3 s
   after each command), `Dragy notify on …` (other characteristics),
   `unhandled UBX …`, `ACK-NAK`, `GATT error`.
5. Status bar: `DRAGY`, satellites, battery %. Settings → Time → SYNC FROM
   GPS works.
6. Switch back to RACEBOX; it reconnects with no restart.
