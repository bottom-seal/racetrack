# Reproducing the release build

The same sources build into byte-identical files: every program, the marker library, the marker zip and the boot image. Two separate checkouts in different folders, built a minute apart, give the same MD5 for each file.

## What you need

These are the versions the release was built with. Other versions build, but the bytes will differ.

| Tool | Version |
|---|---|
| QNX SDP | 8.0, `ntoaarch64-gcc` 12.2.0 (`QNX8.0.0-ra7e8d3cd…-1008`) |
| GNU ar | 2.43.0 (qnx800 build) |
| Raspberry Pi 5 BSP | `BSP_raspberrypi-bcm2712-rpi5_be-800`, build 738, SVN 1032634 |
| zip | Info-ZIP 3.0 |

The SDP and the BSP come from myQNX under their own licences. They are not in this repo.

## Build

Start from a fresh clone, or run `make clean` first. A `build/` folder left from an older build can hold files that `make` does not rebuild, and those files will not match.

```sh
source ~/qnx800/qnxsdp-env.sh && unset NAME
git checkout <tag>
make && make marker-zip
make -C image BSP_ROOT=/path/to/bsp-rpi5-738
md5sum build/ifs-racetrack.bin build/racetrack-marker-*.zip build/aarch64le/*
```

Compare the MD5 values with the `MD5SUMS` file published with the release.

## What makes it reproducible

- **Image file times:** `mkifs -nn` sets every file time in the image to 0. Without it, the image records when each file was built. See the QNX [mkifs reference](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/m/mkifs.html): with `-n`, "the checksum value is the same on all identical builds".
- **Checkout path:** the buildfile names the repo as `/home/lmz/racetrack`. `image/Makefile` writes a copy with the real checkout path into `build/racetrack.build`, so the image builds from any folder.
- **Library archive:** `ar rcsD` (deterministic mode) leaves out timestamps and owner IDs, which ar would otherwise store in `libracetrack-marker.a`.
- **Zip:** every file in the zip gets the time of the last commit, the entries are always in the same order, and `zip -X -D` leaves out extra fields and folder entries.
- **Version string:** the programs embed `git describe` (for example `v1.0`), so a build from a tag matches only a build of that same tag.
