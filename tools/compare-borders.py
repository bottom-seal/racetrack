#!/usr/bin/env python3
"""compare-borders.py: does an adaptive search (racetrack -A) agree with a dense uniform sweep?

    compare-borders.py <summary.txt from -J> <sweep.csv> [--mode=naive] [--k=2] [--q=0.2]
                       [--only=p50|onset]

For every transition in the summary ("LOST -> CRASH: 50 % at 8640 +- 128 ns ..."), fits the same
transition in the sweep CSV with a probit (cumulative normal) by maximum likelihood: the fraction of
left-class shots p(d) = 1 - Phi((d - mu) / sigma), over the delays between the neighbouring zones of
the summary, counting only shots of the two classes. The sweep's 50 % point is mu, its standard
error from the curvature of the profile log-likelihood. A border AGREES when
|adaptive - sweep| <= k * sqrt(se_adaptive^2 + se_sweep^2) (k = 2 by default, ~95 %).

The probit fit's goodness of fit is printed as Pearson chi2 / degrees of freedom over the delays
within 3 sigma of its 50 % point: well above 1
(e.g. > 2) means the sweep is not one probit step (on the Pi: a step, a plateau, a second step),
so its 50 % point and +- describe the model, not the race.

Onset: a quick search (-A -Q) also reports where the right class first reaches 20 % ("onset (20 %
CRASH) at 7680 +- 60 ns"). In the sweep that is the first delay where the right-class fraction,
made non-decreasing (pool adjacent violators, weighted by shots), reaches q (0.2): the onset is
between that delay and the one before, so the estimate is their midpoint, its SE the root of
(spacing^2 / 12) plus the variance over 400 bootstrap resamples of the sweep (binomial per delay).
It AGREES when |quick - sweep| <= k * sqrt(se_quick^2 + se_sweep^2). Also printed: the first raw
delay with >= q of the right class and the Wilson 95 % interval of its fraction. Works with a fine
sweep that covers only the onset (use --only=onset then).

Exit status 0 if every border agrees, 1 if one does not, 2 on bad input. Standard library only.
SPDX-License-Identifier: MIT
"""
import csv
import math
import random
import re
import sys

EDGE_RE = re.compile(r"^\s*(\w+) -> (\w+): 50 % at (-?\d+) \+- (\d+) ns")
ONSET_RE = re.compile(r"^\s*onset \((\d+) % (\w+)\) at (-?\d+) \+- (\d+) ns")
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
                edges.append([m.group(1), m.group(2), int(m.group(3)), int(m.group(4)), None])
            elif section == "edges" and edges and ONSET_RE.match(line):
                m = ONSET_RE.match(line)
                edges[-1][4] = (int(m.group(3)), int(m.group(4)))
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


def chi2_per_df(points, mu, sigma):
    """Pearson chi2 of the probit fit over its degrees of freedom, on the delays within 3 sigma of
    mu (outside, both fit and sweep are ~0 or ~1 and only dilute the sum)."""
    chi2 = 0.0
    points = [p for p in points if abs(p[0] - mu) <= 3 * sigma]
    for d, nl, nr in points:
        n = nl + nr
        p = min(max(1 - phi((d - mu) / sigma), 1e-6), 1 - 1e-6)
        chi2 += (nl - n * p) ** 2 / (n * p * (1 - p))
    return chi2 / max(len(points) - 2, 1)


def isotonic(points):
    """Non-decreasing fit of the right-class fraction (pool adjacent violators, weighted by shots)."""
    blocks = []  # [right, total, count of delays]
    for _, nl, nr in points:
        blocks.append([nr, nl + nr, 1])
        while len(blocks) > 1 and blocks[-2][0] * blocks[-1][1] > blocks[-1][0] * blocks[-2][1]:
            r, n, c = blocks.pop()
            blocks[-1][0] += r
            blocks[-1][1] += n
            blocks[-1][2] += c
    fit = []
    for r, n, c in blocks:
        fit += [r / n] * c
    return fit


def onset_of(points, q):
    """Midpoint between the first delay where the monotone fit reaches q and the delay before."""
    fit = isotonic(points)
    for i, f in enumerate(fit):
        if f >= q - 1e-12:
            if i == 0:
                return points[0][0], 0.0
            return (points[i - 1][0] + points[i][0]) / 2, points[i][0] - points[i - 1][0]
    return None, None


