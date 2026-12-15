# Build the Racetrack QNX boot image for the Raspberry Pi 5.
#   source ~/qnx800/qnxsdp-env.sh && unset NAME && make -C image
# Reuses the BSP install tree; nothing from the BSP is copied into this repo.

BSP_ROOT ?= /home/lmz/bsp-rpi5-738
# mkifs runs from the BSP images dir, so the buildfile's relative
# [search=../install/...] paths resolve the same way as in the BSP Makefile.
BSP_IMAGES := $(BSP_ROOT)/images
INSTALL := ../install

# The buildfile names this repo as /home/lmz/racetrack; a copy with the real path is generated
# so the image builds from any checkout.
REPO := $(abspath ..)
BUILDFILE_SRC := $(abspath racetrack.build)
BUILDFILE := $(abspath ../build/racetrack.build)
# -nn: every file time in the image is 0, so the same sources give a byte-identical image
# (QNX mkifs docs: "mkifs sets the modification times of all files to 0").
MKIFSFLAGS ?= -nn
OUT_DIR := $(abspath ../build)
IFS := $(OUT_DIR)/ifs-racetrack.bin

.PHONY: all clean
all: $(IFS)

$(IFS): $(BUILDFILE_SRC) FORCE
	@test -n "$(QNX_TARGET)" || { echo "QNX_TARGET unset: source ~/qnx800/qnxsdp-env.sh" >&2; exit 1; }
	mkdir -p $(OUT_DIR)
	sed 's|/home/lmz/racetrack|$(REPO)|g' $(BUILDFILE_SRC) > $(BUILDFILE)
	cd $(BSP_IMAGES) && mkifs -v -r$(INSTALL) $(MKIFSFLAGS) $(BUILDFILE) $@

clean:
	rm -f $(IFS)

# Always rebuild: [+optional] project binaries may have changed outside make's view.
FORCE:
