# V3 results: racetrack on any QNX program (2026-12-15)

Pi 5, QNX 8.0, PIO injector with direct FIFO access (`-I pio -X`), wake on GPIO23.

## The cluster through the marker library is the same system
| | Card cluster (before V3) | Library cluster |
|---|---|---|
| fixed, 0–30 µs × 5 | OK 155/155 | OK 155/155 |
| naive, 0–30 µs step 0.5 µs × 10 | OK 170 / LOST 179 / CRASH 261 | OK 163 / LOST 179 / CRASH 268 |
| median wake latency | 2611 ns | 2611 ns |

Zone edges agree within one 0.5 µs step.

## sensorlog: a second target with a different race
- **fixed** (priority-inheritance mutex): OK 255/255.
- **naive** window by requested delay: OK to 2.0 µs, CORRUPT 2.5–12.0, LOST 12.5–17.0, OK from 17.5.
- In the Pi's own marker → interrupt time, the borders are 5037 / 15037 / 20037 ns, against **5 / 15 / 20 µs predicted** from the code.

| Search | OK→CORRUPT | CORRUPT→LOST | LOST→OK | Shots | Time |
|---|---|---|---|---|---|
| `-A` | 2335 ± 25 ns | 12307 ± 4 | 17370 ± 25 | 678 | 22.6 ms |
| `-A -Q` | 2410 ± 223 | 12261 ± 435 | 17266 ± 295 | 72 | ~0.2 s |
| `-A -R 5`, 3 runs | 2330–2333 ± 1 | 12309–12311 ± 1 | 17356–17362 ± 1 | 898–943 | ~30 ms |

- Every border agrees with a dense sweep run back to back (100 ns × 10), and the `-R 5` borders with 5 ns sweeps.
- On this sharp race the instrument resolves borders to a few ns. The cluster's borders are wide because its race is genuinely fuzzy.
