#!/usr/bin/env python3
"""compare-borders.py: does an adaptive search (racetrack -A) agree with a dense uniform sweep?

    compare-borders.py <summary.txt from -J> <sweep.csv> [--mode naive] [--k 2]

For every transition in the summary ("LOST -> CRASH: 50 % at 8640 +- 128 ns ..."), fits the same
transition in the sweep CSV with a probit (cumulative normal) by maximum likelihood: the fraction of
left-class shots p(d) = 1 - Phi((d - mu) / sigma), over the delays between the neighbouring zones of
the summary, counting only shots of the two classes. The sweep's 50 % point is mu, its standard
error from the curvature of the profile log-likelihood. A border AGREES when
|adaptive - sweep| <= k * sqrt(se_adaptive^2 + se_sweep^2) (k = 2 by default, ~95 %).

Exit status 0 if every border agrees, 1 if one does not, 2 on bad input. Standard library only.
SPDX-License-Identifier: MIT
"""
import csv
import math
import re
import sys

EDGE_RE = re.compile(r"^\s*(\w+) -> (\w+): 50 % at (-?\d+) \+- (\d+) ns")
ZONE_RE = re.compile(r"^\s*(\w+)\s+(-?\d+) \.\.\s+(-?\d+) ns")


def parse_summary(path):
    edges, zones, section = [], [], None
    with open(path) as f:
        for line in f:
            if line.startswith("zones"):
                section = "zones"
            elif line.startswith("transitions"):
                section = "edges"
            elif section == "zones" and ZONE_RE.match(line):
                m = ZONE_RE.match(line)
                zones.append((m.group(1), int(m.group(2)), int(m.group(3))))
            elif section == "edges" and EDGE_RE.match(line):
                m = EDGE_RE.match(line)
                edges.append((m.group(1), m.group(2), int(m.group(3)), int(m.group(4))))
    return edges, zones


def phi(z):
    return 0.5 * math.erfc(-z / math.sqrt(2))


def loglik(points, mu, sigma):
    """points: (delay, left, right). Left class is seen below mu."""
    ll = 0.0
    for d, nl, nr in points:
        p = 1 - phi((d - mu) / sigma)
        p = min(max(p, 1e-12), 1 - 1e-12)
        ll += nl * math.log(p) + nr * math.log(1 - p)
    return ll


def fit_probit(points):
    """MLE (mu, sigma) by a coarse grid and two refinements; SE of mu from the profile curvature."""
    lo = min(d for d, _, _ in points)
    hi = max(d for d, _, _ in points)
    span = max(hi - lo, 1)
    best = None
    mus = [lo + span * i / 200 for i in range(201)]
    sigmas = [span * 10 ** (-3 + 3 * j / 40) for j in range(41)]
    for _ in range(3):
        for mu in mus:
            for s in sigmas:
                ll = loglik(points, mu, s)
                if best is None or ll > best[0]:
                    best = (ll, mu, s)
        _, m0, s0 = best
        dm = (mus[1] - mus[0]) * 2
        mus = [m0 - dm + 2 * dm * i / 40 for i in range(41)]
        sigmas = [s0 * 10 ** (-0.3 + 0.6 * j / 30) for j in range(31)]
    _, mu, sigma = best

    def profile(m):
        return max(loglik(points, m, sigma * 10 ** (-0.5 + j / 50)) for j in range(51))

    h = max(sigma / 20, 1.0)
    curv = (profile(mu + h) - 2 * profile(mu) + profile(mu - h)) / (h * h)
    se = math.sqrt(-1 / curv) if curv < 0 else float("inf")
    return mu, sigma, se


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    opts = dict(a[2:].split("=", 1) for a in argv[1:] if a.startswith("--") and "=" in a)
    if len(args) != 2:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    mode = opts.get("mode", "naive")
    k = float(opts.get("k", "2"))
    edges, zones = parse_summary(args[0])
    if not edges:
        print("no transitions in %s" % args[0], file=sys.stderr)
        return 2
    shots = {}
    with open(args[1]) as f:
        for r in csv.DictReader(f):
            if r["mode"] != mode:
                continue
            shots.setdefault(int(r["delay_ns"]), []).append(r["result"])
    all_agree = True
    print("border            adaptive (ns)      sweep probit fit (ns)          diff   limit  verdict")
    for i, (left, right, p50, se_a) in enumerate(edges):
        lo = zones[i][1] if i < len(zones) else min(shots)
        hi = zones[i + 1][2] if i + 1 < len(zones) else max(shots)
        points = []
        for d in sorted(shots):
            if lo <= d <= hi:
                nl = shots[d].count(left)
                nr = shots[d].count(right)
                if nl + nr:
                    points.append((d, nl, nr))
        if len(points) < 2:
            print("%s -> %s: too few sweep points between %d and %d ns" % (left, right, lo, hi))
            all_agree = False
            continue
        mu, sigma, se_s = fit_probit(points)
        diff = p50 - mu
        limit = k * math.sqrt(se_a ** 2 + se_s ** 2)
        ok = abs(diff) <= limit
        all_agree &= ok
        print("%-6s -> %-6s %7d +- %-5d  %8.0f +- %-5.0f (sigma %5.0f)  %6.0f  %6.0f  %s" %
              (left, right, p50, se_a, mu, se_s, sigma, diff, limit, "AGREE" if ok else "DISAGREE"))
    return 0 if all_agree else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
