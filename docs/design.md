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

## Optimizations and their side effects

The defaults are faithful: with no option below, racetrack runs as the un-optimized original. Every
speed-up is opt-in and switchable: `-X`, `-W`, `-F`, `-Q` and `-c` as before; `-O name,...` turns single
items on; `--fast` is the preset (`-X` with `-I pio`, `-F`, `-O threads,overlap`, and `-W` = last delay
+ 50 us rounded up to 100 us unless `-W` is given; not with `-S`); `-Z name,...` turns items off again
after all of these. `-Q` is not in the preset: it trades precision for speed. Hot standby (`-HH`, `-H`)
is a separate choice, like `-X` and `-W`: not an `-O`/`-Z` name and never part of `--fast`; the header
lists it as `hot-standby(safe)` (`-HH`) or `hot-standby(background)` (`-H`), else under off. Every result file (the CSV
and the `-J` summary) and the console start with two lines that record the switches:

    # racetrack <git describe> <full argv>
    # optimizations on: -X -W 100 (auto) pincheck poll nocore overlap threads | off: hot-standby

The tools in `tools/` skip lines starting with `#` (checked by `tools/csv-header-test.sh`).

Pi numbers from `results/speed2/summary.md` and the runs after it.

| Option | Default | What it saves (Pi) | Side effect | How to switch |
|---|---|---|---|---|
| `-X` direct PIO FIFO | off | host work per shot down to 1.7 us | none measured; falls back to the firmware if the self-test fails | `-X`; `--fast` (with `-I pio`) |
| `-W us` wake timeout | 20 ms | LOST cycle 1063 -> 162 us (`-W 100`) | up to 2000 us the cluster polls (spins a core up to `-W` per LOST cycle); must be >= last delay + 50 us | `-W us`; `--fast` sets it if not given |
| `pincheck` (`-F`) | off | gpio-rp1 5.0 ms -> ~20 us per restart | assumes the pins are already set up correctly (falls back to gpio-rp1 if not); the reported restart is not the original one (labelled `-F`) | `-F`, `-O pincheck`, `--fast`; `-Z pincheck` |
| `poll` (`-F`) | off | name_open() wait 4.1 ms -> ~25-40 us | racetrack spins one core while it waits | `-F`, `-O poll`, `--fast`; `-Z poll` |
| `nocore` (`-F`) | off | crash detection 3.1 ms -> 59 us | no core file for debugging a target crash | `-F`, `-O nocore`, `--fast`; `-Z nocore` |
| `-Q` quick search | off | 47 shots vs ~333-453 (`-A`) | wider error bars (+-0.3-2 us vs +-0.1 us), may report PLATEAU ranges | `-A -Q` |
| `overlap` (`-Q`) | off | hides ~8-10 ms of search per quick search | the model learns a crash's cost one shot later; CPU busy during restarts | `-O overlap`, `--fast`; `-Z overlap` |
| `threads` (`-Q`) | off | model 35 -> 26 ms | a second core spins up to 50 us per hand-off; restarts +20-40 us on average. Results identical to one thread (host test, 200 seeded searches) | `-O threads`, `--fast`; `-Z threads` |
| cluster-static | off | restart 0.8 -> 0.42 ms | a different binary from the normal build (287 KB) | `-c /usr/bin/cluster-static` |
| hot standby | off | after a crash a failover of 0.14-0.22 ms instead of a restart (~0.8 ms with `-F`, ~9.9 ms without) | `-HH` (safe, recommended): none measured on the borders, the next standby is waited for before the next shot (failover avg ~217 us). `-H` (background): the next standby's spawn overlaps the shots and moves the CRASH->OK border ~2-3 us later (failover avg ~140 us). Both keep a second process (and its RP1 mapping) running; a `-P` target needs this marker library (`results/hot-standby`) | `-HH`, `-H`; not in `--fast`, not with `-S`, `-d`, `-D` |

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

## V3: any QNX program

Status: built and host-tested (2026-12-15), not yet run on the Pi.

Racetrack is no longer tied to the cluster. A program becomes a target by linking the marker
library `libracetrack-marker.a` (`src/libmarker/`, header `racetrack/marker.h`). The library holds
the GPIO17 marker, the wake interrupt on GPIO23 (PIO injector) or GPIO27 (external probe), the status
LED and the service racetrack talks to. The register code stays in `src/common/rp1.c`, which the
library contains, so racetrack and the targets share it. The cluster uses the library too.

