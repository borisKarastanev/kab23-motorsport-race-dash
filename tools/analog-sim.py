#!/usr/bin/env python3
"""Simulate the Arduino analog bridge on a pseudo-terminal.

Emits exactly the firmware's wire format (firmware/analog-bridge) for a chosen
list of fuel levels, so the dash's real serial provider, parser and fuel model
can be exercised end to end without an Arduino or a car:

    python3 tools/analog-sim.py --liters 0,15.5,31,46.5,62 --mode pullup
    # prints e.g.  PTY: /dev/ttys007
    DASH_ANALOG_PORT=/dev/ttys007 ./bmw-e46-dash --mock

Each level is held for --hold seconds (default 20 s: two damping time
constants plus margin) and the expected sender ohms / volts / ADC counts are
printed, so the dash reading can be checked against them. Mirrors the
conversions in src/analog/analogscaling.h — keep the two in sync.

Like the firmware, it sends nothing until the host asks with '?', and stops
2 s after the last request.

--table-only prints the level -> electrical table and exits (no pty).
"""
import argparse
import os
import select
import sys
import time

FULL_SCALE = 1024 * 16
MAX_COUNT = 1023 * 16
CHANNELS = 6
REQUEST_TIMEOUT_S = 2.0

DEFAULT_PULLUP_TABLE = "20:0, 520:1"
DEFAULT_CLUSTER_TABLE = "0.20:0, 1.33:0.25, 2.20:0.5, 2.95:0.75, 3.53:1"


def parse_table(text):
    pts = []
    for entry in text.split(","):
        if ":" not in entry:
            continue
        x, y = entry.split(":")
        pts.append((float(x), min(1.0, max(0.0, float(y)))))
    pts.sort()
    return pts


def inverse_interpolate(table, y):
    for (x0, y0), (x1, y1) in zip(table, table[1:]):
        if min(y0, y1) <= y <= max(y0, y1):
            if y1 == y0:
                return x0
            return x0 + (x1 - x0) * (y - y0) / (y1 - y0)
    return table[0][0] if abs(y - table[0][1]) < abs(y - table[-1][1]) else table[-1][0]


def clamp_counts(c):
    return max(0, min(MAX_COUNT, int(round(c))))


def level_to_counts(liters, args):
    """Returns (counts, ohms or None, volts) for a fuel level."""
    fraction = max(0.0, min(1.0, liters / args.capacity))
    if args.mode == "pullup":
        ohms = inverse_interpolate(parse_table(args.table or DEFAULT_PULLUP_TABLE), fraction)
        ratio = ohms / (ohms + args.pullup)
        counts = clamp_counts(ratio * FULL_SCALE)
        return counts, ohms, ratio * args.vcc / 1000.0
    volts = inverse_interpolate(parse_table(args.table or DEFAULT_CLUSTER_TABLE), fraction)
    counts = clamp_counts(volts * 1000.0 / args.vcc * FULL_SCALE)
    return counts, None, volts


def encode_line(seq, vcc_mv, counts):
    body = "A,%d,%d,%s" % (seq & 0xFFFF, vcc_mv, ",".join(str(c) for c in counts))
    cs = 0
    for ch in body.encode("ascii"):
        cs ^= ch
    return "%s*%02X\r\n" % (body, cs)


def wait_for_request(master, last_request, timeout):
    """Waits up to `timeout` for input; returns the time of the last '?' seen."""
    if select.select([master], [], [], timeout)[0]:
        if b"?" in os.read(master, 256):
            return time.monotonic()
    return last_request


def print_table(levels, args):
    print("mode=%s capacity=%.1f L pullup=%.0f ohm vcc=%d mV channel=A%d"
          % (args.mode, args.capacity, args.pullup, args.vcc, args.channel))
    print("%8s %8s %8s %8s" % ("liters", "ohms", "volts", "counts"))
    for liters in levels:
        counts, ohms, volts = level_to_counts(liters, args)
        print("%8.1f %8s %8.3f %8d" % (liters, "-" if ohms is None else "%.1f" % ohms, volts, counts))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--liters", default="0,5,15.5,31,46.5,62",
                    help="comma-separated fuel levels to step through")
    ap.add_argument("--hold", type=float, default=20.0, help="seconds per level")
    ap.add_argument("--mode", choices=["pullup", "cluster"], default="pullup")
    ap.add_argument("--capacity", type=float, default=62.0)
    ap.add_argument("--pullup", type=float, default=330.0, help="pull-up resistor, ohms")
    ap.add_argument("--vcc", type=int, default=4920, help="reported Uno 5V rail, mV")
    ap.add_argument("--channel", type=int, default=0, help="fuel channel (0 = A0)")
    ap.add_argument("--table", default="", help="calibration table override")
    ap.add_argument("--fault", choices=["", "open", "short"], default="")
    ap.add_argument("--loop", action="store_true", help="repeat the level list forever")
    ap.add_argument("--table-only", action="store_true", help="print the expected values and exit")
    args = ap.parse_args()

    levels = [float(x) for x in args.liters.split(",") if x.strip()]
    print_table(levels, args)
    if args.table_only:
        return 0

    master, slave = os.openpty()
    print("PTY: %s" % os.ttyname(slave), flush=True)
    print("Run: DASH_ANALOG_PORT=%s ./bmw-e46-dash --mock" % os.ttyname(slave), flush=True)

    seq = 0
    last_request = None
    streaming = False
    try:
        while True:
            for liters in levels:
                counts, ohms, volts = level_to_counts(liters, args)
                if args.fault == "open":
                    counts = MAX_COUNT
                elif args.fault == "short":
                    counts = 0
                print("-> %.1f L  (%s, %.3f V, %d counts) for %.0f s"
                      % (liters, "cluster" if ohms is None else "%.1f ohm" % ohms, volts, counts, args.hold),
                      flush=True)
                end = time.monotonic() + args.hold
                while time.monotonic() < end:
                    last_request = wait_for_request(master, last_request, 0)
                    asked = (last_request is not None
                             and time.monotonic() - last_request <= REQUEST_TIMEOUT_S)
                    if asked:
                        frame = [0] * CHANNELS
                        frame[args.channel] = counts
                        if not streaming:
                            os.write(master, b"#kab23-analog v1\r\n")
                        os.write(master, encode_line(seq, args.vcc, frame).encode("ascii"))
                        seq += 1
                    streaming = asked
                    time.sleep(0.05)
            if not args.loop:
                break
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
