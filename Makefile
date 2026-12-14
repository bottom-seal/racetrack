# Racetrack: builds the QNX 8.0 aarch64le binaries. Source the SDP environment (qnxsdp-env.sh) first.
# SPDX-License-Identifier: MIT

CC      = qcc
CFLAGS  = -Vgcc_ntoaarch64le -O2 -Wall -Wextra -Isrc/common
LDFLAGS = -Vgcc_ntoaarch64le
OUT     = build/aarch64le
OBJ     = $(OUT)/obj

COMMON_OBJS = $(OBJ)/common/rp1.o
HEADERS     = $(wildcard src/*/*.h)
# Every src/<name>/<name>.c becomes the program build/aarch64le/<name>.
PROGRAMS    = $(foreach p,cluster racetrack pio_blink,$(if $(wildcard src/$(p)/$(p).c),$(OUT)/$(p)))

all: $(PROGRAMS)

$(OUT)/cluster: $(OBJ)/cluster/cluster.o $(COMMON_OBJS)
$(OUT)/racetrack: $(OBJ)/racetrack/racetrack.o $(OBJ)/racetrack/device.o $(COMMON_OBJS) \
                  $(OBJ)/common/inj_pio.o $(OBJ)/common/rp1_pio.o $(OBJ)/common/rp1_fw.o
$(OUT)/pio_blink: $(OBJ)/pio_blink/pio_blink.o $(OBJ)/common/rp1_fw.o $(OBJ)/common/rp1_pio.o

$(PROGRAMS):
	$(CC) $(LDFLAGS) -o $@ $^

$(OBJ)/%.o: src/%.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf build

.PHONY: all clean
.SECONDARY:
