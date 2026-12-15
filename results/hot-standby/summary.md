# Hot standby (`racetrack -H`): experiment record

- **Later:** merged as an opt-in switch, off by default (feature/hot-standby): `-HH` is the safe mode, `-H` the background one; `docs/design.md`, "Optimizations and their side effects". The record below is as it was run.

- **Branch:** `experiment/hot-standby` (worktree `~/racetrack-hot`), on main 28926a1.
- **Commits:** cf23814 (library: standby instances wait for RT_ACTIVATE), c6922d9 (racetrack -H), 8406be6 (marker fix, below).
- **Owner, 2026-12-15:** "So hot standby is a way to speed up restart time? Can you still do it but do not merge it".
- **Every run:** naive cluster, `-I pio`, 0–30 µs at 1 µs × 10 shots (310 shots), binaries in /tmp/hot on the Pi.
- **Raw data:** `data/`.

## E1. First run: failover works, but the first shot after each failover is NOWAKE

| | Cold (no -H) | Hot (-H) |
|---|---|---|
| totals | OK 91 / LOST 91 / CRASH 128 | OK 86 / LOST 84 / **NOWAKE 65** / CRASH 75 |
| restart | 128: avg **9903 us** (min 9745, max 18851) | 75: avg **129 us** (min 110, max 151) |
| failover parts | | reap 115 us avg, RT_ACTIVATE round trip 13 us avg, background respawn 977 us avg (max 1872), not ready in time 0 |

- **Symptom:** every NOWAKE came with injector MISS, and it was always the shot right after a CRASH. The PIO never saw a marker edge.
- **Cause:** the cluster crashes inside its marked region, so the marker (GPIO17) stays high.
  - A cold start drives the marker low in pin setup (gpio-rp1). The standby skips pin setup on purpose: the pins belong to the active instance.
  - So the standby's first `rt_mark()` produced no rising edge, the injector never fired, and the shot came out NOWAKE.
- **Fix:** 8406be6 makes `rt_activate()` drive the marker low before it attaches the interrupt.

## E2. After the fix: hot vs cold back to back (plus cold1 from E1)

| | Hot (hot2) | Cold (cold2) | Cold (cold1) |
|---|---|---|---|
| totals | OK 61 / LOST 96 / NOWAKE 0 / CRASH 153 | OK 83 / LOST 89 / CRASH 138 | OK 91 / LOST 91 / CRASH 128 |
| zones per µs (0–30) | `LLLLLLLLmmmmmCCCCCCCCCmCmmOOOOO` | `LLLLLLLLmmmCCCCCCCCCCmmOOOOOOOO` | `LLLLLLLLmmmCCCCCCCCCCmOOOOOOOOO` |
| LOST→CRASH (50 % at) | 8 µs (5/5) | 8 µs (5/5) | 8 µs (5/5) |
| CRASH→OK (last crash) | **25 µs** (8 OK / 2 CRASH) | 22 µs | 21 µs |
| restart / failover | **avg 175 us** (min 80, max 4077) | avg 9361 us (min 4929, max 12946) | avg 9903 us |

- Hot fixed, 0–30 µs × 5: OK 155/155, NOWAKE 0. No cluster left running after any run.
- Failover parts: reap 161 us avg (one outlier at 4.1 ms), activate 13 us, background respawn 1326 us avg (max 1918), not ready in time 0, cold starts 0.
- **Verdict:**
  - Failover is about **53× faster** than a cold restart (175 us vs 9.4 ms).
  - The LOST→CRASH border is unchanged.
  - The **CRASH→OK border moves about 2–3 µs later** with -H, and the LOST and CRASH zones have a few more mixed points.
- **Suspected cause, not yet proven:** the next standby is spawned in the background while shots run. Its ~1.3 ms of process creation overlaps the next shots and slows the cluster's teardown a little, which shifts the late border.
- **To check:** a variant that waits for the new standby before the next shot.

## E3. Is the background spawn what moves the border? `-HH` vs `-H` vs cold, back to back
`-HH` (f991b20) waits for the next standby to be ready before the next shot. The wait is not counted in the failover time.

| | `-HH` | `-H` | Cold |
|---|---|---|---|
| totals | OK 79 / LOST 95 / CRASH 136 | OK 68 / LOST 91 / CRASH 151 | OK 87 / LOST 88 / CRASH 135 |
| zones | `LLLLLLLLmmmmCCCCCCCCCCCmOOOOOOO` | `LLLLLLLLmmmCCCCCCCCCCCCmmmOOOOO` | `LLLLLLLLmmmCCCCCCCCCCCmOOOOOOOO` |
| 22 / 23 / 24 / 25 µs (OK/CRASH) | 0/10, 9/1, 10/0, 10/0 | 0/10, 4/6, 6/4, 8/2 | 7/3, 10/0, 10/0, 10/0 |
| restart / failover | avg 217 us (73–3092) | avg 140 us (73–2098) | avg 9919 us (9782–10926) |

- NOWAKE 0 in all three runs; not ready in time 0; no leftover processes.
- **Verdict: confirmed.** With the spawn kept out of the shots (`-HH`), the CRASH→OK border is back where cold puts it (all OK from 23–24 µs). With the background spawn (`-H`), crashes reach 25 µs again, as in E2.
- **What this means:** creating a process on another core while the cluster runs slows the cluster's teardown enough to stretch its crash window by about 2 µs. Hot standby gets service back about 45–70x faster (140–217 us vs 9.9 ms). But if the next standby is spawned while the system runs, it perturbs the timing, so it must be spawned in a quiet moment (as `-HH` does).
