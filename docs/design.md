# Racetrack: design decisions and Pico vs PIO comparison

Status: agreed direction, not yet implemented (2026-12-14). Contest: QNX Global Hackathon, deadline Wed 2026-12-16 03:00 Taipei.
Must run on QNX 8.0 (Pi 5), with a public repo and a video under 3 minutes.

## What Racetrack is

A race-condition hunter on real hardware:
1. A deliberately naive QNX program has a lost-wakeup window (check → gap → sleep). It raises **GPIO17** as a
   phase marker when it enters the risky part.
2. An **injector** watches the marker and fires a wake pulse into **GPIO27** after a precise delay, sweeping the delay
   with many shots per delay.
3. The result is a **map of the race window** (which delays lose the wakeup), measured in ns on real hardware.
4. Then the **QNX fix** (events queued by `InterruptAttachEvent`, plus supervisor restart of a stuck process)
   is shown with the same sweep: the window is gone.

## Design choice 1: use what QNX already has, write new code only where nothing exists

| Need | Existing on QNX / Pi 5 | Decision |
|---|---|---|
| Marker out, wake pulse in (GPIO) | `gpio-rp1` (BSP), `rpi_gpio` resource manager + Python module (QNX Everywhere) | **Reuse.** No custom GPIO driver |
| Edge interrupt to a user process | `InterruptAttachEvent`, GIC IRQ 160 via RP1 MSI-X vector 0 | **Reuse.** Only a BSP config fix: `msix-rp1 -i 0,...` (vector 0 is not unmasked by default) |
| The fix for the race | `InterruptAttachEvent` (events don't get lost), process restart (supervisor) | **Reuse** standard QNX primitives. That is the point of the demo |
| Precise "wait for edge, fire N ns later", independent of the CPU | **Nothing** on the Pi under QNX (CPU timing has µs jitter and is the system under test; SPI can't trigger on an edge; PWM is free-running) | External Pico (has its own PIO), **or** a new QNX driver for RP1 PIO |
| RP1 PIO on QNX | **Does not exist** (checked SDP 8.0, BSP 738, quick-start, web). Linux only (rp1-pio + piolib) | New work: a QNX port, not reinventing the wheel |

## Design choice 2: one app, pluggable injector, two editions

- One `injector` interface: arm(delay), fire on the marker, read the result.
- Shared: racy program, QNX fix, sweep, plots.
- Backends:
  - **`pico`**: external RP2040 Debug Probe with racetrack-injector firmware (verified: `INFO`, `PULSE` OK).
    Controlled from the Pi over USB serial (`devc-serusb` from the SDP, to be added to the image).
  - **`pio`**: RP1 PIO through a new QNX `rp1-pio` resource manager using RP1's firmware mailbox
    (verified from QNX: firmware reachable, `GET_FEATURE("PIO ")` → op base 3, 38 ops).

## Comparison: Pico edition vs PIO edition

| | Pico edition (external) | PIO edition (on-board RP1) |
|---|---|---|
| Extra hardware | Second RP2040 board + firmware + 3 wires + USB | **None** (Pi 5 + 1 jumper, possibly 0, untested) |
| Control from QNX | USB serial, ~1 ms per command round trip | **Memory-mapped FIFOs, ~1 µs** per delay change |
| Sweep style | Fixed, pre-planned sweeps run on the Pico | **Adaptive closed loop**: QNX chooses each next delay and binary-searches the window edges, then samples densely only there |
| Step resolution | 8 ns (125 MHz) | ~5 ns expected (RP1 clock, to verify) |
| Independence from the system under test | **Best**: separate chip, clock, power | Separate from the CPU (what matters), but inside RP1 |
| Risk / effort | Low: everything verified | Higher: new driver, mailbox ops take µs each |
| Reusable outside the demo | Firmware only | **QNX PIO driver** (LED strips, protocols, waveforms) |
| Core result (race window + fix) | Same | Same |

### The rule we agreed

The PIO edition is shipped **only if it's genuinely different**, which means the **adaptive closed-loop race hunter**
(feature 2 above). Without that, it's the same experiment on different hardware and isn't worth a separate version.

With it, the two editions have distinct roles:
- **Pico edition:** independent external attacker with fixed sweeps. The **reference measurement**.
- **PIO edition:** on-board adaptive hunter. Finds the window edges in seconds, needs no extra hardware, and is
  **cross-checked against the Pico edition** (if both instruments see the same window, the result is trustworthy).

## Adaptive search (racetrack -A)

The race hunter of the PIO edition. A uniform sweep spends most of its shots where nothing changes
(0-7 us is LOST every time, 24-30 us OK every time). `racetrack -A` lets QNX choose every next delay from
the results so far and spends the shots on the edges. The search is pure logic in
`src/racetrack/adaptive.c` (a shot callback, no hardware), so it is unit-tested on the host
(`make test-host`) against a simulated noisy race.

1. **Coarse pass.** 3 shots every `-t` ns (default 2 us) from `-s` to `-e`; each point gets its majority
   class (LOST, CRASH, OK; NOWAKE is a class of its own).
2. **Bisection.** For each pair of neighbouring coarse points with different classes A | B: probe the
   middle with `-r` shots (default 5), keep the half whose ends still differ, until the bracket is `-R` ns
   wide (default 50; delays are multiples of the injector step, 5 ns PIO / 8 ns probe). Near an edge the
   outcome is random, so "the middle is A" means "most shots were A": the bisection converges on the
   delay where A is seen half the time. A third class in the middle is a zone the coarse pass stepped
   over: both new edges are bisected.
3. **Transition band.** 9 delays over +-`-t` around the bracket, 5 shots each, then up to 20 where the
   outcome changes. The fraction p = A / (A + B) is made non-increasing (pool adjacent violators). The
   edge is the area under p (Spearman-Kaerber estimate of the 50 % point, with its standard error); the
   band's width is the distance between the 90 % and 10 % points. If the edge is sharper than the grid,
   one more grid around the bracket, spaced at the resolution.

Output: the usual CSV row for every shot (delays in search order), and a summary on stderr and in `-J`:
zones from one 50 % point to the next, each band with its 50 % point +- standard error and 10-90 %
width, shots used and time, and the shots a uniform sweep at the same resolution would need.

Host test (`make test-host`, 200 seeded runs per race, defaults):

| Simulated race | 50 % point error (rms / worst) | reported +- | shots (avg) | uniform 50 ns x5 |
|---|---|---|---|---|
| LOST < 8.5 us +-0.7, CRASH < 22.3 us +-0.5, OK (0-30 us) | 113 / 310 ns, 93 / 280 ns | 97, 83 ns | 349 | 3005 (8.6x) |
| sharp (sigma 20 ns): LOST < 6.3 us, hidden NOWAKE < 7.5 us, OK | 5 / 13 ns, 5 / 10 ns | 5 ns | 450 | 3005 (6.7x) |
| CRASH < 1.2 us +-0.3, OK (0-20 us) | 58 / 180 ns | 57 ns | 168 | 2005 (11.9x) |

Limits: the 10-90 % width comes from a 9-point grid and is rough (off by up to 76 % in the test); a
zone narrower than the coarse step is only found if a bisection probe lands in it; a band wider than
+-`-t` is clipped (the summary says so: rerun with a larger `-t`).

## Plan and fallback

1. Racetrack core + Pico backend, end to end, with a first race-window plot. **Guaranteed submission.**
2. `rp1-pio` resource manager: claim SM, load program, set pins, start. First milestone is toggling a pin from PIO.
3. PIO injector backend + adaptive search + cross-check run.
4. Repo, README, video script.

If step 2 or 3 runs late, ship the Pico edition and present PIO as "Edition 2 preview" with what's proven
(mailbox + PIO feature from QNX).

## Facts this rests on (verified 2026-12-14)

- User-process GPIO edge interrupts: 7/7 edges via `InterruptAttachEvent` on GIC 160, after unmasking MSI-X vector 0.
- RP1 firmware mailbox from QNX works: version reply plus PIO feature present (op base 3, 38 ops).
- Injector firmware on probe #2 (COM5): `racetrack-injector 0.1`, 125 MHz, 8 ns step.
- PIO op layouts: in the user's notes `rp1-pio-protocol.md` (33 ops). The firmware reports 38, so the extra ops still need a cross-check with the Linux source.

## Design choice 3: QNX-native first (owner's direction, 2026-12-14)

> "if you can use QNX feature do it, let's make this project look real QNX native"

Rule: wherever QNX has a built-in mechanism, Racetrack uses it instead of custom code or direct register access.

| Part | QNX-native choice |
|---|---|
| Wake signal delivery (the fix) | `InterruptAttachEvent` with a **pulse** to a channel; the worker blocks in `MsgReceive`. The kernel queues the pulse, so an early event can't be lost. A second variant uses `InterruptWait`. |
| GPIO pins and edge events | BSP / QNX tools (`rpi_gpio` resource manager and its event API, or `gpio-rp1`), not raw registers. Raw access stays only in the throwaway feasibility tests. |
| The buggy worker | Separate process (isolation), talks to the rest through QNX message passing. |
| Racetrack control and results | Its own **resource manager**, e.g. `/dev/racetrack` (`echo sweep 0 50000 > /dev/racetrack/ctl`, `cat /dev/racetrack/results`). |
| Supervisor / restart | QNX process supervision (`slm` config, plus death notification / heartbeat pulses); restart just the stuck worker while everything else keeps running. |
| Timing and priority | `ClockCycles`, `SCHED_FIFO` priorities, CPU pinning via `ThreadCtl(_NTO_TCTL_RUNMASK)`. |
| Logging | `slog2`. |
| Talking to the Pico | `devc-serusb` (USB serial driver from the SDP) added to the image. |
| Evidence (if available on this image) | QNX kernel event tracing (instrumented kernel + `tracelogger`) to show the lost wakeup in the kernel's own timeline. Not checked yet. |
| BSP configuration | `msix-rp1 -i 0,...` in `rpi5.build` (vector 0 = GPIO bank 0), as a config change, not code. |

### QNX fact: a server runs at its client's priority

QNX passes the sender's priority to the thread that receives a message (message-driven priority
inheritance; QNX 8.0 System Architecture, "Priority inheritance and messages"). So the cluster's main thread,
set to `SCHED_FIFO` 20, ran each `RT_CYCLE` at racetrack's priority 15, and any thread at 16 to 20
(for example the USB serial driver) could preempt it inside the race window. The cluster's channel is
therefore created with `_NTO_CHF_FIXED_PRIORITY` (`ChannelCreate()`), which keeps the receiver at its own
priority, and handed to `name_attach()` through `dispatch_create_channel()`.