How to adopt it: mark the code region to probe, take the wake as a pulse on your own channel, and
return an outcome for each cycle.

```c
#include <racetrack/marker.h>               /* link: -lracetrack-marker; run as root */

static void cycle(void *arg, rt_cycle_reply_t *r)
{
    r->t_marker = rt_mark();                /* GPIO17 high: the probed region starts */
    do_the_racy_work();                     /* the wake comes some us after the marker */
    rt_mark_end();
    r->result = check_my_data() ? RT_OK : RT_CORRUPT;
}
int main(void)
{
    rt_open(NULL);                          /* pins, RP1 registers, wake pin 23 (or $RACETRACK_WAKE_PIN) */
    int chid = rt_channel_create();         /* _NTO_CHF_FIXED_PRIORITY: see "server runs at its client's priority" */
    rt_wake_attach_pulse(chid, 20, RT_PULSE_WAKE);   /* the kernel queues each wake as a pulse */
    rt_service_attach(chid, "racetrack-myprog");
    return rt_serve(chid, cycle, NULL);     /* racetrack -P /path/myprog -I pio ... */
}
```

A program that takes the wake in its own interrupt thread instead uses `rt_wake_attach_event()` with
`SIGEV_INTR` and `InterruptWait()`. The interrupt is shared by all of GPIO bank 0, so each interrupt is
checked: `rt_wake_is_mine()`, then `rt_wake_ack()` ... `rt_wake_unmask()`, or `rt_wake_skip()` if it is
another pin's (`rt_wake_take()` does all of it).

**Protocol** (`racetrack/marker_proto.h`, plain C, host-tested by `make test-host`): racetrack sends
`RT_CYCLE` to the target's `name_attach()` service; the reply carries the outcome and the marker and
wake times (`ClockCycles()`). Outcomes are class numbers that only grow: OK 0, LOST 1, NOWAKE 2,
CRASH 3 (racetrack's own: the MsgSend failed because the process died), CORRUPT 4. racetrack prints
them by name, the CSV `result` column carries the name, and `-A` (and `-Q`, whose cost model starts
CORRUPT at OK's cost and then uses the measured mean per class) treats each as its own class.
Progress lines always show OK LOST NOWAKE CRASH as before; later classes only when they occur.

**Generic target mode:** `racetrack -P /path/prog [-N service] [-m mode] <injector and sweep options>
[-- prog args]` spawns the program with `-m mode` and `-W us` (if given) and the args after `--`, sets
`RACETRACK_WAKE_PIN` (23 with `-I pio`, 27 with `-i`), connects to `racetrack-<prog>` (or `-N`; it passes the name to the program as `RACETRACK_SERVICE`), and
respawns it after a crash. `-S -N service` connects to a target that slm runs instead
(`image/slm-racetrack.xml`: `sensorlog-naive`, `sensorlog-fixed`). Without `-P`/`-N` racetrack drives
the cluster exactly as before.

### The second target: sensorlog

`src/targets/sensorlog/` has a different race from the cluster's use-after-unmap: a sensor logger with
a double buffer. The wake is the sensor's "sample ready" interrupt; an interrupt thread (priority 30)
writes the sample (16 words: sequence number, data, checksum) into `buf[fill]`. Each cycle the main
thread (priority 20) publishes:

| after the marker | main thread | a sample written now (naive) |
|---|---|---|
| 0 .. a | acquire | lands in `buf[fill]` before the publish: copied whole, **OK** |
| a | `pub = fill` | |
| a .. a+b | copy `buf[pub]`, one word every b/15 | goes into the buffer being copied: torn copy, **CORRUPT** |
| a+b .. a+b+c | flush the copy (log write) | goes into `buf[pub]`, already copied and never read again: **LOST** |
| a+b+c | `fill = !pub` (swap), marker low | |
| later | wait for the sample, publish again | lands in the new buffer, published: **OK** |

The verdict comes from the data, not from a crash: a copy that is neither empty nor the cycle's intact
sample is CORRUPT; a sample published other than exactly once is LOST; no sample within `-W` is NOWAKE.

Predicted window with the defaults (`-a 5 -b 10 -c 5`), in the time from the marker to the interrupt
thread's write (racetrack's `pi_delay_ns`): OK below 5 us, CORRUPT 5-15 us, LOST 15-20 us, OK from
20 us. In injector delay the same borders come earlier by the interrupt latency (`pi_delay_ns -
delay_ns` of the same shots). `test/sensorlog_test.c` checks this table against a step model of the
code and that every torn copy is detected.

**fixed** (`-m fixed`): the publish (from `pub = fill` to the swap) and each sample write hold one
mutex with `PTHREAD_PRIO_INHERIT`. A sample that comes during the publish waits for the swap and goes
into the new buffer, and while it waits its priority 30 is lent to the main thread, so the wait is
the rest of the publish and nothing at 21-29 can stretch it. Every delay is OK. It is a different
QNX fix from the cluster's (interrupt as a queued pulse): there the event must not be lost, here
the data must not be shared unprotected.

## Hot standby (`racetrack -HH` / `-H`, opt-in, off by default)

Started as an experiment (`results/hot-standby/summary.md`), merged as a switch: `-HH` is the safe
mode (waits for the next standby before the next shot), `-H` the faster one that shifts the race (see
the table above).

Question: how much of the ~10 ms between a crash and the next served cycle is process start and
setup, and how much is left if a second cluster is already started? A naive crash costs: crash
detection (MsgSend fails), process creation and loading, `rt_open()` (I/O privileges, RP1 mapping,
three `gpio-rp1` runs through `system()`), interrupt attach, `name_attach()`, racetrack's `name_open()`
retry loop.

With `-H` racetrack keeps a standby instance beside the active one:

- **Spawned as a standby** (`RACETRACK_STANDBY=1`): it does its whole setup (process, `ThreadCtl`, RP1
  mapping, channel, threads, `name_attach()`), but leaves alone what the active instance owns:
  the pins (no `gpio-rp1`, which would drive the marker and LED low under it), the GIC edge
  configuration, the LED (`rt_led()` only remembers) and the wake interrupt.
- **Why no interrupt in the standby:** GIC 160 is one level for all of GPIO bank 0. With
  `InterruptAttachEvent()` each attacher gets each interrupt and the level stays masked until every
  attacher has unmasked; and whoever acknowledges the latched edge first takes it from the others. A
  second attacher would change the race being measured. The library defers the attach to activation:
  a `SIGEV_INTR` attach (naive cluster, sensorlog) blocks its own thread until then, because the
  thread that waits must be the one that attaches; a pulse (fixed cluster) is attached by the thread
  that receives the activation.
- **Own names:** every instance gets `<service>-h<n>`. A new instance never has to take over a name
  that a dying process still holds, and racetrack never connects to a dying one by mistake.
- **Ready means connected:** racetrack's helper thread (priority 10, below racetrack's 15) spawns the
  standby and polls `name_open()` every 250 us; the name exists only after the setup, and the
  connect is answered by the standby's own `MsgReceive()` loop.
