# Analog inputs: Arduino Uno bridge and the E36 fuel level

The dash reads engine data from PT-CAN, but some sensors are analog only. The
fuel tank senders are the one that matters when the factory cluster is
removed. An **Arduino Uno R3** on USB samples six analog channels (A0–A5) and
streams them to the Pi. The dash turns channel A0 into a fuel level in liters.

```
tank senders ──► protection ──► Uno A0 ──USB──► Pi: ArduinoAnalogProvider ──► AnalogModel ──► FUEL gauge
```

| Piece | Where |
|---|---|
| Firmware | `firmware/analog-bridge/analog-bridge.ino` |
| Wire format and scaling math | `src/analog/analogscaling.h` |
| Serial reader | `src/analog/arduinoanalogprovider.cpp` |
| Damping, faults, liters | `src/analog/analogmodel.cpp` |
| Settings | Settings → Dashboard Layout → **FUEL**; `[Fuel]` in `dashboard.conf` |
| Bench simulator | `tools/analog-sim.py` |

## 1. The E36 fuel senders (verified facts)

- The E36 saddle tank has **two lever senders wired in series**, one per side.
- BMW TIS gives each side **~10 Ω ±2 empty** and **~231–269 Ω full**, depending
  on build date. The series pair therefore reads about **20 Ω empty to
  460–540 Ω full**. Calibrate each car on the car (section 5).
- The commonly quoted cluster-connected voltages (0.20 / 1.33 / 2.20 / 2.95 /
  3.53 V) fit a cluster pull-up of **~1.13 kΩ from ~11.5 V**. So with the
  cluster still connected, an open sender or a broken wire puts **~11–14 V**
  on the signal wire. The input protection below is mandatory.
