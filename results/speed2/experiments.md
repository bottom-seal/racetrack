<!-- Experiment record, copied unchanged from the notes written during the runs (2026-12-15). Raw files stayed in the workspace. -->

# Speed-ups 2 and the restart breakdown: experiment record

- **Branch:** `feature/speed2`, merged into main as **f3f7473** (results commit 5d10433). Binaries in /tmp/s2 on the Pi.
- **Full numbers:** `results/speed2/summary.md` in the repo.
- **Owner:** "I think we can do it, and tell me about restart".

## E1. Restart breakdown
- **Restart, 127 crashes:** 9.85 ms avg.
  - **QNX: ~0.7 ms:** teardown 100 us, posix_spawn 228 us, loader 315 us, name_attach 17 us, plus small steps.
  - **Our harness: ~9.1 ms:**
    - the two `system("gpio-rp1")` pin-setup calls: **5049 us**;
    - racetrack's `name_open` polling, with 1/2/4 ms backoff and 4 tries per connect on average: **4055 us**.
- **Verdict:** about 93 % of the "restart" we reported in V1 is our test harness, not QNX.

## E2. -W 100
- A LOST cycle costs **1063 -> 162 us**.
- Borders 7906 / 21690 vs baseline 8730 / 21345, inside the known 0.6–1.2 us drift.

## E3. -F (opt-in; labelled as "harness overhead removed")
- Restart **9.85 ms -> 0.84 ms**.
- Full adaptive search **1.79 s -> 0.64 s**.
- Borders 8063 / 21590 (agree).
- The pin check skipped gpio-rp1 on 162 of 162 starts. Polling 41 us, about 9 tries.

## E4. Quick search CPU
- Old vs new racetrack, same cluster, 2 runs each: "other" **128–148 ms -> 46–53 ms**.
- The host had predicted 35.7 -> 13.4 ms. The Pi is slower in absolute terms, but the ratio of about 2.8x holds.
- The ≤10 ms goal is not met.
- Quick search with `-W 100 -F`: **0.14 s** for 47 shots (was 0.35 s).

## E5. Crash detection (~3.1 ms "cycle CRASH")
- In 127 of 127 crashes, MsgSend failed with ESRCH, and the child had not exited earlier. So racetrack is not late: the time is spent inside the dying process.
- `dumper` is running and writes `/tmp/cluster.core` (1.9 MB, in RAM) on every crash. It is the prime suspect.
- **The test needs `slay dumper`, which waits for the owner's OK.**

## E6. Dumper A/B (owner OK, 2026-12-15 10:19: "slay dumper for one sweep, then start it again")
- **Setup:** same binaries (/tmp/s2), `racetrack -A -s 0 -e 30000 -W 100 -X`, back to back.
  - Run 1: dumper running as booted (`dumper`, no options, pid 20485).
  - Then `slay dumper`, and run 2.
  - Then dumper restarted as `/usr/sbin/dumper` (same binary, same no options; new pid 120291333, verified with `pidin`).

| | With dumper | Without dumper |
|---|---|---|
| cycle CRASH avg | **3116 us** (n 168) | **71 us** (n 218) |
| kill + waitpid | 171 us | 210 us |
| LOST->CRASH | 7874 +- 105 | 7950 +- 110 |
| CRASH->OK | 20970 +- 75 | 21087 +- 11 |
| search | 363 shots, 2.29 s | 453 shots, 2.10 s |

- **Verdict:** the ~3 ms crash detection is the core dump. Without dumper, a crash is known 71 us after the shot (44x faster), and the race borders are unchanged.
- The dump is a 1.9 MB `/tmp/cluster.core`, written to RAM and overwritten on every crash.
- **No change to the system:** dumper is running again. Turning it off for real would be a system-configuration choice for the owner; per-process RLIMIT_CORE=0 for the cluster would be the targeted option.

## E7. -F turns core dumps off for the target only (owner, 10:22: "Core dumps off for the cluster under -F")
- **Change:** racetrack lowers its own RLIMIT_CORE to 0 just around posix_spawn of the target and restores it right after. The child inherits the 0 ("no core file"); dumper keeps running for everything else.
- **Same binaries, back to back:**
  - `-F`: cycle CRASH **59 us**, restart 729 us, full search **0.14 s**, and `/tmp/cluster.core` untouched (08:49 timestamp stayed).
  - Without `-F`: cycle CRASH 3089 us, and the core was rewritten (08:57).
- **Borders:** 8069 / 21415, the same as before.
- **Quick search with -F:** 64–66 ms, 47 shots.
- **Verdict:** PASS. Merged to main.

## E8. Statically linked cluster (opt-in variant)
- **Runs:** alternating dynamic, static, dynamic, static (`-A -W 100 -X -F`), back to back.
- **Restart:** 819 / 761 us dynamic, **418 / 421 us** static. The loader drops 305 -> 3 us, and posix_spawn is slightly faster too (180 -> 155 us).
- **Full map:** 120–143 ms -> **88–90 ms**.
- **Borders:** within drift, both ways.
- **Verdict:** PASS. Merged as an extra build target `cluster-static`; the default is unchanged.

