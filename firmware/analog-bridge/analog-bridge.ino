// kab23 race dash — Arduino Uno R3 analog bridge
//
// Samples A0..A5 and streams them to the Raspberry Pi over USB serial so the
// dash can show analog sensors (fuel level first; oil/water pressure later).
// The Pi side is src/analog/arduinoanalogprovider.cpp; the wire format and
// every scaling formula live in src/analog/analogscaling.h — keep them in
// sync.
//
// SILENT UNTIL ASKED — the sketch transmits nothing, banner included, until the
// host sends '?', and stops again kRequestTimeoutMs after the last one. The
// dash repeats it every 500 ms while it wants data. Don't add any output
// outside that window: a Uno streaming while the Pi 3 B boots froze the whole
// Pi (dashboard and WiFi).
//
// Wire format, 115200 8N1, one line every 50 ms (20 Hz) while requested:
//
//     A,<seq>,<vcc_mV>,<c0>,<c1>,<c2>,<c3>,<c4>,<c5>*<XX>\n
//
//   seq     u16 rolling counter
//   vcc_mV  this board's 5 V rail, measured against the internal 1.1 V bandgap
//   cN      sum of 16 conversions of AN (0..16368) — 4 extra bits of
//           resolution and averaging over ~1 ms of noise
//   XX      XOR of every byte from 'A' up to (not including) '*', 2 hex digits
//
// When streaming starts it first prints "#kab23-analog v1". Opening the serial
// port resets a genuine Uno (DTR), so the Pi sees the banner on every connect.
// In a serial monitor, send '?' to get about 2 s of lines.
//
// Flash: Arduino IDE (Board: "Arduino Uno") or
//   arduino-cli board list                      # find the Uno's port first
//   arduino-cli compile --fqbn arduino:avr:uno firmware/analog-bridge
//   arduino-cli upload  --fqbn arduino:avr:uno -p <port> firmware/analog-bridge
// On the Pi use -p /dev/race-dash-analog, never a bare /dev/ttyACM0: the
// USB2CANFD CAN adapter is also a ttyACM device. Stop bmw-e46-dash first —
// the upload needs the port to itself.
//
// SIMULATION MODE — jumper D2 to GND (read at reset), or set FORCE_SIMULATION
// to true. The analog pins are ignored and A0 replays a scripted E36 fuel
// sequence (62 → 46.5 → 31 → 15.5 → 5 → 0 L, 50 s each, then 10 s open
// sender, then repeat; the sequence restarts each time streaming starts),
// encoded exactly as a 330 Ω pull-up wiring would read.
// This tests the USB serial link, the Pi's parser, the fuel model and the
// gauge with nothing connected to the Uno. The banner then reads
// "#kab23-analog v1 SIMULATION" and the on-board LED blinks once per second.
// Same sequence as tools/analog-sim.py.
//
// Wiring and input protection: docs/analog-inputs.md. Every input must have
// the 10 kΩ series resistor + clamp — with the factory cluster still fitted,
// an open fuel sender puts ~12 V on the tapped wire.

#include <Arduino.h>

// Bandgap calibration. The ATmega328P's 1.1 V reference is only ±10 % across
// chips. Only matters for absolute-volt channels (factory-cluster mode);
// pull-up channels are ratiometric and ignore vcc_mV. To calibrate: measure
// the 5V pin with a multimeter (Vm), read vcc_mV from the stream (Vr), then
// set BANDGAP_MV = 1100 * Vm / Vr and re-flash.
static const uint32_t BANDGAP_MV = 1100;

static const bool     FORCE_SIMULATION = false;
static const uint8_t  SIM_JUMPER_PIN   = 2;   // D2 → GND at reset = simulation

// Pre-computed A0 counts (sum of 16) for a 330 Ω pull-up and the default E36
// table (20 Ω empty … 520 Ω full, 62 L tank): counts = 16384 · R / (R + 330).
// Ratiometric, so independent of the real 5 V rail.
struct SimStep { uint16_t counts; uint16_t seconds; const char *label; };
static const SimStep SIM_STEPS[] = {
    { 10023, 50, "62.0 L"  },
    {  8926, 50, "46.5 L"  },
    {  7373, 50, "31.0 L"  },
    {  5001, 50, "15.5 L"  },
    {  2532, 50, "5.0 L"   },
    {   936, 50, "0.0 L"   },
    { 16368, 10, "OPEN"    },   // full scale: sender wire broken
};
static const uint8_t SIM_STEP_COUNT = sizeof(SIM_STEPS) / sizeof(SIM_STEPS[0]);

