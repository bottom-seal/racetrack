# racetrack-marker: make any QNX program a racetrack target

racetrack finds race conditions between a program's own code and an interrupt. It fires the
interrupt at a chosen nanosecond inside a code region, shot after shot, and maps which delays
break the program. This library is the small piece a program links to become such a target.

Built for **QNX SDP 8.0, aarch64le, Raspberry Pi 5** (the wake comes from the PIO injector inside
the Pi's RP1 chip, or from an external probe).

## What's in this folder

| Path | What it is |
|---|---|
| `include/racetrack/marker.h` | The API (marker, wake interrupt, service, outcomes) |
| `include/racetrack/marker_proto.h` | The racetrack <-> target protocol (plain C) |
| `lib/libracetrack-marker.a` | The library, prebuilt (in the release zip; in the repo, `make` builds it) |
| `example/pair.c` | A complete ~120-line target with a real race (torn two-word record) |
| `example/Makefile` | Builds the example against this folder |

## Use it in 4 steps

1. **Mark the region to probe** and report an outcome per cycle:
   ```c
   #include <racetrack/marker.h>

   static void cycle(void *arg, rt_cycle_reply_t *r)
   {
       r->t_marker = rt_mark();       /* GPIO17 high: the probed region starts */
       ...the code under test...
       rt_mark_end();
       ...wait for the wake, check your data...
       r->result = ok ? RT_OK : RT_CORRUPT;   /* or RT_LOST, RT_NOWAKE */
   }
   ```
2. **Take the wake** either as a QNX pulse on your channel (`rt_wake_attach_pulse()`), or in your own
   interrupt thread (`rt_wake_attach_event()` with `SIGEV_INTR`, then `InterruptWait()` and
   `rt_wake_take()`), as `example/pair.c` does.
3. **Serve racetrack:**
   ```c
   rt_open(NULL);                                  /* pins, RP1 registers, wake pin */
   int chid = rt_channel_create();
   rt_service_attach(chid, "racetrack-myprog");
   return rt_serve(chid, cycle, NULL);
   ```
4. **Build and hunt** (on the Pi, as root):
   ```sh
   qcc -Vgcc_ntoaarch64le -O2 -Iinclude -o myprog myprog.c -Llib -lracetrack-marker
   racetrack -P /path/myprog -I pio -s 0 -e 20000 -t 500 -r 5          # a sweep
   racetrack -P /path/myprog -I pio -A -s 0 -e 20000                    # adaptive map
   ```
   racetrack starts the program, tells it its service name (`RACETRACK_SERVICE`) and wake pin,
   restarts it after a crash (CRASH is decided by racetrack), and prints the map.

## Try the example

```sh
cd example && make                 # needs qcc from QNX SDP 8.0 (source qnxsdp-env.sh)
racetrack -P /path/pair -I pio -s 0 -e 20000 -t 500 -r 5 -- -m naive   # CORRUPT for ~5 us
racetrack -P /path/pair -I pio -s 0 -e 20000 -t 500 -r 5 -- -m fixed   # OK everywhere
```

## Things to know

- Run as root: the library needs I/O privileges (`ThreadCtl(_NTO_TCTL_IO)`) for the RP1 registers.
- Pins touched: marker GPIO17 (header pin 11), status LED GPIO22 (pin 15), wake GPIO23 (pin 16,
  PIO injector, no wire) or GPIO27 (pin 13, external probe). Nothing else.
- The wake interrupt is shared by all of GPIO bank 0: always check `rt_wake_is_mine()` (or use
  `rt_wake_take()`).
- Accept `-W us` (the wake timeout) in your program if you use racetrack `--fast`, which passes it on.
- Outcomes: OK 0, LOST 1, NOWAKE 2, CRASH 3 (racetrack's), CORRUPT 4.

More: `docs/design.md` in the racetrack repository ("V3: any QNX program"). License: MIT.
