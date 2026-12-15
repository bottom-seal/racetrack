# Speed-ups 2 and the restart breakdown (Pi 5, 2026-12-15)

All runs: naive cluster, `racetrack -A -s 0 -e 30000 -I pio -X`.

## Where a cluster restart's ~9.9 ms go (127 restarts, avg us)
| Step | avg | Whose |
|---|---|---|
| crash seen -> kill | 30 | ours |
| kill + waitpid (teardown) | 100 | QNX |
| posix_spawn() returns | 228 | QNX |
| loader, libc init | 315 | QNX |
| rt_open: I/O privity, map RP1 | 10 | QNX + ours |
| **pin setup: 2 x system("gpio-rp1 ...")** | **5049** | **ours** |
| wake IRQ routing | 13 | ours |
| interrupt attach, channel, thread | 59 | target + QNX |
| name_attach() | 17 | QNX |
| **racetrack's name_open() polling (1/2/4 ms backoff)** | **4055** | **ours** |

QNX's own part is about 0.7 ms; about 9.1 ms is our test harness.

## Results
| Run | Restart avg | LOST cycle avg | Search wall | LOST->CRASH | CRASH->OK |
|---|---|---|---|---|---|
| baseline (`-W 1000`) | 9847 us | 1063 us | 1.79 s (333 shots) | 8730 +- 116 | 21345 +- 75 |
| `-W 100` | 9895 us | 162 us | 2.30 s (378 shots) | 7906 +- 110 | 21690 +- 80 |
| `-W 100 -F` | **842 us** (labelled: harness overhead removed) | | **0.64 s** (363 shots) | 8063 +- 99 | 21590 +- 65 |
| `-Q -W 1000` | | | 0.35 s (47 shots) | 9381 +- 469 | 22768 +- 667 |
| `-Q -W 100 -F` | 1030 us | | **0.14 s** (47 shots) | 8869 (plateau) | 21466 (plateau) |

- **Borders:** every run agrees within the cluster's known 0.6–1.2 µs run-to-run drift (`results/v2-stretch`, E6).
- **Quick-search CPU** ("other"), old vs new racetrack, same cluster, 2 runs each: **128–148 ms -> 46–53 ms** (about 2.8x).
- **The "cycle CRASH" ~3.1 ms is not racetrack's.**
  - Every crash was seen as MsgSend ESRCH, and the child had never exited before that.
  - `dumper` is running and writes `/tmp/cluster.core` (1.9 MB, in RAM) on every crash.
  - Testing whether it causes the 3 ms needs stopping dumper, which waits for the owner's OK.

## -F also turns core dumps off for the target (RLIMIT_CORE 0 around the spawn)
- **dumper:** with it running, a crash takes about 3.1 ms to become known, because the process is not gone until its 1.9 MB core is written. With `slay dumper`, the same sweep took 71 us per crash, with the same borders. dumper was started again afterwards.
- **`-F` now:** racetrack lowers RLIMIT_CORE to 0 only around the target's spawn, so dumper stays on for everything else.

| Run (same binaries, back to back) | cycle CRASH | restart | Full search | Core file |
|---|---|---|---|---|
| `-A -W 100 -X -F` | **59 us** | 729 us | **0.14 s** (333 shots) | not written |
| `-A -W 100 -X` | 3089 us | 9860 us | 1.52 s (333 shots) | written |

- `-F` borders: 8069 +- 105 / 21415 +- 67, in line with every run above.
- Quick search, `-Q -W 100 -X -F`, 3 runs: **64–66 ms**, 47 shots. Borders 8421–8984 / 22698–23290, within its usual ±0.3–0.7 us and the drift.

## Statically linked cluster (opt-in build variant `cluster-static`)
`-A -W 100 -X -F`, alternating dynamic / static / dynamic / static, back to back:

| | dynamic (2 runs) | static (2 runs) |
|---|---|---|
| restart avg | 819 / 761 us | **418 / 421 us** |
| loader + libc init | 306 / 305 us | **3 / 3 us** |
| posix_spawn | 185 / 180 us | 156 / 153 us |
| full map wall | 143 / 120 ms | **88 / 90 ms** |
| LOST->CRASH | 7904 / 8105 | 7855 / 7874 |
| CRASH->OK | 21590 / 20965 | 21350 / 21965 |

- **Borders:** the same within the usual drift.
- **Restart:** static linking halves it. What remains is QNX process creation (~155 us) and teardown (~130 us), plus about 0.1 ms of setup.
- **Cost:** the binary grows from 22 KB to 287 KB.
- **Opt-in only:** this changes the program under test, so the default cluster stays dynamically linked.
