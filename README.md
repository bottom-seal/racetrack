<h1 align="center">Racetrack: Catch the Timing Bugs Bench Tests Miss</h1>

<p align="center">
  A tool that makes microsecond-wide interrupt races in QNX programs happen on demand, on real hardware, and maps exactly which timings break the program.
  <br>
  QNX 8.0 · Raspberry Pi 5 · no extra hardware needed
  <br>
  Submitted to the <a href="https://qnx.devpost.com/">QNX Global Hackathon 2026</a>. Everything in this repo was created during the hackathon (November 2 to December 15, 2026), except the introduction video, added in January 2027.
</p>

<p align="center">
  <a href="https://www.youtube.com/watch?v=DamjTBA9j8c">Demo video (under 3 min)</a> ·
  <a href="https://bottom-seal.github.io/racetrack/">Project website</a> ·
  <a href="docs/setup.md">Setup guide</a> ·
  <a href="marker/README.md">Marker library</a> ·
  <a href="../../releases/latest">Download</a>
</p>

<p align="center">
  <a href="https://bottom-seal.github.io/racetrack/media/intro.mp4"><img src="docs/media/intro-poster.png" alt="Watch the Racetrack introduction video (1 min 12 s)" width="720"></a>
  <br>
  ▶ <a href="https://bottom-seal.github.io/racetrack/media/intro.mp4">Watch the introduction (1:12, with sound)</a>
</p>

---

## What it is

Racetrack is a testing tool for QNX 8.0 on the Raspberry Pi 5. It finds **race conditions between an interrupt and the code it interrupts**: bugs that only happen when an event arrives inside a window a few microseconds wide.

You add one call, `rt_mark()`, at the start of the risky code in your program. Racetrack then fires a hardware wake-up at an exact delay after that mark, 5 ns at a time, shot after shot. It records how each shot ends and draws a **crash map**: which delays are fine, which are lost, and which crash or corrupt the program.

Racetrack catches the bug and shows you where it is. It does not fix your code. For each test program we also include a correctly written version as a **control**, to show that a clean map really means "no race".

The finished product has three parts:

