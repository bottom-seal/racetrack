<!-- Experiment record, copied unchanged from the notes written during the runs (2026-12-15). Raw files stayed in the workspace. -->

# V2 stretch experiment: record of experiments and results

- Owner spec (01:33, 2026-12-15): full map of 0–30 µs in < 0.5 s, < 50 shots, borders ±0.01 µs.
- Results must match a dense sweep and the analyzer. Timebox 09:00. Merge only what passes.
- Branch `experiment/v2-stretch` (worktree `~/racetrack-exp`). What passed is cherry-picked to `stretch/passed` (worktree `~/racetrack-pick`).
- Setup for every run:
  - Pi 5, QNX 8.0, card image md5 582b303c (V1+V2), binaries from the experiment branch in /tmp.
  - naive cluster, PIO injector, wake on GPIO23.
- Raw files are in `data/` (copied from the Pi's /tmp).

## E1. Direct FIFO self-test (`racetrack -I pio -T -X`)
- **Question:** can the host CPU read and write the RP1 PIO FIFO window (0x1f00178000) directly? Linux only uses this window as a DMA target.
- **Result:** yes.
  - An empty-FIFO read returns garbage (0x00000f9c). That is handled, because completion words carry a tag.
  - A direct TX write runs the state machine, and a direct RX read pops the word.
  - 3 direct shots: arm 0.07–0.24 µs, completion 1.17 µs.
  - PASS, no hang.

## E2. Where the time goes (time breakdown; files a0, a1, a2, q1)

| Run | Shots | Wall | LOST cycles | Restarts | Arm avg | Completion avg |
|---|---|---|---|---|---|---|
| a0 baseline `-A` | 363 | 4.1 s | 2182 ms (104 × 21.0 ms) | 1473 ms (147 × 10.0 ms) | 5.9 µs | 12.8 µs |
| a1 `-A -W 1000` | 378 | 2.1 s | 202 ms (102 × 2.0 ms) | 1428 ms | 5.9 µs | 12.5 µs |
| a2 `-A -W 1000 -X` | 393 | 2.2 s | 232 ms | 1514 ms | 0.2 µs | 1.5 µs |
| q1 `-A -Q -W 1000 -X` | 47 | 0.30 s | 17 ms | 184 ms (19 crashes) | 0.2 µs | 1.5 µs |

- Crash detection costs 3.0 ms per crash, OK cycles 0.06 ms, and search logic plus CSV under 0.3 %. The quick search spends 36 ms on its computation.
- Against the owner's bars:
  - ≤ 5 µs host work per shot: **MET** (about 1.7 µs).
  - < 50 shots: **MET** (47).
  - < 0.5 s: **MET** (0.30 s).
  - ±0.01 µs: **NOT met**.

## E3. Validation against a dense sweep, back to back
Order: vq1 (quick) → dense (4000–26000 ns, 250 ns steps, 10 shots each, 890 shots) → vq2 (quick) → va3 (full `-A`) → vq3 (quick). Compared with `tools/compare-borders.py`, which fits a probit to the dense sweep and calls AGREE when the difference is within 2 × the combined standard error.

| Run | LOST→CRASH (ns) | vs dense 8930 ± 129 | CRASH→OK (ns) | vs dense 21696 ± 89 |
|---|---|---|---|---|
| vq1 quick | 8040 ± 217 | −889, DISAGREE | 21487 ± 194 | AGREE |
| vq2 quick | 7886 ± 88 | −1044, DISAGREE | 22038 ± 569 | AGREE |
| va3 full | 8853 ± 168 | −77, AGREE | 21540 ± 67 | AGREE |
| vq3 quick | 8120 ± 102 | −810, DISAGREE | 21764 ± 732 | AGREE |

- **Verdict:** the full search passes. The quick search fails on LOST→CRASH (biased low and overconfident), so it is **not merged**.

## E4. Shape of the LOST→CRASH border (dense, fine1, fine2, fine3)
- Dense sweep, crashes out of 10:
  - 0/10 at every point up to 7500;
  - 7750: 7; 8000: 5; 8250: 0; 8500: 6; 8750: 3; 9000–10500: 5–9;
  - from 10750: 10/10.
  - So the curve is **a step followed by a 50–70 % plateau**, not an S-curve, and a probit "50 % point" is ill-defined there.
- fine1 and fine2 (7300–7900 ns, 20 ns steps, 10 shots each): the first crash is at 7620 in both. The rise to 20–30 % comes at 7660–7700.
- fine3 (7560–7680 ns, 10 ns steps, 20 shots each): rare crashes of 1/20 from 7560, then 7670: 4/20 and 7680: 5/20.
- **Finding:** a rare tail of about 5 %, then a steep rise about 100 ns wide at about 7.67 µs. Its position repeated within about 20 ns over 3 runs, which makes it the sharpest feature of this race. The CRASH→OK side has no such step: 22500 gave 3/10 crashes after 22000 gave 0/10.

## E5. Is the border sharp in pi_delay (the latency the Pi itself measured)?
- `tools/edge-vs-pidelay.py` on the dense sweep:
  - latency spread 463 ns (10–90 %);
  - shots on both sides of LOST→CRASH overlap by at least 2.3 µs of pi_delay, and of CRASH→OK by at least 0.9 µs.
- **Answer:** no. The width comes from the cluster's own timing jitter, not from the wake path.

## E6. Drift between runs
- Full-search borders across sessions:
  - 8640 / 21730 ns (before the reboot);
  - 8050 / 20965 (after the reboot);
  - 7980 / 21440, 8700 / 20990, 9230 / 21590, 8853 / 21540 (same session).
- The LOST→CRASH 50 % point wanders about 1.2 µs, which the plateau shape explains. The CRASH→OK point wanders about 0.8 µs.

## Pending
- **Analyzer check of the PIO delay** (`racetrack -I pio -K 50`, analyzer CH4 on pin 16). Expected: (N + 4) × 5 ns + 2.5 ns, e.g. 22.5 ns at a requested 0.
- **Fixed quick search:** report the step and an honest interval for the plateau, then re-validate back to back.

## E7. Analyzer check of the PIO delay (`racetrack -I pio -X -K 50`)
- **Setup:**
  - Analyzer CH1 = D0 on the marker (GPIO17); CH4 on header pin 16 (GPIO23).
  - Found that CH4 = D3: `pio_blink` toggled D3 alone among all 8 channels.
  - 24 MHz capture (41.7 ns resolution), triggered on the marker rising.
  - Raw captures: `data/pio-cal2.sr` and `data/pio-cal3.sr`.
- **Problems on the way:**
  - sigrok-cli 0.7.2's VCD export showed no wake edges at all, although the CSV export of the same `.sr` file has them. Replaced `tools/vcd-delays.py` with `tools/sigrok-delays.py`, which reads the CSV.
  - The analyzer drops data on long captures (36M requested, 19.7M delivered). 16M works, but only covers groups 0–15 µs.
- **Result** (240 shots):

| Requested | Shots | Measured mean | Expected | Error |
|---|---|---|---|---|
| 0 | 50 | 35.8 ns | 22.5 ns | +13.3 ns |
| 1 µs | 53 | 1009.4 ns | 1002.5 ns | +6.9 ns |
| 5 µs | 53 | 5012.6 ns | 5002.5 ns | +10.1 ns |
| 10 µs | 50 | 10016.7 ns | 10002.5 ns | +14.2 ns |
| 15 µs | 33 | 15016.4 ns | 15002.5 ns | +13.9 ns |

- **Wake pulse width:** 958–1000 ns (designed 1000).
- **Verdict: PASS.**
  - The PIO delay is accurate to about +7 to +14 ns, a roughly constant offset that does not grow with the delay. Plausible causes: the pad and level-crossing delay and the skew between analyzer channels.
  - No clock-scale error is visible over 15 µs.

## E8. Re-check of the fixed (plateau-aware) quick search
- **Change** (`experiment/v2-stretch` 35c0d05…735817a): each border is modelled as step → plateau → step. The search reports an onset (20 %) and a 50 % point; when a plateau is likely, the 50 % point is a range. Every ± is a quarter of the central 95 % interval.
- **Run order on the Pi, back to back:** vq4 → dense2 (4000–26000 ns, 250 ns steps, 10 shots each) → vq5 → vq6 → fine4 (7300–7900 ns, 20 ns steps, 10 shots each). All with `-W 1000 -X`.

| Run | LOST→CRASH 50 % | onset | CRASH→OK 50 % | onset | Shots | Wall |
|---|---|---|---|---|---|---|
| vq4 | 8792 ± 271 | 8255 ± 392 | 22868 ± 1838 (plateau) | 21324 ± 1066 | 47 | 375 ms |
| vq5 | 8791 ± 270 | 8257 ± 391 | 22071 ± 1727 (plateau) | 20678 ± 1030 | 47 | 377 ms |
| vq6 | 8792 ± 271 | 8255 ± 392 | 22658 ± 2169 (plateau) | 20808 ± 1243 | 47 | 398 ms |
| dense2 | 8566 ± 120 | 7625 ± 114 | 21808 ± 74 | 21375 ± 139 | 890 | |

- **Verdict:** **6/6 borders and 6/6 onsets AGREE** (`tools/compare-borders.py`). vq4's onset also agrees with fine4 (7690 ± 33). **PASS → merged** (main 808d900).
- **Observations:**
  - The LOST→CRASH values are nearly identical across the 3 runs. The search is deterministic, and the outcomes at its probe points repeated, so the posterior and the shots repeated too.
  - The quick onset sits about 630 ns above the dense onset, but within its stated error. With only 47 shots it is conservative.
  - This time the plateau was found on the CRASH→OK side (OK about 52–69 % from about 21.2 to 25.8 µs), not on LOST→CRASH. The window's shape changes between sessions.
- **Owner bars, final:**
  - < 50 shots: **met** (47).
  - < 0.5 s: **met** (0.38–0.40 s wall).
  - ≤ 5 µs per shot: **met** (1.7 µs, E2).
  - ±0.01 µs: **not met**. Best honest precision at 47 shots is ±0.27 µs. It is limited by the race's own randomness and plateaus (E4–E6): ±10 ns would need thousands of shots per border, and even then the border drifts by about 0.6–1 µs between runs.
