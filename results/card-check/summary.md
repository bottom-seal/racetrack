<!-- Bench record of the v1.0 and v1.0.1 card checks, copied unchanged from the notes written during the runs (2026-12-15). -->

# v1.0 card check (2026-12-15, ~20:45), every program run from the card's /usr/bin

- **Image:** ifs-racetrack.bin, md5 d5eb58ae, built from tag v1.0 (e142247).
- **Programs:** racetrack, cluster, cluster-static, sensorlog and pio_blink are dated 12-15 on the card.
- **Every CSV header** reads `# racetrack v1.0 …`.

| Check | Result |
|---|---|
| self-test (`-I pio -T`) | SELFTEST PASS |
| naive sweep 0–30 us × 5 (defaults) | OK 41 / LOST 45 / CRASH 69, restart avg 9.4 ms, header "on: none" |
| fixed sweep | OK 155/155 |
| `-A --fast` | 7950 ± 102 / 21690 ± 84 ns, 333 shots, 140 ms |
| `-A -Q --fast` | 8214 ± 447 / 22787 ± 534 ns, 39.7 ms |
| `-HH` sweep | failovers 69, avg 139 us, not ready 0, NOWAKE 0 |
| `-A --fast -c /usr/bin/cluster-static` | 7980 / 21815 ns, restart avg 445 us, 114 ms |
| sensorlog naive / fixed (`-P /usr/bin/sensorlog`) | OK 80 / LOST 25 / CORRUPT 50; fixed 155/155 OK |
| example `pair` (pushed to /tmp, not in the image) naive / fixed | CORRUPT 78 of 155; fixed 155/155 OK |
| slm (`cluster-naive-pio`) + `racetrack -S` | OK 14 / LOST 14 / CRASH 20; slm restarted every crash; restart avg 25 ms (min 9.7, max 162 ms) |
| LED demo (`-D 1000`) | runs, prints DEMO MODE per restart. LED not seen by me; the owner can confirm on the bench |
| leftovers | none (pidin) |

**Verdict:** v1.0 works from the card. The slm restart average is dominated by a few slow restarts (max 162 ms). slm's own restart pacing (`-R 600/min`) is the likely reason; not investigated.

## v1.0.1 from the card, every setup-guide command as written (2026-12-15, ~21:10)
- **Image:** 2d36a050 (reproducible build of tag v1.0.1). The CSV header reads `# racetrack v1.0.1 …`.
- **Boot:** the console showed `Welcome to QNX 8.0.0 on RaspberryPi5 !` and a `#` shell, with no login. Board revision d04171.

| Guide command | Result |
|---|---|
| self-test | SELFTEST PASS |
| naive sweep | OK 44 / LOST 43 / CRASH 68 in 2 s, restart avg 9.1 ms |
| fixed sweep | 155/155 OK |
| `-A --fast` | 7890 ± 106 / 21440 ± 60 ns, 162 ms |
| `-A -Q --fast` | 8074 / 23074 ± 295 ns, 40 ms |
| `-A --fast -HH` | 7904 / 21915 ns, 131 failovers, standby never late |
| sensorlog naive / fixed | CORRUPT 50, LOST 26 / 155/155 OK |
| slm `cluster-naive-pio` + `-S` | CRASH 20, restart avg 9.8 ms |
| slm `sensorlog-naive` + `-S -N racetrack-sensorlog` | CORRUPT 15, LOST 6 |
| resource manager `-d` | the sweep ran in the background, idle after ~2 s, full table |
| LED demo | 8 crashes with DEMO MODE; fixed 90,300 OK |

- **What I fixed in the guide:**
  - `racetrack -h` is not an option; the guide now says to run racetrack with no arguments.
  - The "slm restarts take 25 ms" claim came from outliers; it now reads ~10 ms.
  - The resource-manager section now explains the running and idle states.
  - "Fresh clone or make clean" added to the reproducible-build doc.
- **Not run:** the trace script (it needs a copy to the Pi; unchanged since its last run); the Pico injector section (the owner said not to touch the wiring).