| Part | What it is | Who it's for |
| --- | --- | --- |
| `racetrack` | The tool: injector driver, search, crash map, `/dev/racetrack` | Anyone testing a QNX program on a Pi 5 |
| Marker library | `rt_mark()` and friends, a header plus a static library | Anyone who wants to make their own program testable. See [Get only the library](#get-only-the-library) |
| Boot image | A ready QNX 8.0 image for the Pi 5 with everything included | Anyone who wants to try it in 5 minutes |

## Why this matters

In 2025, Ford recalled about 585,000 vehicles over one timing bug (NHTSA recalls [25V540](https://www.nhtsa.gov/recalls?nhtsaId=25V540) and [25V788](https://www.nhtsa.gov/recalls?nhtsaId=25V788)). If a wake-up message on the CAN bus arrived in a narrow window while the instrument cluster was going to sleep, the cluster hit a memory-protection fault and went blank.

We don't know what OS those clusters run, and we did not reproduce Ford's code. What matters is the *kind* of bug: an interrupt racing a state change. It's common in embedded systems and almost impossible to test for. The window is tiny, so bench tests almost never hit it, and adding logging changes the timing enough to hide it. Racetrack makes that kind of bug show up on demand, at a known moment, every time.

## Demo

<p align="center">
  <img src="docs/media/led-demo.gif" alt="LED demo: the race-prone cluster crashes and the LED goes dark on each shot; the control stays lit" width="720">
</p>

The LED shows whether our test program (a stand-in for an instrument cluster) is alive. With the race-prone version, every shot inside the window crashes it, and it is restarted, so the LED blinks off (the demo slows each restart to 1 s so you can see it). With the control version, the LED stays lit: 100 of 100 shots in the clip, and 90,300 shots across the whole 0 to 30 µs range in a longer run ([results/card-check/summary.md](results/card-check/summary.md)).

▶ **Full demo video:** [Watch on YouTube](https://www.youtube.com/watch?v=DamjTBA9j8c)

### Reproduce the LED demo

The demo needs one LED and one resistor (220 Ω to 1 kΩ) on the header. Connect pin 15 (GPIO22) to the resistor, the resistor to the LED's long leg, and the LED's short leg to pin 14 (GND). Leave pins 11 and 16 free.

<p align="center">
  <img src="docs/media/led-wiring.svg" alt="LED wiring: header pin 15 (GPIO22) to a resistor, then the LED, then pin 14 (GND); pins 11 and 16 left free" width="720">
</p>

Then, on the Pi:

```sh
racetrack -m naive -I pio -s 12000 -e 12000 -t 1000 -r 8 -D 1000   # race-prone: 8 crashes, the LED blinks 8 times
racetrack -m fixed -I pio -s 0 -e 30000 -t 100 -r 300               # control: 90,300 shots, the LED stays on
```

`-D 1000` holds each restart for 1 s so the blink is visible; without it a restart takes about 10 ms. More detail is in the [setup guide](docs/setup.md#watch-the-crashes-on-an-led).

## Results

All numbers come from runs on the Pi and are stored in [`results/`](results/). Since v1.0, every file Racetrack writes starts with the exact command and the options that were on.

### Crash map of the cluster stand-in

The cluster stand-in is a small program with a go-to-sleep sequence like a real instrument cluster's. Each cycle its main thread draws the gauges, then goes to sleep: it releases (unmaps) its display buffer, marks itself asleep and waits for a wake-up. The wake-up arrives as a hardware interrupt, handled in the race-prone version by a separate thread that checks "is the main thread asleep?" and, if not, draws a splash screen itself. Nothing protects that check from the go-to-sleep steps, so the outcome depends on when the interrupt lands: too early and the main thread is never told (LOST); between the release and "asleep" the splash draws on the released buffer (CRASH); late and it is handled normally (OK). The control takes the wake as a QNX pulse on its own channel, so it waits in the queue until the main thread is ready. Code: [src/cluster/cluster.c](src/cluster/cluster.c).

<p align="center">
  <img src="results/crash-map.svg" alt="Crash map: LOST, then CRASH, then OK as the wake delay grows; the control is OK everywhere" width="720">
</p>

Racetrack saves every shot to a CSV (`-o`) and prints the zones and borders on the console. `python3 tools/make-results.py` turns the CSVs in `results/` into this picture (`results/crash-map.svg`) and a summary with the zones computed from the data; see [Regenerate the results](docs/setup.md#regenerate-the-results).

| Wake delay after the marker | Race-prone version | Control |
| --- | --- | --- |
| 0 to 7 µs | LOST (the wake is missed, and the cycle ends by timeout) | OK |
| 8 to 12 µs | border: LOST and CRASH mixed | OK |
| 13 to 22 µs | CRASH (the wake handler draws on a framebuffer that was just unmapped) | OK |
| 23 to 24 µs | border: CRASH and OK mixed | OK |
| 25 to 60 µs | OK | OK |

The control was OK on 610 of 610 shots with the external injector, and 155 of 155 in each on-board 0 to 30 µs sweep. The borders move by about 0.6 to 1.2 µs from run to run, because this race is genuinely fuzzy (see [What we learned](#what-we-learned)). Data: [results/summary.md](results/summary.md), [results/v3/summary.md](results/v3/summary.md).

### It works on other programs too

`sensorlog` is a second, unrelated program: an interrupt thread writes sensor samples into a double buffer while the main program publishes them. Racetrack found all three borders where the code puts them:

| Outcome | Border found | Expected from the code |
| --- | --- | --- |
| CORRUPT (torn record, caught by a checksum) | 5.04 µs | 5 µs |
| LOST (sample dropped) | 15.04 µs | 15 µs |
| OK | 20.04 µs | 20 µs |

These come from a 0.5 µs sweep, measured from the marker to the moment the interrupt thread runs. The adaptive search then pins each border to ±1 ns, within 6 ns from run to run, in about 30 ms. Since sensorlog's borders are sharp to a few nanoseconds, the cluster's fuzzy borders are real behaviour of that race, not noise in our instrument. Its control, which uses a priority-inheritance mutex, is OK on 255 of 255 shots. Data: [results/v3/summary.md](results/v3/summary.md).

The marker library comes with a third, 127-line example ([`marker/example/pair.c`](marker/example/pair.c)). Racetrack finds its CORRUPT window from about 2.3 to 17.3 µs, and its control is OK on 155 of 155 shots ([results/marker-package/summary.md](results/marker-package/summary.md)).

### Timing accuracy

We checked both injectors with a logic analyzer (24 MHz, so 41.7 ns per sample). The on-board injector lands each requested delay with a constant offset of 7 to 14 ns that does not grow with the delay ([results/v2-stretch/analyzer-pio-delay.txt](results/v2-stretch/analyzer-pio-delay.txt)). The external injector lands within one analyzer sample from 1 to 60 µs ([results/2026-12-14-analyzer-check.md](results/2026-12-14-analyzer-check.md)), and it missed 0 of 1,220 shots in the sweeps behind the crash map.

### Speed-ups

A plain `racetrack` run uses no speed-ups, so by default it measures the program exactly as it is. `--fast` turns on the safe ones, `-Z <name>` turns any single one back off, and every results file records which were on. We checked each one against a back-to-back normal run before merging it.

| Speed-up | Gain | Trade-off |
| --- | --- | --- |
| Write the delay straight into the PIO, skipping RP1's firmware (`-X`) | 18 µs → 1.7 µs CPU work per shot | uses a FIFO window Linux only uses for DMA; a self-test checks it first, else the firmware is used |
| Shorter wait before calling a shot LOST (`-W`) | 20 ms → 0.16 ms per LOST shot | must stay above the last delay plus 50 µs; keeps a core busy |
| Fast restart (`-F`): skip pin setup that is already done, poll for the restarted program, no core dump | about 13 ms → 0.85 ms per crash | nothing left to inspect after a crash |
| Program built with its libraries included (`cluster-static`) | restart 0.8 → 0.42 ms | a slightly different binary from the one under test |
| Quick search (`-Q`): 47 well-chosen shots plus a model | about 330 → 47 shots | less precise (±0.27 µs vs ±0.07–0.09 µs) |
| Search maths on a second thread, during the restart | 35 → 26 ms of maths | another busy core |
| Hot standby (`-HH`): a spare copy takes over after a crash | service back in about 0.15 ms | `-H` (spare started in the background) widens the crash window by about 2 µs; `-HH` doesn't |

Together they take a full map from 3.87 s to about 0.2 s with the same borders, and `--fast -Q` maps the cluster in about 40 ms. A check that short can run at boot or on every build, not only in the lab. Data: [results/speed2/](results/speed2/), [results/v2-stretch/](results/v2-stretch/), [results/hot-standby/summary.md](results/hot-standby/summary.md), [results/card-check/summary.md](results/card-check/summary.md), and [docs/design.md](docs/design.md) for every option and its side effect.

How to turn them on (all off by default):

```sh
racetrack -m naive -I pio -A -s 0 -e 30000                    # default: no speed-ups
racetrack -m naive -I pio -A --fast -s 0 -e 30000             # -X, -F, -O threads,overlap and a short -W
racetrack -m naive -I pio -A --fast -Q -s 0 -e 30000          # plus the quick search
racetrack -m naive -I pio -A --fast -Z threads -s 0 -e 30000  # --fast, but one optimization turned back off
racetrack -m naive -I pio -A --fast -HH -c /usr/bin/cluster-static -s 0 -e 30000  # plus hot standby and the static build
```

Each one can also be turned on alone: `-X`, `-F`, `-W <us>`, `-Q`, `-HH`, or `-O <name>` with `pincheck`, `poll`, `nocore` (the three parts of `-F`), `overlap` or `threads`. `-Z <name>` takes the same names. Every results file starts with a `#` line that records the full command and which optimizations were on. The full list, with each option's side effect, is in [docs/setup.md](docs/setup.md#speed-options) and [docs/design.md](docs/design.md); `racetrack` with no arguments prints it too.

Where a crash-and-restart used to take about 13 ms, only about 0.7 ms of that was QNX itself: spawn 0.23 ms, loading 0.31 ms, teardown 0.10 ms, `name_attach` 0.02 ms. The rest was our own harness (about 9 ms) and the core dump (about 3 ms).

## How it works

1. **Marker.** The program under test calls `rt_mark()` at the start of its risky code, which raises GPIO17 (pin 11).
2. **Injector.** An 11-instruction program in the Pi 5's own I/O chip (RP1) watches that pin. After the programmed delay it fires the wake on GPIO23 (pin 16), inside the chip, so no wire is needed.
3. **Shot.** The wake reaches the program as a QNX interrupt event. The program reports how the shot ended: OK, LOST, CORRUPT, or it crashes and is restarted.
4. **Search.** Racetrack picks the next delay from the results so far. It does a coarse pass, then samples densely only near the borders.

The injector lives in the RP1's **PIO** (programmable I/O): a tiny co-processor that drives pins with nanosecond timing, independent of the CPU. QNX had no driver for it, so we wrote one.

### Two injectors

| | V1: external | V2: on-board (default) |
| --- | --- | --- |
| Hardware | Raspberry Pi Debug Probe (RP2040) with our firmware, 3 wires | Nothing extra: the Pi 5's own RP1 |
| Step | 8 ns | 5 ns |
| Control | USB, about 1 ms round trip per command | Direct register write, about 1.7 µs per shot |
| Role | Independent cross-check | Main tool |

Both find the same race window: in back-to-back sweeps their zone borders agree within 1 to 2 µs ([results/v2/summary.md](results/v2/summary.md)). V1's firmware is open source in [`firmware/injector/`](firmware/injector/).

## QNX features used

The hackathon asks where the QNX-specific work is. These are the main places:

| QNX feature | Where | What it does here |
| --- | --- | --- |
| `InterruptAttachEvent` → pulse → `MsgReceive` | `src/common/rp1.c`, `src/libmarker/marker.c`, `src/cluster/cluster.c` | Delivers the hardware wake to the program as a message |
| Message passing (`MsgSend`, `MsgReceive`, pulses, `name_attach`/`name_open`) | `src/libmarker/marker.c`, `src/racetrack/racetrack.c` | Outcome reports and control between racetrack and the program |
| `_NTO_CHF_FIXED_PRIORITY` | `src/libmarker/marker.c` (`rt_channel_create()`) | Stops priority inheritance from lowering the program's priority mid-race |
| Resource manager (`resmgr_attach`, `iofunc`) | `src/racetrack/device.c` (`/dev/racetrack`) | Start a test with `echo`, read results with `cat` |
| slm (System Launch and Monitor) | `image/slm-racetrack.xml`, `racetrack -S` | Restarts a crashed program automatically |
| `posix_spawn`, `RLIMIT_CORE` | `src/racetrack/racetrack.c` | Racetrack's own restart, with no core dump under `-F` |
| Priority-inheritance mutex (`PTHREAD_PRIO_INHERIT`) | `src/targets/sensorlog/sensorlog.c` | sensorlog's control version |
| Device memory and I/O privileges (`mmap_device_memory`, `ThreadCtl`) | `src/common/rp1.c`, `src/common/rp1_fw.c`, `src/common/inj_pio.c`, `src/libmarker/marker.c` | Reach the RP1's registers from user space |
| tracelogger (`TraceEvent`, `traceprinter`) | `src/common/rt_trace.h`, `tools/trace-one-shot.sh` | Shows marker → buffer released → wake handler → crash on the kernel's own timeline |
| Custom IFS from the Pi 5 BSP (build 738), `mkifs` | `image/racetrack.build`, `image/Makefile` | The boot image |
| RP1 PIO driver through the RP1 firmware mailbox, MSI-X vector 0 | `src/common/rp1_fw.c`, `src/common/rp1_pio.c`, `src/common/inj_pio.c`, `image/racetrack.build` (`msix-rp1 -i 0,...`) | Our user-space driver for the RP1's PIO and GPIO interrupts |

No changes were made to the QNX kernel or drivers. Everything runs on stock QNX 8.0 and BSP 738; the only BSP change is one option in the image's startup script (`msix-rp1 -i 0`).

## Quick start

You need a Raspberry Pi 5, a microSD card, a serial console cable (or network), and the files from the [latest release](../../releases/latest). No wires on the header: pins 11 and 16 just need to be left free.

1. Copy the Pi 5 firmware files and `ifs-racetrack.bin` to the card, as described in [docs/setup.md](docs/setup.md).
2. Boot the Pi. You get a `#` prompt.
3. Run the self-test, then a test:

```sh
racetrack -I pio -T                                   # self-test: SELFTEST PASS
racetrack -m naive -I pio -A -s 0 -e 30000            # adaptive crash map, default settings
racetrack -m naive -I pio -A --fast -Q -s 0 -e 30000  # quick map in about 40 ms
```

Example output of the adaptive run, saved from the Pi ([results/v2-stretch/va3.txt](results/v2-stretch/va3.txt)):

```text
racetrack -A, mode naive, injector pio
adaptive search 0..30000 ns: coarse step 2000 ns x3, bisect to 50 ns x5, band 9 points x20
zones (edges at the 50 % points):
  LOST            0 ..      8853 ns
  CRASH        8853 ..     21540 ns
  OK          21540 ..     30000 ns
transitions:
  LOST -> CRASH: 50 % at 8853 +- 168 ns, 10-90 % width 2750 ns (7545 .. 10295), bisect bracket 9030 .. 9060, grid 500 ns
  CRASH -> OK: 50 % at 21540 +- 67 ns, 10-90 % width 1183 ns (20765 .. 21948), bisect bracket 22000 .. 22030, grid 500 ns
shots: 348 (coarse 48, bisect 60, band 240) in 2.4 s
uniform sweep at 50 ns x5: 3005 shots, 8.6x the adaptive search
```

How to read it:

- **zones:** what happened at each wake delay after `rt_mark()`. Before 8.9 µs the wake is missed (LOST), from 8.9 to 21.5 µs the program crashes, and after that it is handled (OK). This is the crash map in text form; the [Results](#results) section shows it as a chart.
- **transitions:** where each border is. "50 %" is the delay where half the shots end each way, "±" is its uncertainty, and the "10-90 % width" is how gradual the border is. A wide border means the race itself is fuzzy (see [What we learned](#what-we-learned)).
- **shots:** the adaptive search needed 348 shots. A uniform sweep at the same resolution would need 3,005.

Most of this run's 2.4 s went to crash-and-restart (173 restarts, about 10 ms each). [Speed-ups](#speed-ups) shows how `--fast` cuts that.

Run `racetrack` with no arguments to list every option. The [setup guide](docs/setup.md) shows the expected output at each step, what each self-test failure means, and the optional external injector.

### Test your own program

```sh
racetrack -P /path/to/your_program -I pio -A -s 0 -e 30000
```

Your program needs the marker library (next section).

## Get only the library

If you only want to make your own QNX program testable, you don't need to build this repo.

1. Download `racetrack-marker-v1.0.1-qnx800-aarch64le.zip` from the [latest release](../../releases/latest). It holds the headers, a prebuilt static library, a working example with its Makefile, a short guide and the license.
2. Build against it with the QNX SDP 8.0 toolchain, from inside the unzipped folder:

```sh
qcc -Vgcc_ntoaarch64le -O2 -Iinclude -o your_program your_program.c -Llib -lracetrack-marker
```

3. In your code:

```c
#include <racetrack/marker.h>

static void cycle(void *arg, rt_cycle_reply_t *r)
{
    r->t_marker = rt_mark();   /* right before the risky code */
    /* risky code: the wake may arrive anywhere in here */
    rt_mark_end();
    /* wait for the wake, check your data */
    r->result = ok ? RT_OK : RT_CORRUPT;   /* tell racetrack how the shot ended */
}

int main(void)
{
    rt_open(NULL);                       /* once at startup */
    int chid = rt_channel_create();
    rt_service_attach(chid, "racetrack-your_program");
    return rt_serve(chid, cycle, NULL);
}
```

4. Run it on the Pi with `racetrack -P /path/to/your_program -I pio -A -s 0 -e 30000`.

The Pi still needs the `racetrack` binary, and GPIO interrupts must reach user space. Our boot image has both, so it is the easy path. The full guide, including the pins it uses and common pitfalls, is in [marker/README.md](marker/README.md). To build the zip yourself: `make marker-zip`.

## Build from source

You need QNX SDP 8.0 (gcc 12.2.0) and the Raspberry Pi 5 BSP, build 738, both from [myQNX](https://www.qnx.com/account/). They're licensed by QNX and not included here. We built on Linux and WSL2.

```sh
source ~/qnx800/qnxsdp-env.sh && unset NAME
make                                         # programs and the marker library (qcc)
make marker-zip                              # the library zip
make -C image BSP_ROOT=~/bsp-rpi5-738        # the boot image: build/ifs-racetrack.bin
make test-host                               # host tests
```

The build is reproducible: a fresh clone of `v1.0.1` gives byte-identical files to the release, so you can check them against `MD5SUMS`. Start from a fresh clone or run `make clean` first. Details are in [docs/reproducible-build.md](docs/reproducible-build.md).

Tested on a Raspberry Pi 5 8 GB, revision d04171.

## Repository layout

```
src/racetrack/   the tool
src/common/      RP1 GPIO and PIO driver, the PIO injector
src/libmarker/   the marker library
src/cluster/     test program: cluster stand-in, race-prone and control
src/targets/     test program sensorlog: interrupt-fed buffer, race-prone and control
src/pio_blink/   a standalone PIO demo
marker/          marker library guide and example
firmware/        V1 external injector firmware (RP2040)
image/           QNX boot image build files and slm config
model/           TLA+ model of the race
test/            host tests
tools/           analysis scripts
results/         every measurement behind this README
docs/            setup guide, reproducible build, design notes
```

## What we learned

- **Our instrument was never the limit.** sensorlog's borders are sharp to a few nanoseconds, so the cluster's fuzzy borders are real behaviour of that race.
- **Measure before optimizing.** A crash-and-restart first took about 13 ms, but only about 0.7 ms of that was QNX.
- **The tool can disturb the race.** Starting a hot standby in the background widened the crash window by about 2 µs. That's why every speed-up is opt-in and checked against a normal run.
- **A clean result needs a control.** A known-good version staying clean is what makes the CRASH zone believable.
- **QNX details matter in real-time code.** Priority inheritance on `MsgSend` can quietly lower a real-time receiver's priority unless its channel uses `_NTO_CHF_FIXED_PRIORITY`.

A TLA+ model, checked with TLC, finds both failures (LOST and CRASH) in the race-prone cluster and none in the control. It also explains the fuzzy border: the wake handler reads "am I asleep?" and then draws as two separate steps ([docs/model.md](docs/model.md)).

### Running QNX on a Pi 5: notes for others

- The quick-start image hung after BL31 on our Pi 5. Building the IFS from BSP 738 and loading it at `kernel_address=0x80000` fixed it.
- RP1 GPIO interrupts need MSI-X vector 0 unmasked, and the program must set edge mode itself, because the RP1 driver only does that for devices it knows.
- Handing a pin to the PIO through the RP1 firmware clears that pin's interrupt-enable bit. Racetrack turns it back on.
- Wi-Fi needs `io-sock -m fdt`.
- The WSL build fails unless `NAME` is unset.

## Team

We built Racetrack together as a team of four. We made every design decision together, from moving the injector onto the Pi's own PIO to keeping every speed-up opt-in, and shared the hardware bring-up, testing and write-up.

[@bottom-seal](https://github.com/bottom-seal) \
[@d11nn](https://github.com/d11nn) \
[@77noora](https://github.com/77noora) \
[@alin080417-maker](https://github.com/alin080417-maker)

### How we used AI

Code, firmware, the model and the docs were written with Claude Code, directed and checked by the team. Every number in this README was measured on the real Pi and is stored in `results/`. Formal claims come from the TLC model checker, not from the AI.

## License

[MIT](LICENSE)
