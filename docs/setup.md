# Set up and run Racetrack

DRAFT for owner review.

This guide builds the Racetrack boot image, wires the injector to a Raspberry Pi 5, and runs a race-window sweep on QNX 8.0.
For the design, see [docs/design.md](design.md).
For measured results, see [results/summary.md](../results/summary.md).

## What you need

Hardware:

- A Raspberry Pi 5. The project used the 8 GB model.
- A microSD card.
- Two Raspberry Pi Debug Probes:
  - The **console probe** connects the UART on the Pi 5 3-pin debug connector to a USB port on your PC.
  - The **injector probe** runs the `racetrack-injector` firmware.
- Three jumper wires.

Software, on a Linux or WSL2 host:

- QNX SDP 8.0, installed in `~/qnx800`.
- The Raspberry Pi 5 BSP 738, built as its own instructions describe. The image build reuses its `images` and `install` directories.
- Python 3, to regenerate the results.
- Pico SDK 2.x, Arm GNU Toolchain and CMake, to build the injector firmware.
- Java 11 or later and `tla2tools.jar`, to check the model. These are optional.

## Flash the injector firmware

The firmware is in `firmware/injector/`. It needs the Pico SDK 2.x, the Arm GNU Toolchain (`arm-none-eabi-gcc`) and CMake.

1. Build it:

   ```sh
   export PICO_SDK_PATH=/path/to/pico-sdk
   cmake -S firmware/injector -B build/injector -DPICO_BOARD=pico
   cmake --build build/injector
   ```

2. Hold **BOOTSEL** on the injector probe and connect it to your PC over USB.
   A drive named `RPI-RP2` appears.
   If the probe already runs this firmware, opening its serial port at 1200 baud does the same without the button.
3. Copy `build/injector/racetrack_injector.uf2` to that drive.
   The probe restarts with the new firmware.
4. Check it: send `INFO` on the probe's serial port. The reply starts with `INFO racetrack-injector`.

## Wire the injector to the Pi

Use the cable on the injector probe's **U** port:

| Wire | Probe pin | Pi 5 header pin | Pi signal |
|---|---|---|---|
| Orange | TX, GP4 | 13 | GPIO27, wake into the Pi |
| Yellow | RX, GP5 | 11 | GPIO17, marker out of the Pi |
| Black | GND | 9 | GND |

Then make these connections:

1. Connect the injector probe's USB cable to any USB port on the Pi 5. QNX shows it as `/dev/serusb1` through `devc-serusb`.
2. Leave the console probe connected to your PC. The console runs at 115200 baud.

Why it is wired this way:

- Each direction has its own pin, so the marker and the wake pulse never share a wire.
- The wake line is active-low with a pull-up. A loose wire reads as "no wake", not as a false wake.
- The ground wire gives both boards the same reference level.
- The injector is connected to the Pi, so the whole experiment runs on QNX and needs no PC during a sweep.

### Optional: status LED

Connect GPIO22 (header pin 15) to a resistor (220 Ω to 1 kΩ), the resistor to the LED's long leg, and the LED's short leg to GND (pin 14).
The LED is on while the cluster is running and off while it is crashed or restarting.
A normal restart takes about 10 ms, too short to see. To make each crash visible, add `-D 1000` to `racetrack` (or start the `cluster-naive-demo` slm component): the cluster then stays dark for 1 s per crash, and both programs print `DEMO MODE` on every restart.

### Optional: logic analyzer

Any sigrok-supported analyzer works. We used an 8-channel FX2-based one with the `fx2lafw` driver (on Windows, install the WinUSB driver for it with Zadig).
A Pi header pin takes one jumper, so share each signal through a breadboard row: Pi pin, injector wire and analyzer channel in the same row.

| Analyzer | Signal | Pi header pin |
|---|---|---|
| CH1 (D0) | marker | 11 |
| CH2 (D1) | wake | 13 |
| CH3 (D2) | LED | 15 |
| GND | ground | any GND pin |

To check the injector timing, capture at 24 MHz, triggered on the rising edge of CH1, and fire one shot:

```sh
sigrok-cli -d fx2lafw --config samplerate=24m --samples 1000000 --channels D0,D1,D2 --triggers D0=r --wait-trigger -O csv -o shot.csv
```

The wake pulse's falling edge on CH2 should come the requested delay after the marker's rising edge on CH1.
Our measurements are in `results/2026-12-14-analyzer-check.md`.

## Build the image

