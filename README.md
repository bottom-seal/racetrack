# Racetrack

**Find, measure and prove fixed race conditions in QNX programs, on real hardware.**

> Built for, and submitted to, the [QNX Global Hackathon 2026](https://qnx.devpost.com/). Everything in this repo was created during the hackathon (November 2 to December 15, 2026).

Racetrack fires an interrupt into a running QNX program at an exact moment inside a chosen code region, shot after shot, nanosecond by nanosecond. It maps which delays break the program, then runs the same map on the fixed version to show the window is gone.

It runs on **QNX 8.0** on a **Raspberry Pi 5** and needs no extra hardware. The interrupt comes from a PIO state machine inside the Pi's own RP1 I/O chip, driven by a QNX driver we wrote for it.

![LED demo: the naive program crashes on every shot and the LED goes dark; the fixed program never crashes](docs/media/led-demo.gif)

*Naive program: every shot at 15 µs crashes it, and the LED goes dark while it restarts (slowed to 1 s so you can see it). Fixed program: 100 shots, 0 crashes. Full video: **[YouTube link to be added]**.*

## What you get

| Part | What it is |
|---|---|
| **`racetrack`** | The race finder. Fires the wake interrupt at a chosen delay after the target raises a marker pin, classifies each shot (`OK`, `LOST`, `CRASH`, `CORRUPT`, `NOWAKE`), restarts crashed targets, and maps the window by sweep or by adaptive search. |
| **RP1 PIO driver for QNX** | Loads and runs PIO programs on the Pi 5's RP1 chip through RP1's firmware mailbox. Nothing like it existed for QNX: Linux has `rp1-pio`, QNX had nothing. Racetrack uses it as a 5 ns-step injector. `pio_blink` is a standalone demo. |
| **Marker library** (`libracetrack-marker`) | A small C library that turns any QNX program into a Racetrack target: mark the region, take the wake, report the outcome. Shipped as a prebuilt zip. |
| **Two demo targets** | `cluster`, a dashboard with a lost-wakeup race (crashes), and `sensorlog`, a logger with a torn-write race (corrupt data). Each has a naive and a fixed version. |
| **Boot image** | A QNX 8.0 IFS for the Pi 5 with all of the above, `slm` configs, and the RP1 interrupt fix that makes GPIO interrupts reach user space. |
| **Pico injector (optional)** | Firmware for a Raspberry Pi Debug Probe that fires the wake from outside the Pi. An independent instrument for cross-checking. |

## Results

### The race window, mapped and then gone

The naive `cluster` checks for pending work, then goes to sleep. A wake interrupt that arrives in between is lost, and the program crashes. Racetrack sweeps the wake from 0 to 60 µs after the marker, 10 shots per µs:

![Crash map: naive LOST 0–7 µs, CRASH 13–22 µs, OK from 25 µs; fixed OK everywhere](results/crash-map.svg)

| | LOST | CRASH | OK |
|---|---|---|---|
| **naive** | 0–7 µs (mixed to 12) | 13–22 µs (mixed 8–24) | from 25 µs |
| **fixed** | none | none | 0–60 µs, every shot |

The fix uses standard QNX: the interrupt is delivered as a pulse that queues on a channel (`InterruptAttachEvent` → `MsgReceive`), so it can't be lost between the check and the sleep. Full data: [results/summary.md](results/summary.md).

### Two independent instruments agree

The same sweep, with the wake from the PIO injector inside the Pi and from the external Pico probe, back to back:

| Injector | LOST | CRASH | OK from |
|---|---|---|---|
| PIO (inside the Pi) | 0–7 µs | 11–21 µs | 24 µs |
| Pico probe (outside) | 0–8 µs | 14–21 µs | 25 µs |

The edges agree within 1–2 µs. Data: [results/v2/summary.md](results/v2/summary.md).

### Any program, not only our demo

`sensorlog` has a different race: a torn two-word record. With the marker library, Racetrack maps it without knowing anything about the program:

| Search | OK→CORRUPT | CORRUPT→LOST | LOST→OK | Shots | Time |
|---|---|---|---|---|---|
| adaptive (`-A`) | 2335 ± 25 ns | 12307 ± 4 ns | 17370 ± 25 ns | 678 | 23 ms |
| adaptive, 5 ns resolution, 3 runs | 2330–2333 ± 1 | 12309–12311 ± 1 | 17356–17362 ± 1 | ~900 | ~30 ms |

The edges sit within 40 ns of the 5 / 15 / 20 µs predicted from the code. The fixed version (a priority-inheritance mutex) is OK on all 255 shots. Data: [results/v3/summary.md](results/v3/summary.md).

### Speed-ups

Mapping the window started at 5.5 s. Most of the time went into restarting the crashed target, and most of that was our own test harness, not QNX: QNX's part of a 9.9 ms restart is about 0.7 ms.

![Time to map the race window, from 5.5 s down to 89 ms (full map) and 40 ms (quick search)](docs/media/speedups.svg)

| Step | What changed | Full map |
|---|---|---|
| First adaptive search | Bisects to each edge, then samples densely only there. A uniform sweep at the same resolution needs 7.6× the shots. | 5.5 s |
| `-X` | Arms each shot through the PIO FIFO registers instead of a firmware call. | 1.79 s |
| `-F` | Skips redundant pin setup, and polls for the restarted target every 50 µs instead of backing off 1, 2, 4 ms. | 0.64 s |
| no core dump | The target's crash no longer waits for `dumper` to write a 1.9 MB core: 3.1 ms → 59 µs per crash. | 0.14 s |
| `cluster-static` | A statically linked target skips the dynamic loader: restart 0.8 → 0.42 ms. | 89 ms |
| `-Q` quick search | Places each shot where it tells the most about an edge per ms it costs, with the model update on 2 threads, overlapped with the restart. | 40 ms |

Every speed-up was checked against the edges: they stay within the target's own 0.6–1.2 µs run-to-run drift. All of them are **off by default**, so a plain run measures exactly as originally measured. `--fast` turns on the ones with no effect on the result, and every result file records which were on. Data: [results/speed2/summary.md](results/speed2/summary.md).

### Hot standby

With `-HH`, a second copy of the target waits ready. After a crash, Racetrack switches to it instead of restarting: **0.15 ms instead of 10 ms**, with the same edges. A faster background mode (`-H`) exists, but it moves the CRASH→OK edge 2–3 µs, so it is opt-in and documented as such. Data: [results/hot-standby/summary.md](results/hot-standby/summary.md).

## Use only the library

To test your own QNX program, you need only the marker library and the `racetrack` binary.

1. Download `racetrack-marker-v1.0.1-qnx800-aarch64le.zip` from the [Releases](../../releases) page. It is self-contained: headers, the prebuilt static library, a short guide, a complete example, and the license.
2. Mark the region to probe, and serve Racetrack:

	```c
	#include <racetrack/marker.h>

	static void cycle(void *arg, rt_cycle_reply_t *r)
	{
	    r->t_marker = rt_mark();          /* the probed region starts */
	    /* ...the code under test... */
	    rt_mark_end();
	    /* ...wait for the wake, check your data... */
	    r->result = ok ? RT_OK : RT_CORRUPT;
	}

	int main(void)
	{
	    rt_open(NULL);
	    int chid = rt_channel_create();
	    rt_service_attach(chid, "racetrack-myprog");
	    return rt_serve(chid, cycle, NULL);
	}
	```

3. Build with QNX SDP 8.0, and run on the Pi as root:

	```sh
	qcc -Vgcc_ntoaarch64le -O2 -Iinclude -o myprog myprog.c -Llib -lracetrack-marker
	racetrack -P /path/myprog -I pio -A -s 0 -e 30000
	```

The Pi needs `racetrack`, and GPIO interrupts must reach user space. Our boot image has both, so it is the easy path; the `racetrack` binary is also on the Releases page. The full guide is in [marker/README.md](marker/README.md), and `example/pair.c` in the zip shows a complete target.

## Build and run

You need:
- a Raspberry Pi 5 (we used the 8 GB model, revision d04171), a microSD card and a USB-UART console cable;
- on a Linux or WSL2 host, QNX SDP 8.0 and the Raspberry Pi 5 BSP build 738, both from myQNX.

```sh
source ~/qnx800/qnxsdp-env.sh && unset NAME
make                                         # programs and the marker library (qcc)
make marker-zip                              # the library zip
make -C image BSP_ROOT=~/bsp-rpi5-738        # the boot image: build/ifs-racetrack.bin
```

Put `ifs-racetrack.bin` on the card, then boot. On the Pi's console:

```sh
racetrack -I pio -T                                                  # self-test: SELFTEST PASS
racetrack -m naive -I pio -s 0 -e 30000 -t 1000 -r 5 -o naive.csv    # the race window
racetrack -m fixed -I pio -s 0 -e 30000 -t 1000 -r 5 -o fixed.csv    # the fix: all OK
racetrack -m naive -I pio -A --fast -s 0 -e 30000                    # map the edges fast
```

The step-by-step guide, with the expected output at each step, is [docs/setup.md](docs/setup.md). Every command in it was run on the Pi as written.

The build is reproducible: a release tag rebuilds into byte-identical files. See [docs/reproducible-build.md](docs/reproducible-build.md).

## Evidence of QNX use

| QNX feature | Where |
|---|---|
| Interrupt delivered as an event (`InterruptAttachEvent`, `InterruptUnmask`) | `src/common/rp1.c`, `src/libmarker/marker.c` |
| Pulses and native message passing (`MsgReceive`, `MsgSend`, `ChannelCreate`) | `src/cluster/cluster.c`, `src/libmarker/marker.c`, `src/racetrack/racetrack.c` |
| Name service (`name_attach`, `name_open`, `dispatch_create_channel`) | `src/libmarker/marker.c`, `src/racetrack/racetrack.c` |
| Resource manager: `/dev/racetrack` (`resmgr_attach`, `iofunc`) | `src/racetrack/device.c` |
| Process restart under System Launch and Monitor (`slm`) | `image/slm-racetrack.xml`, `racetrack -S` |
| Device memory (`mmap_device_memory`) | `src/common/rp1.c`, `src/common/rp1_fw.c`, `src/common/inj_pio.c` |
| I/O privileges (`ThreadCtl(_NTO_TCTL_IO)`) | `src/libmarker/marker.c`, `src/racetrack/racetrack.c`, `src/cluster/cluster.c` |
| RP1 PIO driver through the firmware mailbox | `src/common/rp1_fw.c`, `src/common/rp1_pio.c`, `src/pio_blink/pio_blink.c` |
| Priority inheritance (`PTHREAD_PRIO_INHERIT`), the `sensorlog` fix | `src/targets/sensorlog/sensorlog.c` |
| Real-time priorities and `ClockCycles` timing | `src/cluster/cluster.c`, `src/racetrack/racetrack.c` |
| Process spawn and core-dump control (`posix_spawn`, `RLIMIT_CORE`) | `src/racetrack/racetrack.c` |
| Kernel event tracing (`TraceEvent`, `tracelogger`, `traceprinter`) | `src/common/rt_trace.h`, `tools/trace-one-shot.sh` |
| Custom boot image (IFS buildfile, `mkifs`) | `image/racetrack.build`, `image/Makefile` |
| BSP fix: RP1 MSI-X vector 0 unmasked, so GPIO interrupts reach user space | `image/racetrack.build` (`msix-rp1 -i 0,...`) |

Every result file starts with `# racetrack <version> <command line>`. For example, `# racetrack v1.0.1 racetrack -m naive -I pio -s 0 -e 30000 -t 1000 -r 5 -o naive.csv` comes from QNX 8.0 on the Pi 5.

## Repository

| Path | Contents |
|---|---|
| `src/` | `racetrack`, the demo targets, the marker library, the RP1 and PIO code |
| `marker/` | The library's guide and example, packaged by `make marker-zip` |
| `image/` | The IFS buildfile and `slm` config |
| `firmware/injector/` | The optional Pico injector firmware |
| `model/` | A TLA+ model of the race: the naive version breaks `NoCrash`, the fixed one passes ([docs/model.md](docs/model.md)) |
| `results/` | Every measurement behind the numbers above, as CSV and summaries |
| `docs/` | Setup guide, design decisions, reproducible build |
| `test/`, `tools/` | Host tests (`make test-host`) and result scripts |

## Team

- **[bottom-seal](https://github.com/bottom-seal)**: *[role]*
- **[d11nn](https://github.com/d11nn)**: *[contribution]*
- **[77noora](https://github.com/77noora)**: *[contribution]*
- **[alin080417-maker](https://github.com/alin080417-maker)**: *[contribution]*

## License

MIT. See [LICENSE](LICENSE).