- The connector pinout circulating online ("black 6-pin X271, pin 1
  brown/yellow = signal, pin 3 brown/black = return") is **not confirmed**.
  Check it against the wiring diagram for your car (ETM), or measure it, before
  cutting anything. With the ignition off and the cluster unplugged, the
  signal-to-return resistance should change smoothly as fuel is added.
- Tank capacity: most E36 sedans and coupes are listed at 65 L; 62 L also
  appears for some cars. The dash defaults to 62 L, and **TANK L** on the Fuel
  card changes it.

## 2. Wiring

### Cluster removed (recommended)

```
 Uno 5V ──[ 330 Ω 1 % ½ W ]──┬──[ 10 kΩ ]──┬── Uno A0
                             │             ├─|◄─ Uno 5V   (BAT54S, upper diode)
 sender signal ──────────────┘             ├─►|─ Uno GND  (BAT54S, lower diode)
                                           └──||── Uno GND (100 nF)
 sender return ───────────────────────────────── Uno GND
```

- Feed the pull-up from the **Uno's own 5V pin**. The divider and the ADC
  reference are then the same rail, so the reading is **ratiometric**: USB
  supply drift cancels out, and only the resistor's tolerance matters.
- 330 Ω gives about 0.28 V (empty) to 3.0 V (full) and at most ~14 mA. Any
  value from 200 to 500 Ω works if you set `PullupOhms` to match.
- Run the sender return to **Uno GND**, not a random chassis point. The
  cluster used to close this path; without a return the sender reads open.

### Factory cluster kept

Tap the signal wire without cutting it, through the same 10 kΩ, clamp and
100 nF network. **Do not fit the pull-up**: the cluster supplies it. Turn on
**FACTORY CLUSTER CONNECTED** on the Fuel card. The channel is then read as
absolute volts, using the Uno's measured 5 V rail (section 3). Also run a
ground wire from Uno GND to the sender return.

### Every channel (A0–A5)

Use the same 10 kΩ series resistor, BAT54S clamp to 5V/GND, and 100 nF to GND
on every input. Car wiring sees load-dump spikes, ignition noise and, in
cluster mode, battery-level voltages. The 10 kΩ series resistor limits clamp
current, and the 100 nF capacitor keeps the ADC source impedance low.

## 3. Flashing the firmware

On a laptop, use the Arduino IDE (board "Arduino Uno") or:

```bash
arduino-cli compile --fqbn arduino:avr:uno firmware/analog-bridge
arduino-cli upload  --fqbn arduino:avr:uno -p <port> firmware/analog-bridge
```

To check it, open a serial monitor at 115200 baud and send `?`. You should see
`#kab23-analog v1`, then lines like `A,12,4987,936,0,0,0,0,0*4C` at 20 a second
for about 2 s. Send `?` again for more.

**The bridge is silent until asked.** The dash sends `?` every 500 ms while it
is reading, and the sketch stops 2 s after the last one. With older firmware,
which streamed from power-on, a cold boot with the Uno plugged in froze the
whole Pi 3 B, WiFi included. Holding the Uno's `RESET` to `GND` during boot
avoided it, which pointed to the data sent at boot; the exact USB or kernel
mechanism is not known. **A Uno flashed with older firmware must be re-flashed.**
The new firmware sends nothing to an older dash, so update the dash first: the
new dash also reads the old firmware.

**Bandgap calibration (cluster mode only).** The 1.1 V reference used to
measure the 5 V rail varies by up to ±10 % between chips. Measure the 5V pin
with a multimeter (Vm) and read `vcc_mV` (the third field) from the stream
(Vr). Set `BANDGAP_MV = 1100 * Vm / Vr` in the sketch and flash it again.
Pull-up mode doesn't need this.

## 4. On the Pi

The car's device is a **Raspberry Pi 3 Model B**: its USB ports and Ethernet share
one `dwc_otg` controller, unlike a Pi 4.

`install.sh` does all of this; it is listed here for reference.

- It installs `qt6-serialport-dev`.
- It installs `/etc/udev/rules.d/99-race-dash-serial.rules`:
  - Genuine Arduino boards (USB vendor 2341 or 2a03), and CH340 Uno clones
    (vendor 1a86, `ttyUSB` only), get **`/dev/race-dash-analog`**. Newer WCH
    chips such as the CH343 also use vendor 1a86 but appear as `ttyACM`, and
    may be something else entirely, so they are left alone. Fit only one CH340
    device.
  - Any other `ttyACM*` device (the USB2CANFD) gets **`/dev/race-dash-can`**.
    `can0.service` now binds to that name instead of `/dev/ttyACM0`, because a
    genuine Uno is also a `ttyACM` device.
- The service runs with the `dialout` group so it can open the bridge.

Check with:

```bash
ls -l /dev/race-dash-*                   # both symlinks present
journalctl -u bmw-e46-dash | grep dash.analog
```

**The dash only looks for the bridge while the FUEL gauge is enabled.** With
it off, the dash never scans for or opens a serial port, so a car without an
Uno is unaffected. The card's **SENDER A0** row then says `ENABLE TO READ`.

With FUEL enabled and the Uno unplugged, the dash retries every 2 s, then
every 10 s after five misses. The SENDER row shows `BRIDGE NOT CONNECTED`
and the gauge shows `--` / `NO SIGNAL`. If a port opens but no valid line
arrives within 4 s, the log says why once (no bytes at all, or bytes that
don't parse), and the dash closes and retries the port. Retry details are
debug-level; to see them, start the dash with
`QT_LOGGING_RULES="dash.analog.debug=true"`.

## 5. Calibrating on the car

The default tables assume the sender resistance changes linearly with level.
A saddle tank rarely does, so measure your car:

1. Enable **FUEL** and leave the Settings → Dashboard Layout → FUEL card open.
   Its **SENDER A0** row is the live, undamped reading, e.g.
   `142 Ω · 1.48 V · 15.2 L`.
2. Run the tank down to the reserve light, or drain it. Note the Ω (pull-up
   mode) or V (cluster mode) with the car level and still.
3. Add fuel in known steps (5 or 10 L from a can) and note the reading after
   each step, until the tank is full.
4. Turn each reading into a fraction (`liters in tank / capacity`) and write
   the points into `~/.local/share/bmw-e46-dash/dashboard.conf`:

   ```ini
   [Fuel]
   TablePullup = "22:0, 98:0.25, 205:0.5, 340:0.75, 505:1"
   ```

   Use `TableCluster` with volts instead when the cluster is kept. Points can be
   in any order. A table with fewer than two valid points falls back to the
   default and logs a warning.
5. Restart the dash service. You can edit the file while the dash runs:
   saving a setting never overwrites the hand-edited keys (`Channel`,
   `PullupOhms`, `DampingSec`, the tables). The dash only reads them at
   startup.

Other `[Fuel]` keys: `Channel` (0–5 = A0–A5), `PullupOhms`, `DampingSec`
(default 10 s, against slosh), `TankCapacityLiters`, `LowWarningLiters`.

## 6. Behaviour

- **Damping.** A first-order filter with τ = `DampingSec` (default 10 s). A step
  is ~63 % shown after τ and settled after ~5τ. The first good reading after
  boot (or after a fault) is shown straight away, so the gauge never ramps up
  from 0 L and never flashes the low warning at start-up.
- **Low fuel.** The gauge pulses below **LOW WARNING L** and clears only 1 L
  above it, so slosh around the line can't flicker the alarm.
- **Faults.** These show as `--` plus a reason. A fault must last 500 ms before
  it is shown, so a single noisy frame doesn't blank the gauge. Clearing an
  `OPEN`/`SHORT` works the same way: the readings must stay good for 500 ms,
  so a loose connector keeps showing its fault instead of flickering. A bridge
  that comes back after `NO SIGNAL` is shown at once.

  | Reason | Meaning |
  |---|---|
  | `OPEN` | Pull-up mode: more than 1.5 × the highest calibrated Ω. Cluster mode: more than 0.8 V above the highest calibrated V. Usually a broken wire or a missing return. |
  | `SHORT` | Pull-up mode: under 5 Ω. The sender wire is grounded. |
  | `NO SIGNAL` | The bridge is unplugged, silent for more than 1 s, or, in cluster mode, reads ~0 V (cluster off). |

## 7. Simulating without hardware

```bash
# Dash with the built-in mock (drains 62 → 0 L over 5 min, ±3 % slosh):
./bmw-e46-dash --mock
MOCK_FUEL_LITERS=31 ./bmw-e46-dash --mock          # fixed level
MOCK_FUEL_FAULT=open ./bmw-e46-dash --mock         # or: short

# Real serial parser, fed by a simulated Uno on a pseudo-terminal:
python3 tools/analog-sim.py --liters 62,46.5,31,15.5,5,0 --hold 50
#   → prints "PTY: /dev/ttys00N" and the expected Ω / V / counts per level
DASH_ANALOG_PORT=/dev/ttys00N ./bmw-e46-dash --mock   # then enable FUEL in Settings
python3 tools/analog-sim.py --table-only --mode cluster   # just the expected values
```

Expected values (62 L tank, 330 Ω pull-up, default E36 tables):

| Liters | Sender Ω | A0 V (pull-up) | A0 V (cluster) |
|---:|---:|---:|---:|
| 0 | 20 | 0.28 | 0.20 |
| 15.5 | 145 | 1.50 | 1.33 |
| 31 | 270 | 2.21 | 2.20 |
| 46.5 | 395 | 2.68 | 2.95 |
| 62 | 520 | 3.01 | 3.53 |

(The pull-up volts assume a 4.92 V USB rail. They scale with the rail, while
the decoded Ω does not.)

## 8. Adding more analog sensors later

`AnalogModel` already keeps all six channels (`channelVolts(ch)`,
`channelValid(ch)`), and the wire format carries all six. A new sensor, such as
oil or water pressure on a 0.5–4.5 V transducer, needs only three things:

- a table and channel in config,
- a profile in `AnalogModel`, like the fuel one,
- a card in the dashboard.

The firmware and the protocol stay the same.
