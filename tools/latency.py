#!/usr/bin/env python3
"""Wake latency from racetrack CSVs: how long from the wake edge until the cluster saw it.

    tools/latency.py [--min-delay NS] results/run1.csv [results/run2.csv ...]

For every shot with result OK and a pi_delay_ns value:

    latency_ns = pi_delay_ns - delay_ns

pi_delay_ns is measured on the Pi with ClockCycles(): wake-seen time minus marker-high time.
delay_ns is how long the external injector waited after seeing the marker before pulling GPIO27.
So the latency is everything except the programmed delay: the marker write reaching the injector
through RP1, the injector's own overhead (about 5 cycles, ~40 ns), and the wake edge coming back
through RP1, PCIe MSI-X, the GIC, the kernel and the scheduler to the cluster thread. Nothing is
subtracted for the injector part.

Where "wake seen" is taken differs by mode, so the two modes measure slightly different paths:
  naive  t_wake is stamped in the interrupt thread after InterruptWait() returns, the GPIO27 edge
         is confirmed and acknowledged (RP1 register accesses): interrupt -> interrupt thread
         (priority 30).
  fixed  t_wake is stamped in the main thread after MsgReceive() returns the wake pulse and the
         edge is confirmed (acknowledged after the stamp): interrupt -> pulse -> main thread
         (priority 20).
Compare the modes knowing that fixed includes the pulse delivery to the main thread.

Caveat for fixed: a wake that arrives before the main thread is back in MsgReceive() (still in the
sleep-entry phases, gap1 + gap2, ~20 us by default) waits queued as a pulse, so its "latency"
includes that wait. Use --min-delay to keep only shots whose delay is past the sleep entry, where
the number is the interrupt-to-thread path alone. In naive the interrupt thread is always waiting.

Prints, per mode over all files: count, min, median, p99 (nearest rank), max, in ns.
Python 3 standard library only.
"""
import argparse
import csv
import math
import statistics
import sys


def percentile(sorted_values, p):
    """Nearest-rank percentile of an ascending list."""
    rank = max(1, math.ceil(p / 100 * len(sorted_values)))
    return sorted_values[rank - 1]


def read_latencies(paths, min_delay_ns):
    by_mode = {}
    skipped = 0
    for path in paths:
        with open(path, newline="") as f:
            for row in csv.DictReader(l for l in f if not l.startswith("#")):  # racetrack's run header
                if (row.get("result") != "OK" or not (row.get("pi_delay_ns") or "").strip()
                        or int(row["delay_ns"]) < min_delay_ns):
                    skipped += 1
                    continue
                latency = int(row["pi_delay_ns"]) - int(row["delay_ns"])
                by_mode.setdefault(row["mode"], []).append(latency)
    return by_mode, skipped


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("csv", nargs="+", help="racetrack CSV (shot,delay_ns,mode,result,pi_delay_ns,injector)")
    parser.add_argument("--min-delay", type=int, default=0, metavar="NS",
                        help="only shots with delay_ns >= NS (default 0: all)")
    args = parser.parse_args()

    by_mode, skipped = read_latencies(args.csv, args.min_delay)
    if not by_mode:
        print("no rows with result OK and pi_delay_ns", file=sys.stderr)
        return 1
    print(f"{'mode':<6} {'count':>6} {'min_ns':>8} {'median_ns':>10} {'p99_ns':>8} {'max_ns':>8}")
    for mode in sorted(by_mode):
        values = sorted(by_mode[mode])
        print(f"{mode:<6} {len(values):>6} {values[0]:>8} {statistics.median(values):>10.0f} "
              f"{percentile(values, 99):>8} {values[-1]:>8}")
    print(f"({skipped} rows skipped: result not OK, no pi_delay_ns, or delay_ns < {args.min_delay})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
