#!/usr/bin/env python3
"""Measure marker -> wake delays from a logic analyzer capture (racetrack -I pio -K).

Input: sigrok CSV export with two logic columns, marker then wake, e.g.
    sigrok-cli -i pio-cal.sr -O csv > pio-cal.csv
(sigrok-cli 0.7.2's VCD export lost every wake edge of such a capture, so this reads CSV.)

Pairs every marker rising edge with the next wake falling edge within 40 us, groups the delays
by the nearest requested delay of racetrack -K, and compares each group mean with
(N + 4) x 5 ns + 2.5 ns, the PIO program's expected mean. Also prints the wake pulse widths.
"""
import argparse
import bisect

REQUESTED = (0, 1000, 5000, 10000, 15000, 20000, 30000)


def expected_mean(req):
    n = max(0, round((req - 20) / 5))
    return (n + 4) * 5 + 2.5


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv")
    ap.add_argument("--rate", type=float, default=24e6, help="samplerate in Hz (default 24e6)")
    a = ap.parse_args()

    rises, falls, widths = [], [], []
    prev = None
    low_since = None
    i = 0
    with open(a.csv) as f:
        for line in f:
            if line[:1] not in "01":
                continue
            m, w = line.strip().split(",")[:2]
            if prev is not None:
                if prev[0] == "0" and m == "1":
                    rises.append(i)
                if prev[1] == "1" and w == "0":
                    falls.append(i)
                    low_since = i
                if prev[1] == "0" and w == "1" and low_since is not None:
                    widths.append(i - low_since)
            prev = (m, w)
            i += 1

    ns = 1e9 / a.rate
    print(f"{i} samples ({i / a.rate:.3f} s), {len(rises)} marker rises, {len(falls)} wake falls, "
          f"resolution {ns:.1f} ns")
    if widths:
        print(f"wake pulse width: min {min(widths) * ns:.1f} ns, max {max(widths) * ns:.1f} ns")
    delays = []
    for r in rises:
        k = bisect.bisect_left(falls, r)
        if k < len(falls) and (falls[k] - r) * ns < 40000:
            delays.append((falls[k] - r) * ns)
    print("requested_ns  shots   mean_ns    min_ns    max_ns  expected_ns  mean-expected")
    for req in REQUESTED:
        g = [d for d in delays if abs(d - req) < 600]
        if g:
            mean = sum(g) / len(g)
            print(f"{req:12d} {len(g):6d} {mean:9.1f} {min(g):9.1f} {max(g):9.1f} {expected_mean(req):12.1f} "
                  f"{mean - expected_mean(req):+14.1f}")


if __name__ == "__main__":
    main()