def wilson(k, n, z=1.96):
    p = k / n
    c = (p + z * z / (2 * n)) / (1 + z * z / n)
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / (1 + z * z / n)
    return c - h, c + h


def sweep_onset(points, q, rng):
    est, spacing = onset_of(points, q)
    if est is None:
        return None
    boot = []
    for _ in range(400):
        resampled = []
        for d, nl, nr in points:
            n = nl + nr
            r = sum(rng.random() < nr / n for _ in range(n))
            resampled.append((d, n - r, r))
        b, _ = onset_of(resampled, q)
        if b is not None:
            boot.append(b)
    mean = sum(boot) / len(boot)
    var = sum((b - mean) ** 2 for b in boot) / max(len(boot) - 1, 1)
    return est, math.sqrt(var + spacing ** 2 / 12)


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    opts = dict(a[2:].split("=", 1) for a in argv[1:] if a.startswith("--") and "=" in a)
    if len(args) != 2:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    mode = opts.get("mode", "naive")
    k = float(opts.get("k", "2"))
    q = float(opts.get("q", "0.2"))
    only = opts.get("only", "")
    rng = random.Random(1)
    edges, zones = parse_summary(args[0])
    if not edges:
        print("no transitions in %s" % args[0], file=sys.stderr)
        return 2
    shots = {}
    with open(args[1]) as f:
        for r in csv.DictReader(l for l in f if not l.startswith("#")):  # racetrack's run header
            if r["mode"] != mode:
                continue
            shots.setdefault(int(r["delay_ns"]), []).append(r["result"])
    all_agree = True
    print("border            adaptive (ns)      sweep probit fit (ns)          diff   limit  verdict")
    onsets = []
    for i, (left, right, p50, se_a, onset) in enumerate(edges):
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
            if only != "onset":
                print("%s -> %s: too few sweep points between %d and %d ns" % (left, right, lo, hi))
                all_agree = False
            continue
        if onset is not None:
            onsets.append((left, right, onset, points))
        if only == "onset":
            continue
        mu, sigma, se_s = fit_probit(points)
        diff = p50 - mu
        limit = k * math.sqrt(se_a ** 2 + se_s ** 2)
        ok = abs(diff) <= limit
        all_agree &= ok
        print("%-6s -> %-6s %7d +- %-5d  %8.0f +- %-5.0f (sigma %5.0f)  %6.0f  %6.0f  %s" %
              (left, right, p50, se_a, mu, se_s, sigma, diff, limit, "AGREE" if ok else "DISAGREE"))
        g = chi2_per_df(points, mu, sigma)
        print("    probit fit: chi2/df %.1f within 3 sigma%s" %
              (g, " -- probably not one probit step: its 50 % point and +- depend on the model" if g > 2 else ""))
    if only == "p50" or not onsets:
        return 0 if all_agree else 1
    print("onset (%.0f %% right class)  quick (ns)      sweep, monotone fit (ns)   diff   limit  verdict"
          "   first raw delay >= %.0f %% (Wilson 95 %%)" % (100 * q, 100 * q))
    for left, right, (o, se_o), points in onsets:
        s = sweep_onset(points, q, rng)
        raw = next(((d, nl, nr) for d, nl, nr in points if nr >= q * (nl + nr)), None)
        raw_txt = "none"
        if raw is not None:
            lo, hi = wilson(raw[2], raw[1] + raw[2])
            raw_txt = "%d ns: %d/%d (%.0f-%.0f %%)" % (raw[0], raw[2], raw[1] + raw[2], 100 * lo, 100 * hi)
        if s is None:
            print("%-6s -> %-6s %7d +- %-5d  never reaches %.0f %% in the sweep" % (left, right, o, se_o, 100 * q))
            all_agree = False
            continue
        est, se_s = s
        diff = o - est
        limit = k * math.sqrt(se_o ** 2 + se_s ** 2)
        ok = abs(diff) <= limit
        all_agree &= ok
        print("%-6s -> %-6s %7d +- %-5d  %8.0f +- %-5.0f              %6.0f  %6.0f  %-8s  %s" %
              (left, right, o, se_o, est, se_s, diff, limit, "AGREE" if ok else "DISAGREE", raw_txt))
    return 0 if all_agree else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