static const uint8_t  PINS[6]       = { A0, A1, A2, A3, A4, A5 };
static const uint8_t  OVERSAMPLE    = 16;
static const uint16_t PERIOD_MS     = 50;

static const char     REQUEST_BYTE       = '?';   // keep in sync with the Pi side
static const uint32_t kRequestTimeoutMs  = 2000;

static uint16_t seq = 0;
static uint32_t nextAt = 0;
static bool     simulate = false;
static uint8_t  simStep = 0;
static uint32_t simStepStartedAt = 0;
static bool     streaming = false;
static uint32_t lastRequestAt = 0;

static uint16_t readVccMv()
{
    // Measure the internal 1.1 V bandgap against AVcc: Vcc = 1.1 V * 1024 / ADC.
    ADMUX = _BV(REFS0) | _BV(MUX3) | _BV(MUX2) | _BV(MUX1);
    delay(2); // let the reference settle after switching the mux
    uint32_t sum = 0;
    for (uint8_t i = 0; i < 4; ++i) {
        ADCSRA |= _BV(ADSC);
        while (bit_is_set(ADCSRA, ADSC)) {}
        sum += ADC;
    }
    if (sum == 0)
        return 0;
    return static_cast<uint16_t>((BANDGAP_MV * 1024UL * 4UL) / sum);
}

static uint16_t readChannel(uint8_t pin)
{
    analogRead(pin); // discard: the S/H cap still holds the previous channel
    uint16_t sum = 0;
    for (uint8_t i = 0; i < OVERSAMPLE; ++i)
        sum += analogRead(pin);
    return sum;
}

static void announceSimStep()
{
    Serial.print(F("#sim step: A0 = "));
    Serial.println(SIM_STEPS[simStep].label);
}

void setup()
{
    analogReference(DEFAULT); // AVcc — same rail as the pull-up resistors
    pinMode(SIM_JUMPER_PIN, INPUT_PULLUP);
    pinMode(LED_BUILTIN, OUTPUT);
    delay(5);
    simulate = FORCE_SIMULATION || digitalRead(SIM_JUMPER_PIN) == LOW;

    Serial.begin(115200); // nothing is printed until the host asks
}

static void startStreaming(uint32_t now)
{
    streaming = true;
    nextAt = now;
    Serial.println(simulate ? F("#kab23-analog v1 SIMULATION") : F("#kab23-analog v1"));
    if (simulate) {
        simStep = 0;
        simStepStartedAt = now;
        announceSimStep();
    }
}

void loop()
{
    const uint32_t now = millis();
    if (simulate)
        digitalWrite(LED_BUILTIN, (now / 500) % 2);

    while (Serial.available() > 0) {
        if (Serial.read() != REQUEST_BYTE)
            continue;
        lastRequestAt = now;
        if (!streaming)
            startStreaming(now);
    }
    if (streaming && now - lastRequestAt > kRequestTimeoutMs)
        streaming = false;
    if (!streaming)
        return;

    if (static_cast<int32_t>(now - nextAt) < 0)
        return;
    nextAt += PERIOD_MS;
    if (static_cast<int32_t>(now - nextAt) > static_cast<int32_t>(PERIOD_MS))
        nextAt = now + PERIOD_MS; // fell behind (shouldn't happen) — don't burst

    const uint16_t vcc = readVccMv();
    uint16_t c[6];
    if (simulate) {
        if (now - simStepStartedAt >= SIM_STEPS[simStep].seconds * 1000UL) {
            simStep = (simStep + 1) % SIM_STEP_COUNT;
            simStepStartedAt = now;
            announceSimStep();
        }
        c[0] = SIM_STEPS[simStep].counts;
        for (uint8_t i = 1; i < 6; ++i)
            c[i] = 0;
    } else {
        for (uint8_t i = 0; i < 6; ++i)
            c[i] = readChannel(PINS[i]);
    }

    char line[80];
    const int n = snprintf(line, sizeof(line), "A,%u,%u,%u,%u,%u,%u,%u,%u",
                           seq, vcc, c[0], c[1], c[2], c[3], c[4], c[5]);
    uint8_t cs = 0;
    for (int i = 0; i < n; ++i)
        cs ^= static_cast<uint8_t>(line[i]);
    Serial.print(line);
    Serial.print('*');
    if (cs < 0x10)
        Serial.print('0');
    Serial.println(cs, HEX);
    ++seq;
}
