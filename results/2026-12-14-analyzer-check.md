# Logic analyzer check of the injector timing and the status LED

Measured on 2026-12-14 with an 8-channel FX2-based logic analyzer (sigrok `fx2lafw` driver, sigrok-cli 0.7.2).

| Channel | Signal | Pi header pin |
|---|---|---|
| D0 | marker (Pi → injector) | 11 (GPIO17) |
| D1 | wake pulse (injector → Pi) | 13 (GPIO27) |
| D2 | status LED | 15 (GPIO22) |

## Marker-to-wake delay

24 MHz sample rate (41.7 ns per sample), 1M samples, triggered on the rising edge of D0.
Each capture is one shot of `racetrack -m fixed -i /dev/serusb1 -s <d> -e <d> -r 1`.
The delay is measured from the marker's rising edge to the wake pulse's falling edge.

| Requested | Captures | Measured | Error |
|---|---|---|---|
| 1 µs | 1 | 1000.0 ns | 0 |
| 5 µs | 1 | 5041.7 ns | +1 sample |
| 10 µs | 1 | 10000.0 ns | 0 |
| 15 µs | 10 | 15000.0 ns (6), 15041.7 ns (4) | 0 or +1 sample |
| 20 µs | 1 | 20041.7 ns | +1 sample |
| 30 µs | 1 | 30000.0 ns | 0 |
| 45 µs | 1 | 45041.7 ns | +1 sample |
| 60 µs | 1 | 60041.7 ns | +1 sample |

All 17 captures are within one analyzer sample of the requested delay.
The analyzer cannot resolve finer than 41.7 ns, so the injector's own error is below that.
The wake pulse is 1000 ns wide (958 ns in one capture, one sample short), as set by racetrack's `WIDTH 1000`.
Two further captures recorded nothing: the analyzer was not yet armed when the shot fired.

## Status LED during crashes

200 kHz sample rate, 12 s, D2 only. Each run is 4 shots at 15 µs in naive mode, which crash every time.

| Restart | LED dark per crash |
|---|---|
| racetrack restarts the cluster | 7.7 to 9.6 ms |
| racetrack, `-D 1000` (demo) | 1008 to 1010 ms |
| slm restarts the cluster, `cluster-naive-demo` (`-D 1000`) | 1010 to 1011 ms |

Without the demo delay the LED goes dark for less than 10 ms, too short to see.
Demo mode keeps it dark for about 1 s, and both programs print `DEMO MODE: restart slowed by 1000 ms for visibility (not real restart time)`.