## E9. Quick-search CPU, round 1 (feature/quick-cpu up to d0f6a9f)
- **Changes:** placement from 240 (m, s) bins; cells stored as arrays; one thread; the next shot is computed while the crashed cluster restarts.
- **Host check:** 1,400 searches with identical shot sequences and estimates.
- **Pi:** `-A -Q -W 100 -X -F`, old (racetrack_nc) and new (racetrack_q) alternating, 3 runs each.
  - **Wall:** old 65.4 / 61.4 / 71.1 ms, new **49.6 / 48.5 / 49.7 ms**.
  - **New model CPU:** 37–39 ms, of which 8.5–10.3 ms runs hidden during restarts. 25–28 ms is left on the critical path.
  - **Borders:** LOST->CRASH 8250–8649 (old), 8330–9100 (new). CRASH->OK 22787–23282 (old), 22500–22787 (new). Both versions sometimes flag a PLATEAU. Consistent.
- **Verdict:** PASS. Merged.
- **Goal not met:** the Pi is about 3.4x slower than the host, so the ≤10 ms target is still open. Round 2 is in progress.

## E10. Quick-search CPU, round 2 (565cc4c, eabaa5c, af01640)
- **Changes:** bin only the needed sums; fill the bins inside update(); update() on 2 threads with a spin-then-block hand-off.
- **Host:** 1,400/1,400 searches identical. CPU 11.2 -> 6.8 ms.
- **Pi:** `-A -Q -W 100 -X -F`, alternating round 1 (racetrack_q), 1-thread (eabaa5c), 2-thread (af01640), 3 runs each.

| | round 1 | 1-thread | 2-thread |
|---|---|---|---|
| wall | 51.5 / 51.2 / 51.6 ms | 46.8 / 47.0 / 46.3 | **40.2 / 41.1 / 40.9** |
| model CPU | 40.1–40.8 ms | 35.0–35.8 | **26.0–26.9** |
| critical path | 27.2–29.6 ms | 24.0–26.4 | **17.1–17.7** |
| restart avg | 750–766 us | 745–779 | 774–808 |

- **Borders:** consistent across all three versions (LOST->CRASH 7864–9164, CRASH->OK 21415–22787). Plateau flags appear in all three.
- **Spinning:** the 2-thread version adds about 20–40 us to the restart average (one max of 1.28 ms). That is small next to the 10 ms it saves.
- **Verdict:** PASS. Merged af01640.
- **The ≤10 ms goal is not met:** the critical path is 17 ms, and the Pi runs this code about 4x slower than the host.
- **Quick search overall today:** 350 ms -> 65 ms (-F, no core) -> **41 ms**.

## E11. Cheaper quick-search model: prune threshold (host only, not merged)
- **Branch:** `feature/quick-grid` 5b1e6fc. QK_PRUNE goes 1e-7 -> 4e-7.
- **Host CPU per search:** 7.44 -> 6.75 ms (-9%).
- **Accuracy over 20 test rows:** p50 rms ×1.004, onset rms ×1.006, coverage 97.65 -> 97.8%, plateau flags 43.8 -> 44.25%. Within noise.
- **Larger thresholds fail:** 1e-6 and 1e-5 drop the plateau 50 %-interval coverage below the 90 % bar (89 % and 87–88 %). Before any change this row already sits at 92 %.
- **Decision: not merged, no Pi run.** About 2 ms on the Pi (~5 % of a 41 ms quick search) is not worth thinning the accuracy margin on the hardest race shape. The branch is kept for reference.
- **Next real lever:** a different method, not more pruning. Candidates: a coarse-to-fine grid, float in update(), cheaper report and seed steps. Untried.

## E12. Switches: faithful defaults, -O/-Z, --fast, recorded switches (feature/opt-toggles 43814dc)
- **Headers:** every CSV and -J file starts with `# racetrack 43814dc <argv>` and `# optimizations on: ... | off: ...`. With no flags: "on: none".
- **Maths thread on vs off** (`-A -Q -W 100 -X -F -O overlap[,threads]`), alternating, 3 runs each:

| | on | off |
|---|---|---|
| LOST->CRASH | 8542 ± 396, 8639 ± 1154 P, 8708 ± 1360 P | 8778 ± 646, 9169 ± 1101 P, 8707 ± 457 |
| CRASH->OK | 22239 ± 739, 21651 ± 623, 23158 ± 599 | 22154 ± 1342 P, 23154 ± 1790 P, 22506 ± 478 |
| model ms | 26.3, 26.9, 27.4 | 35.6, 34.3, 36.5 |
| critical path ms | 17.9, 18.8, 19.4 | 22.9, 23.1, 23.5 |

  (P = PLATEAU flagged.) The borders agree within their ±; the thread only changes the time.
- **Default vs `--fast`** (`-A`):
  - default: 8049 ± 95 / 21115 ± 83, 333 shots, **3.87 s**;
  - --fast: 7969 ± 101 / 21890 ± 68, 393 shots, **0.22 s**.
  - The borders agree within the known drift. The --fast header reads "on: -X -W 100 (auto) pincheck poll nocore | off: overlap (no -Q) threads (no -Q)".
- **Each switch alone** behaves as specified:
  - `-F -Z pincheck`: gpio-rp1 runs 2 per start again (4.6 ms).
  - `-F -Z poll`: polling 1.3 ms, 2 tries per connect.
  - `-F -Z nocore`: cycle CRASH 2.9 ms, and the core was rewritten.
  - `--fast -Q -Z overlap`: 0.0 ms hidden.
  - `-O bogus`: error listing the valid names.
- **Verdict:** PASS. Merged.
- **Note:** after this change, plain `-A -Q` is slower than the speed2 numbers. Those were taken with overlap and threads on; compare like with like using `--fast -Q`.
