# Set up and run Racetrack

DRAFT for owner review.

This guide takes you from nothing to a measured race window on a Raspberry Pi 5 running QNX 8.0:

1. Build the boot image.
2. Prepare the SD card.
3. Check the board with the self-test.
4. Measure the race window, then prove the fix.

The **PIO injector** is built into the Pi 5 and needs no extra hardware and no wires. The external **Pico injector** is optional. Use it as an independent reference measurement.

- For the design, see [docs/design.md](design.md).
- For measured results, see [results/summary.md](../results/summary.md).
- To test your own program, see [marker/README.md](../marker/README.md).

## What you need

Hardware:

- **A Raspberry Pi 5.** We used the 8 GB model: board revision `d04171`, with the D0 stepping of the BCM2712 chip. The boot log shows both. Other revisions have not been tested.
- **A microSD card** of at least 1 GB.
- **A USB-to-UART adapter for the console.** We used a Raspberry Pi Debug Probe on the Pi 5's 3-pin debug connector (the small connector between the HDMI ports). Any 3.3 V USB-UART adapter works.
- **Optional:** a second Debug Probe running the `racetrack-injector` firmware, plus three jumper wires. See [Optional: the Pico injector](#optional-the-pico-injector).
- **Optional:** an LED with a 220 Ω to 1 kΩ resistor, and a logic analyzer.

Software, on a Linux or WSL2 (Ubuntu) host:

- **QNX SDP 8.0,** installed in `~/qnx800`, from myQNX.
- **The Raspberry Pi 5 BSP, build 738,** from myQNX, built as its own `readme.txt` describes. The image build reuses its `images` and `install` folders.
- **`make`, `zip` and `git`.** **Python 3** is needed only to regenerate the result tables.
- **For the optional Pico injector:** Pico SDK 2.x, the Arm GNU Toolchain and CMake.
- **To check the model (optional):** Java 11 or later and `tla2tools.jar`.

## Build

Start from a fresh clone. An old `build/` folder can hold files built before a change to the Makefile, and `make` does not rebuild them.

1. Clone the repo, then turn on the commit hooks. This step is needed only if you will commit:

	```sh
	git clone https://github.com/bottom-seal/racetrack.git racetrack
	cd racetrack
	tools/setup-dev.sh
	```

2. Load the SDP environment. In WSL, also unset `NAME`, because the BSP makefiles use that variable for something else:

	```sh
	source ~/qnx800/qnxsdp-env.sh
	unset NAME
	```

3. Build the programs, the marker library zip and the boot image. `BSP_ROOT` defaults to `$HOME/bsp-rpi5-738`; pass it only if your BSP is somewhere else:

	```sh
	make
	make marker-zip
	make -C image BSP_ROOT=/path/to/bsp-rpi5-738
	```

You get these files:

| File | What it is |
|---|---|
| `build/ifs-racetrack.bin` | The boot image. It contains all the programs below. |
| `build/aarch64le/racetrack` | The race finder. |
| `build/aarch64le/cluster`, `cluster-static` | The demo target: a dashboard ("cluster") with a race between its main loop and its wake interrupt. `cluster-static` is the same program, statically linked, so it restarts faster. |
| `build/aarch64le/sensorlog` | A second demo target, built with the marker library. |
| `build/racetrack-marker-<version>-qnx800-aarch64le.zip` | The marker library, to test your own programs. |

The build is reproducible: a release tag built this way gives byte-identical files. See [docs/reproducible-build.md](reproducible-build.md).

## Prepare the SD card

The boot partition needs the Raspberry Pi 5 firmware files and device trees, and then our image. The simplest way:

1. Write the QNX 8.0 quick-start image for the Raspberry Pi 5 (from myQNX) to the card, and boot it once to check that the board works.
2. Put the card in your PC. On the boot partition (FAT, the only partition Windows shows), back up `config.txt`.
3. Copy `build/ifs-racetrack.bin` to the boot partition.
4. In `config.txt`, comment out every other `kernel=` and `kernel_address=` line, and add these two lines. The image is linked for address `0x80000`, so the second line is required:

	```
	kernel=ifs-racetrack.bin
	kernel_address=0x80000
	```

5. Optional: to join WiFi, put a `wpa_supplicant.conf` on the boot partition. The image mounts that partition at `/var/boot` and starts WiFi only when the file exists.

To go back to the quick-start image, restore the backup of `config.txt`.

## Open the console

1. Connect the console adapter to your PC.
2. Open its serial port at 115200 baud, 8N1, with no flow control. PuTTY, `screen` or `minicom` all work.
3. Power the Pi on. After about 10 seconds the console shows `Welcome to QNX` and a root shell prompt (`#`). There is no login.

All commands below run in this shell. The programs are in the image as `/usr/bin/racetrack`, `/usr/bin/cluster`, `/usr/bin/cluster-static` and `/usr/bin/sensorlog`.

The Pi has no battery-backed clock, so `date` shows 1970. Ignore this.

## Check the board

Run the self-test. It checks the marker and wake pins and fires three test pulses through the PIO injector:

```sh
racetrack -I pio -T
```

The last line must be `SELFTEST PASS`. If it says `SELFTEST FAIL`:

| A `selftest:` line says | Meaning |
|---|---|
| `marker GPIO17 level 1 (want 0)` | Something drives GPIO17 (header pin 11) high. Remove any wire or HAT on pin 11 and retry. |
| `wake GPIO23 level 0 (want 1)` | Something pulls GPIO23 (header pin 16) low. Remove any wire on pin 16 and retry. |
| `fired ... with the marker LOW` or `MISS: PIO did not see the marker rise` | The PIO injector does not see the marker pin. Remove anything on pin 11, then power the Pi off and on and retry. |
| `arm ... failed` or `ERROR` | The PIO injector did not answer. Power the Pi off and on, then retry. If it fails again, check that the card boots the image you built (`kernel=` in `config.txt`). |

The PIO injector drives GPIO23 from inside the Pi's RP1 chip, so nothing needs to be connected to pins 11 or 16. Leave them free, or use them only for the optional LED and logic analyzer below.

## Measure the race window

The cluster has a race between its main loop and its wake interrupt. Racetrack starts the cluster, waits for the marker that the cluster raises when its update starts, and fires the wake interrupt a chosen delay after that marker. Each shot ends in one of these results:

| Result | Meaning |
|---|---|
| `OK` | The cluster handled the wake correctly. |
| `LOST` | The wake came too early and was lost. The cluster waited and timed out. |
| `CRASH` | The wake landed inside the race window and the cluster crashed. Racetrack restarts it and goes on. |
| `NOWAKE` | No wake was seen at all. This is a wiring or injector problem, not the race. |
| `CORRUPT` | The program reported wrong data. Only targets built with the marker library report this, for example `sensorlog`. |

### A full sweep

Fire 5 shots at every delay from 0 to 30 µs, in steps of 1 µs (all values are in nanoseconds):

```sh
racetrack -m naive -I pio -s 0 -e 30000 -t 1000 -r 5 -o naive.csv
```

This takes about 2 seconds. Expected: `LOST` from 0 to about 8 µs, `CRASH` from about 8 to 22 µs, and `OK` after that. The exact edges vary by a few µs from board to board. The last line gives the totals, for example `done, total: OK 41 LOST 45 NOWAKE 0 CRASH 69`. The `restart` line gives the cluster's restart time after each crash, about 10 ms.

Now prove the fix. Run the same sweep on the fixed cluster. Every shot must be `OK`:

```sh
racetrack -m fixed -I pio -s 0 -e 30000 -t 1000 -r 5 -o fixed.csv
```

### Find the edges fast

`-A` searches for the edges adaptively, and `--fast` turns on the speed-ups listed in [Speed options](#speed-options):

```sh
racetrack -m naive -I pio -A --fast -s 0 -e 30000 -J edges.txt -o edges.csv
```

This takes about 0.2 seconds. The summary goes to the console and to `edges.txt`. Look for the `zones` lines, for example `LOST -> CRASH: 50 % at 7950 +- 102 ns` and `CRASH -> OK: 50 % at 21690 +- 84 ns`.

Add `-Q` (quick search) to need even fewer shots, at a little less precision:

```sh
racetrack -m naive -I pio -A -Q --fast -s 0 -e 30000 -J quick.txt -o quick.csv
```

### Speed options

By default Racetrack runs unoptimized, as originally measured, so its results can be compared with earlier runs. Every result file starts with two `#` lines that record the version, the full command line and which optimizations were on.

| Option | What it does | Side effect |
|---|---|---|
| `--fast` | Turns on `-X`, `-F`, the `threads` and `overlap` optimizations, and a short `-W` wake timeout. | None on the measured edges. The reported restart time is no longer the original restart time. |
| `-HH` | Hot standby, safe mode: a second cluster waits ready, and Racetrack switches to it after a crash (about 0.15 ms instead of 10 ms). | None on the edges. It is not part of `--fast`; add it yourself. |
| `-H` | Hot standby, background mode. Faster than `-HH`. | **Moves the CRASH→OK edge about 2 to 3 µs later.** Do not use it to measure edges. |
| `-c /usr/bin/cluster-static` | Uses the statically linked cluster, which restarts in about 0.45 ms. | None on the edges. |

Run `racetrack` with no arguments to list every option.

## Test your own program

Racetrack can drive any program that uses the marker library (`-P`). The image includes `sensorlog`, a small logger with a torn-write race:

```sh
racetrack -P /usr/bin/sensorlog -I pio -s 0 -e 30000 -t 1000 -r 5 -o sensorlog.csv -- -m naive
racetrack -P /usr/bin/sensorlog -I pio -s 0 -e 30000 -t 1000 -r 5 -o sensorlog-fixed.csv -- -m fixed
```

The arguments after `--` go to the program. Expected: the naive run shows `CORRUPT` and `LOST` results, and the fixed run is all `OK`.

To build your own target, unpack `racetrack-marker-<version>-qnx800-aarch64le.zip`. It has the headers, the prebuilt library, a short guide and a complete example (`example/pair.c`). Its guide is the same as [marker/README.md](../marker/README.md).

## Copy results off the Pi

Copy the files to the boot partition, which the image mounts at `/var/boot`:

```sh
cp naive.csv fixed.csv edges.txt /var/boot/
```

Then power the Pi off and read the files from the SD card on your PC.

If the Pi is on WiFi, you can use `scp` instead. The image's `sshd` allows root login with a key only, so first add your public key to `/root/.ssh/authorized_keys` on the Pi.

## More ways to run it

### Let slm restart the cluster

In a real system, QNX's System Launch and Monitor (`slm`) restarts a crashed program, not Racetrack. With `-S`, Racetrack only connects to the cluster that slm runs:

```sh
slm -V -R 600/min -s cluster-naive-pio /etc/slm-racetrack.xml &
racetrack -S -m naive -I pio -s 0 -e 30000 -t 2000 -r 3 -o slm.csv
slay slm
```

`/etc/slm-racetrack.xml` defines these components:

| Component | What it starts |
|---|---|
| `cluster-naive-pio`, `cluster-fixed-pio` | The cluster, for the PIO injector |
| `cluster-naive`, `cluster-fixed` | The cluster, for the Pico injector |
| `cluster-naive-demo` | The naive cluster with a 1 s pause per restart, for the LED demo |
| `sensorlog-naive`, `sensorlog-fixed` | `sensorlog`. Connect with `racetrack -S -N racetrack-sensorlog`. |

To switch from naive to fixed: `slmctl "stop cluster-naive-pio" "start cluster-fixed-pio"`.

Restarts under slm take about as long as Racetrack's own, about 10 ms. In one of our runs a few took up to 160 ms.

### Run it as a resource manager

Racetrack can also run as a QNX resource manager: any program, or the shell, starts a sweep by writing to `/dev/racetrack`, and reads the results back from it.

```sh
racetrack -d -I pio &
echo "sweep 0 30000 1000 5" > /dev/racetrack
cat /dev/racetrack
```

The `sweep` command takes the same start, stop, step and repeat values as `-s`, `-e`, `-t` and `-r`. The sweep runs in the background:

- Right after the `echo`, `cat` shows `state running` and the progress, for example `progress 0/155`.
- When it finishes, after about 2 seconds for this sweep, `cat` shows `state idle`, the totals, and one line per delay with its counts.

To stop the resource manager:

```sh
slay racetrack
```

### Watch the crashes on an LED

Connect GPIO22 (header pin 15) to the resistor, the resistor to the LED's long leg, and the LED's short leg to GND (pin 14).

![LED wiring: pin 15 to a resistor, then the LED, then pin 14](media/led-wiring.svg)

The LED is on while the cluster runs and off while it is crashed or restarting. A normal restart takes about 10 ms, too short to see. `-D 1000` adds a 1 s pause before each restart, so each crash shows as a 1 s blink:

```sh
racetrack -m naive -I pio -s 12000 -e 12000 -t 1000 -r 8 -D 1000
racetrack -m fixed -I pio -s 0 -e 30000 -t 100 -r 300
```

The first command crashes the cluster 8 times, so the LED blinks 8 times. The second fires 90,300 shots at the fixed cluster in about 8 seconds, and the LED stays on throughout. With `-D`, both programs print `DEMO MODE` on every restart, and the reported restart times include the pause.

### Record a kernel trace

1. Stop `slm` and any running `cluster` or `racetrack`.
2. Copy `tools/trace-one-shot.sh` to the Pi.
3. Run it as root. By default the script expects the programs in `/tmp`; point it at the image's copies:

	```sh
	RACETRACK=/usr/bin/racetrack CLUSTER=/usr/bin/cluster ./trace-one-shot.sh naive 15000
	```

The script writes `rt-trace-naive-15000.txt`, a `.csv` and `rt.kev` to `/tmp`. The `.kev` file opens in the Momentics System Profiler.

## Optional: the Pico injector

The Pico injector is a separate RP2040 board with its own clock and power. It gives a measurement fully independent of the Pi. Use it to cross-check the PIO injector's edges.

### Flash the firmware

The firmware is in `firmware/injector/`.

1. Build it:

   ```sh
   export PICO_SDK_PATH=/path/to/pico-sdk
   cmake -S firmware/injector -B build/injector -DPICO_BOARD=pico
   cmake --build build/injector
   ```

2. Hold **BOOTSEL** on the injector probe and connect it to your PC over USB. A drive named `RPI-RP2` appears. If the probe already runs this firmware, opening its serial port at 1200 baud does the same without the button.
3. Copy `build/injector/racetrack_injector.uf2` to that drive. The probe restarts with the new firmware.
4. Check it: open the probe's serial port and send `INFO`. The reply starts with `INFO racetrack-injector`.

### Wire it

Use the cable on the injector probe's **U** port. Power the Pi off before you connect wires.

| Wire | Probe pin | Pi 5 header pin | Pi signal |
|---|---|---|---|
| Orange | TX, GP4 | 13 | GPIO27, wake into the Pi |
| Yellow | RX, GP5 | 11 | GPIO17, marker out of the Pi |
| Black | GND | 9 | GND |

Then connect the injector probe's USB cable to any USB port on the Pi 5. QNX shows it as `/dev/serusb1`.

Why it is wired this way:

- Each direction has its own pin, so the marker and the wake pulse never share a wire.
- The wake line is active-low with a pull-up, so a loose wire reads as "no wake", not as a false wake.
- The ground wire gives both boards the same reference level.

The PIO injector still works with these wires connected. It uses GPIO23, not GPIO27.

### Check the wiring

Use `-i /dev/serusb1` instead of `-I pio`. Run a short sweep on the fixed cluster, where every shot should be OK:

```sh
racetrack -m fixed -i /dev/serusb1 -s 30000 -e 30000 -t 1000 -r 3
```

| Output | Meaning |
|---|---|
| `OK 3` and `injector MISS 0` | Wiring is correct. |
| `injector MISS 3` | The injector never saw the marker. Check the yellow wire on pin 11. |
| `NOWAKE 3` with `injector MISS 0` | The pulse never reached the Pi. Check the orange wire on pin 13. |
| Both of the above | Orange and yellow are probably swapped, or ground (pin 9) is missing. |

All the commands above work with `-i /dev/serusb1` in place of `-I pio`, except `-T`, `-K` and `-X`, which are PIO-only.

## Optional: logic analyzer

Any sigrok-supported analyzer works. We used an 8-channel FX2-based one with the `fx2lafw` driver. On Windows, install the WinUSB driver for it with Zadig.

A Pi header pin takes one jumper, so share each signal through a breadboard row: the Pi pin, the injector wire and the analyzer channel go in the same row.

| Analyzer | Signal | Pi header pin |
|---|---|---|
| CH1 (D0) | marker | 11 |
| CH2 (D1) | wake (Pico injector) | 13 |
| CH3 (D2) | LED | 15 |
| CH4 (D3) | wake (PIO injector, GPIO23) | 16 |
| GND | ground | any GND pin |

To check the injector timing, capture at 24 MHz, triggered on the rising edge of CH1, and fire one shot:

```sh
sigrok-cli -d fx2lafw --config samplerate=24m --samples 1000000 --channels D0,D1,D2 --triggers D0=r --wait-trigger -O csv -o shot.csv
```

The wake pulse's falling edge (CH2 for the Pico injector, CH4 for the PIO injector) should come the requested delay after the marker's rising edge on CH1. Add D3 to `--channels` for the PIO injector. With the PIO injector, `racetrack -I pio -X -K 50` fires 50 shots at delays from 0 to 30 µs, with racetrack driving the marker itself, for this check. Our measurements are in `results/2026-12-14-analyzer-check.md` (Pico injector) and `results/v2-stretch/analyzer-pio-delay.txt` (PIO injector: a constant 7 to 14 ns late). Long captures can drop samples; 16M samples at 24 MHz worked for us.

## Regenerate the results

Put the sweep CSVs in `results/`, then run:

```sh
python3 tools/make-results.py
```

The script rewrites `results/summary.md` and `results/crash-map.svg`. Do not edit these two files by hand.

## Check the model

```sh
JAVA=/path/to/java TLA2TOOLS=/path/to/tla2tools.jar model/run.sh
```

The naive model breaks `NoCrash` and `NoLostWake`. The fixed model passes both. See [docs/model.md](model.md).
