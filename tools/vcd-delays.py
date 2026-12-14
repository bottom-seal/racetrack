#!/usr/bin/env python3
"""vcd-delays.py: marker-to-wake delays from a logic analyzer capture of `racetrack -I pio -K <shots>`.

    sigrok-cli -i capture.sr -O vcd > capture.vcd
    vcd-delays.py capture.vcd [--marker=D0] [--wake=D3]

For every rising edge of the marker, the delay to the next falling edge of the wake pin (before the
marker's next rising edge). Shots more than 10 ms apart start a new group. racetrack -K fires one
group per delay (0, 1, 5, 10, 15, 20, 30 us), after its self-test's three shots (one group, mixed
delays). The last seven groups are compared with the expected mean (N + 4) x 5 ns + 2.5 ns that
racetrack -K prints. One analyzer sample is the resolution of a single delay (41.7 ns at 24 MHz);
the group mean is finer because the PIO clock and the sample clock are unrelated.
Standard library only. SPDX-License-Identifier: MIT
"""
import statistics
import sys

UNITS = {"s": 1e9, "ms": 1e6, "us": 1e3, "ns": 1.0, "ps": 1e-3, "fs": 1e-6}
REQUESTED = [0, 1000, 5000, 10000, 15000, 20000, 30000]


def expected_ns(req):
    """inj_pio_count() and inj_pio_delay_ns() (src/common/inj_pio.c), plus half a PIO cycle."""
    n = max((req - 4 * 5 + 2) // 5, 0)
    return (n + 4) * 5 + 2.5


def parse_vcd(path, names):
    ids, scale, t, changes = {}, 1.0, 0, {n: [] for n in names}
    tokens = open(path).read().split()
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        if tok == "$timescale":
            spec = ""
            i += 1
            while tokens[i] != "$end":
                spec += tokens[i]
                i += 1
            num = "".join(c for c in spec if c.isdigit())
            unit = "".join(c for c in spec if c.isalpha())
            scale = float(num) * UNITS[unit]
        elif tok == "$var":  # $var wire 1 <id> <name> $end
            ids[tokens[i + 3]] = tokens[i + 4]
            i += 5
        elif tok.startswith("#"):
            t = int(tok[1:]) * scale
        elif tok[0] in "01" and len(tok) > 1 and ids.get(tok[1:]) in changes:
            changes[ids[tok[1:]]].append((t, int(tok[0])))
        i += 1
    return changes


def edges(changes, level):
    out, last = [], None
    for t, v in changes:
        if v == level and last is not None and last != level:
            out.append(t)
        last = v
    return out


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    opts = dict(a[2:].split("=", 1) for a in argv[1:] if a.startswith("--") and "=" in a)
    if len(args) != 1:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    marker, wake = opts.get("marker", "D0"), opts.get("wake", "D3")
    ch = parse_vcd(args[0], [marker, wake])
    rises, falls = edges(ch[marker], 1), edges(ch[wake], 0)
    if not rises:
        print("no rising edge on %s (channels in the file: check --marker/--wake)" % marker)
        return 2
    groups, j = [], 0
    for k, r in enumerate(rises):
        nxt = rises[k + 1] if k + 1 < len(rises) else float("inf")
        while j < len(falls) and falls[j] < r:
            j += 1
        d = falls[j] - r if j < len(falls) and falls[j] < nxt else None
        if not groups or r - groups[-1][-1][0] > 10e6:
            groups.append([])
        groups[-1].append((r, d))
    print("group shots  fired   mean_ns    min_ns    max_ns   expected_ns  mean-expected")
    first_cal = len(groups) - len(REQUESTED)
    for g, shots in enumerate(groups):
        ds = [d for _, d in shots if d is not None]
        exp = expected_ns(REQUESTED[g - first_cal]) if g >= first_cal >= 0 else None
        if ds:
            m = statistics.mean(ds)
            print("%5d %5d %6d %9.1f %9.1f %9.1f %13s %14s" % (
                g + 1, len(shots), len(ds), m, min(ds), max(ds),
                "%.1f" % exp if exp is not None else "(self-test)",
                "%+.1f" % (m - exp) if exp is not None else ""))
        else:
            print("%5d %5d %6d  (no wake edge after the marker)" % (g + 1, len(shots), 0))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