1. Clone the repo, then enable the commit hooks once per clone:

	```sh
	tools/setup-dev.sh
	```

2. Load the SDP environment. In WSL, also unset `NAME`, because the BSP makefiles use that variable for their own purpose:

	```sh
	source ~/qnx800/qnxsdp-env.sh
	unset NAME
	```

3. Build the programs and the image. `BSP_ROOT` defaults to `$HOME/bsp-rpi5-738`. Pass it if your BSP is elsewhere:

	```sh
	make
	make -C image BSP_ROOT=/path/to/bsp-rpi5-738
	```

The image is `build/ifs-racetrack.bin`.

## Prepare the SD card

1. Back up `config.txt` on the boot partition.
2. Copy `build/ifs-racetrack.bin` to the boot partition.
3. Set these two lines in `config.txt`. The image is linked for address `0x80000`, so the second line is required:

	```
	kernel=ifs-racetrack.bin
	kernel_address=0x80000
	```

4. Optional: to join WiFi, put a `wpa_supplicant.conf` on the boot partition. The image mounts that partition at `/var/boot` and starts WiFi only when the file exists.

The boot partition also needs the Raspberry Pi 5 firmware files and device trees.
The simplest way to get them is to write the QNX 8.0 quick-start image for the Raspberry Pi 5 to the card first, then add `ifs-racetrack.bin` next to it.

## Check the wiring

Boot the Pi and log in on the console. Run one short sweep in fixed mode, where every shot should be OK:

```sh
racetrack -m fixed -i /dev/serusb1 -s 30000 -e 30000 -t 1000 -r 3
```

| Output | Meaning |
|---|---|
| `OK 3` and `injector MISS 0` | Wiring is correct. |
| `injector MISS 3` | The injector never saw the marker. Check the yellow wire on pin 11. |
| `NOWAKE 3` with `injector MISS 0` | The pulse never reached the Pi. Check the orange wire on pin 13. |
| Both of the above | Orange and yellow are probably swapped, or ground (pin 9) is missing. |

## Run a sweep

Racetrack and the cluster are in the image as `/usr/bin/racetrack` and `/usr/bin/cluster`.

Run one sweep and write a CSV:

```sh
racetrack -m naive -i /dev/serusb1 -s <start_ns> -e <stop_ns> -t <step_ns> -r <repeats> -o out.csv
```

Use `-m fixed` for the fixed version.

To copy the CSV off the Pi, write it to the boot partition, which the image mounts at `/var/boot`:

```sh
cp out.csv /var/boot/
```

Then power off, and read the file from the SD card on your PC.
If the Pi is on WiFi, you can use `scp` instead. The image's `sshd` allows root login with a key only, so add your public key to `/root/.ssh/authorized_keys` first.

### Run it as a resource manager

```sh
racetrack -d -i /dev/serusb1 &
echo "sweep 0 30000 1000 10" > /dev/racetrack
cat /dev/racetrack
```

### Let slm restart the cluster

`slm` owns the cluster and restarts it after a crash. `racetrack -S` connects to that cluster:

```sh
slm -V -R 600/min -s cluster-naive /etc/slm-racetrack.xml &
racetrack -S -m naive -i /dev/serusb1 -s <start_ns> -e <stop_ns> -t <step_ns> -r <repeats> -o out.csv
```

To switch to the fixed version:

```sh
slmctl "stop cluster-naive" "start cluster-fixed"
```

### Record a kernel trace

1. Stop `slm` and any running `cluster` or `racetrack`.
2. Copy `tools/trace-one-shot.sh` to the Pi.
3. Run it as root. The script expects the programs in `/tmp` by default. Point it at the image copies:

	```sh
	RACETRACK=/usr/bin/racetrack CLUSTER=/usr/bin/cluster ./trace-one-shot.sh naive 15000
	```

The script writes `rt-trace-naive-15000.txt`, a `.csv`, and `rt.kev` to `/tmp`. The `.kev` file opens in the Momentics System Profiler.

## Regenerate the results

Put the sweep CSVs in `results/`, then run:

```sh
python3 tools/make-results.py
```

The script rewrites `results/summary.md` and `results/crash-map.svg`. Never edit these files by hand.

## Check the model

```sh
JAVA=/path/to/java TLA2TOOLS=/path/to/tla2tools.jar model/run.sh
```

The naive model breaks `NoCrash` and `NoLostWake`. The fixed model passes. See [docs/model.md](model.md).