- **Failover:** the MsgSend of the crashed shot fails; racetrack collects the dead process
  (`waitpid`), because its interrupt attachment goes with it and may still hold the level masked (the
  naive cluster dies between `InterruptWait()` and `InterruptUnmask()`; `_NTO_INTR_FLAGS_TRK_MSK`
  undoes its masks at detach; cold restarts rely on the same). Then `RT_ACTIVATE` over the
  connection opened beforehand: the standby attaches the interrupt and replies. Only then the helper
  spawns the next standby, in the background while the sweep goes on.
- **Fallbacks:** no standby ready yet: wait for it (counted as "not ready in time"); none comes up or
  the activation fails: a cold start under the next name (counted).

- **`-HH` vs `-H`:** after a failover `-HH` waits until the helper has the next standby ready before
  the next shot; `-H` goes on at once, and the spawn on another core slows the cluster's teardown
  enough to move the CRASH->OK border ~2-3 us later (E3).
- **With the other switches:** `-F` nocore and pincheck apply to every spawn, standbys included
  (one spawn at a time, so the process-wide RLIMIT_CORE switch is never raced); a standby skips the
  pin setup anyway, and activation drives the marker low (the crashed instance left it high). A
  failover is not part of the restart breakdown; its parts are in the `hot standby` block. With
  `-Q` `overlap` the failover runs in the restarter thread like a restart: only that thread touches
  the cluster until the next shot waits for it, the standby state is under a lock, and `-HH`'s wait is
  part of what the next shot waits for.

Output: the usual `restart (hot standby) n: min avg max` line (crash seen -> standby armed, the same
end point as a cold restart's "connected"), and a `hot standby:` block with failovers, not-ready
count, cold starts, the reap and activate parts, and the background respawn time; all also in `-J`.
A `-P` target needs this marker library and must not wait for its `SIGEV_INTR` thread's
attach before `rt_service_attach()` while `rt_is_standby()` (the cluster and sensorlog do so).
