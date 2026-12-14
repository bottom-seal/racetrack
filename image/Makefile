# Build the Racetrack QNX boot image for the Raspberry Pi 5.
#   source ~/qnx800/qnxsdp-env.sh && unset NAME && make -C image
# Reuses the BSP install tree; nothing from the BSP is copied into this repo.

BSP_ROOT ?= $(HOME)/bsp-rpi5-738
# mkifs runs from the BSP images dir, so the buildfile's relative
# [search=../install/...] paths resolve the same way as in the BSP Makefile.
BSP_IMAGES := $(BSP_ROOT)/images
INSTALL := ../install
# racetrack.build names the project's own files as ${RACETRACK_ROOT}/...; mkifs expands
# environment variables in buildfiles (QNX 8.0 mkxfs, "Processing of variables in input files").
export RACETRACK_ROOT := $(abspath ..)

BUILDFILE := $(abspath racetrack.build)
OUT_DIR := $(abspath ../build)
IFS := $(OUT_DIR)/ifs-racetrack.bin

.PHONY: all clean
all: $(IFS)

$(IFS): $(BUILDFILE) FORCE
	@test -n "$(QNX_TARGET)" || { echo "QNX_TARGET unset: source ~/qnx800/qnxsdp-env.sh" >&2; exit 1; }
	mkdir -p $(OUT_DIR)
	cd $(BSP_IMAGES) && mkifs -v -r$(INSTALL) $(MKIFSFLAGS) $(BUILDFILE) $@

clean:
	rm -f $(IFS)

# Always rebuild: [+optional] project binaries may have changed outside make's view.
FORCE:
