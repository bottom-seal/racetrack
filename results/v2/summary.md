# PIO edition results (2026-12-15)

All runs on the same Pi 5 and image, with the binaries from branch `feature/pio`.
The PIO injector fires the wake on GPIO23 from inside RP1; the probe fires it on GPIO27 over a wire.

## Cross-check: the same uniform sweep with both injectors

Naive mode, 0 to 30 µs, 1 µs steps, 10 shots each, run back to back. Both had 0 injector misses.

| Injector | LOST | Mixed | CRASH | Mixed | OK | Totals (OK / LOST / CRASH) |
|---|---|---|---|---|---|---|
| PIO (`2026-12-15-sweep-pio-0-30us.csv`) | 0–7 µs | 8–10 | 11–21 | 22–23 | from 24 | 84 / 93 / 133 |
| Probe (`2026-12-15-sweep-probe-0-30us.csv`) | 0–8 µs | 9–13 | 14–21 | 22–24 | from 25 | 68 / 114 / 128 |

The two instruments see the same window; the zone edges agree within 1–2 µs.

## Adaptive search (`racetrack -A -I pio`)

| Mode | Zones | Edges (50 % point ± standard error, 10–90 % width) | Shots | Time |
|---|---|---|---|---|
| naive | LOST 0–8.64 µs, CRASH 8.64–21.73 µs, OK 21.73–30 µs | LOST→CRASH 8640 ± 128 ns, width 2.8 µs; CRASH→OK 21730 ± 119 ns, width 2.4 µs | 393 | 5.5 s |
| fixed | OK 0–30 µs | none | 48 | under 0.1 s |

A uniform sweep at the same 50 ns resolution would take 3005 shots (7.6 times as many for naive mode).
The `.txt` files are the full summaries; the `.csv` files list every shot in search order, so they are not
meant for `tools/make-results.py`, which pools shots per delay.
