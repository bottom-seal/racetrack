#!/usr/bin/env python3
"""edge-vs-pidelay.py: is a border sharp in the Pi's own measured wake time (pi_delay_ns)?

    edge-vs-pidelay.py <racetrack.csv> [--mode naive]

The border is about 1 us wide (sigma) in the requested delay. Two things add up to that width: the
wake latency (marker -> wake seen by the cluster, pi_delay_ns - delay_ns), and the cluster's own
timing (when it unmaps the buffer and when it goes to sleep, relative to the marker). If the
latency were the whole story, the outcome would be a sharp function of pi_delay_ns.

CRASH shots have no pi_delay_ns (the process dies), so the test uses bounds: a crash at delay d had
pi_delay between d + the smallest and d + the largest latency seen in the run. For each border:
  LOST|OK -> CRASH: overlap = (largest pi_delay of a left-class shot) - (d_min_crash + max latency)
  CRASH -> OK:      overlap = (d_max_crash + min latency) - (smallest pi_delay of an OK shot)
A positive overlap means shots on both sides of the border had the same pi_delay (at least that
range): the outcome is NOT a function of pi_delay alone, and the border in pi_delay space is at
least that wide. Also prints the latency spread, which is what pi_delay would remove.
Standard library only. SPDX-License-Identifier: MIT
"""
import csv
import statistics
import sys


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    mode = "naive"
    for a in argv[1:]:
        if a.startswith("--mode="):
            mode = a.split("=", 1)[1]
    if len(args) != 1:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    with open(args[0]) as f:  # skip racetrack's "#" run header lines
        rows = [r for r in csv.DictReader(l for l in f if not l.startswith("#")) if r["mode"] == mode]
    measured = [(int(r["delay_ns"]), int(r["pi_delay_ns"]), r["result"]) for r in rows if r["pi_delay_ns"]]
    crash = [int(r["delay_ns"]) for r in rows if r["result"] == "CRASH"]
    if not measured:
        print("no shots with pi_delay_ns")
        return 2
    lat = sorted(p - d for d, p, _ in measured)
    lmin, lmax, lmed = lat[0], lat[-1], statistics.median(lat)
    p10, p90 = lat[len(lat) // 10], lat[-1 - len(lat) // 10]
    print("%s: %d shots, %d with pi_delay; latency (pi_delay - delay) min %d median %.0f max %d ns, "
          "10-90 %% %d..%d (width %d ns)" % (args[0], len(rows), len(measured), lmin, lmed, lmax, p10, p90, p90 - p10))
    if not crash:
        print("no CRASH shots: nothing to test")
        return 0
    cmin, cmax = min(crash), max(crash)
    cmid = (cmin + cmax) // 2  # left-class shots below the middle of the CRASH zone border it from the left
    for left in ("LOST", "OK", "NOWAKE"):
        pis = [p for d, p, c in measured if c == left and d <= cmid]
        if pis:
            top = max(pis)
            bound = cmin + lmax
            print("  %s -> CRASH: largest %s pi_delay %d ns; earliest crash at %d ns had pi_delay <= %d ns: "
                  "overlap >= %d ns -> %s" % (left, left, top, cmin, bound, top - bound,
                                              "NOT sharp in pi_delay" if top > bound else "consistent with sharp"))
    oks = [p for d, p, c in measured if c == "OK" and d >= cmid]
    if oks:
        low = min(oks)
        bound = cmax + lmin
        print("  CRASH -> OK: smallest OK pi_delay %d ns; latest crash at %d ns had pi_delay >= %d ns: "
              "overlap >= %d ns -> %s" % (low, cmax, bound, bound - low,
                                          "NOT sharp in pi_delay" if bound > low else "consistent with sharp"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
