<!-- Experiment record, copied unchanged from the notes written during the runs (2026-12-15). Raw files stayed in the workspace. -->

# Marker library package: example target on the Pi

- **Owner, 2026-12-15 20:20:** "package the marker library as a self-contained folder with a header, example and short guide, and build a prebuilt zip for QNX 8.0 aarch64 to attach to the GitHub release when we publish".
- **What it is:** `marker/README.md` (the guide), `marker/example/pair.c` (example target), and `make marker-zip`.

## E1. Is the zip self-contained?
- Unpacked it into an empty /tmp folder and ran `make` in its `example/`.
- It built with no warnings into an AArch64 binary. PASS.

## E2. Example on the Pi, first version (gap 5 us)
- naive, 0–12 us at 0.5 us × 5: only 6 CORRUPT out of 125, scattered; fixed: 125/125 OK.
- **Problem:** the expected 5 us window was mostly missing.
- **Diagnosis:** with a 50 us gap, shots at 0–2 us were mostly OK and every shot from 4 us on was CORRUPT.
  - So the update's first write only became visible to the reading core about 4–5 us after the marker, although the wake thread ran at pi_delay ~3 us.
  - That late visibility hid most of a 5 us window. The cause is not proven; my guess is that the marker's register write over PCIe delays the later stores.
- **Fix:** default gap 20 us, and the guide says what to expect.

## E3. Example on the Pi, final (gap 20 us)
- **naive, 0–30 us at 1 us × 5:** OK at 0–2 us (1 CORRUPT in 5), mixed at 3–4 us, CORRUPT 5/5 at 5–17 us, OK 5/5 from 18 us. Totals: OK 79, CORRUPT 76.
- **fixed:** OK 155/155.
- **Adaptive:** OK->CORRUPT at 2315 ± 124 ns, CORRUPT->OK at 17287 ± 6 ns (453 shots).
- **Verdict:** PASS. Merged into main (e142247).
