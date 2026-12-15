# Racetrack: builds the QNX 8.0 aarch64le binaries. Source the SDP environment (qnxsdp-env.sh) first.
# SPDX-License-Identifier: MIT

CC      = qcc
CFLAGS  = -Vgcc_ntoaarch64le -O2 -Wall -Wextra -Isrc/common -Isrc/libmarker
LDFLAGS = -Vgcc_ntoaarch64le
AR      = ntoaarch64-ar
OUT     = build/aarch64le
OBJ     = $(OUT)/obj

COMMON_OBJS = $(OBJ)/common/rp1.o
HEADERS     = $(wildcard src/*/*.h src/*/*/*.h src/libmarker/racetrack/*.h)
# Every src/<name>/<name>.c becomes the program build/aarch64le/<name>.
PROGRAMS    = $(foreach p,cluster racetrack pio_blink,$(if $(wildcard src/$(p)/$(p).c),$(OUT)/$(p)))
# Target programs built on the marker library: src/targets/<name>/<name>.c.
TARGETS     = $(OUT)/sensorlog

# The marker library a target program links (racetrack/marker.h): its own code plus rp1.c.
MARKER_LIB  = $(OUT)/libracetrack-marker.a
MARKER_OBJS = $(OBJ)/libmarker/marker.o $(OBJ)/libmarker/marker_proto.o $(COMMON_OBJS)

all: $(MARKER_LIB) $(PROGRAMS) $(TARGETS) $(OUT)/cluster-static

$(MARKER_LIB): $(MARKER_OBJS)
	rm -f $@
	$(AR) rcsD $@ $^   # D: no timestamps, so the archive is reproducible

$(OUT)/cluster: $(OBJ)/cluster/cluster.o $(MARKER_LIB)
$(OUT)/sensorlog: $(OBJ)/targets/sensorlog/sensorlog.o $(MARKER_LIB)
# The same cluster linked statically (opt-in variant, `racetrack -c .../cluster-static`): a restart
# skips the dynamic loader, ~0.3 ms of the ~0.8 ms on the Pi (results/speed2). The default stays dynamic.
$(OUT)/cluster-static: $(OBJ)/cluster/cluster.o $(MARKER_LIB)
	$(CC) $(LDFLAGS) -static -o $@ $^
$(OUT)/racetrack: $(OBJ)/racetrack/racetrack.o $(OBJ)/racetrack/device.o $(OBJ)/racetrack/adaptive.o $(OBJ)/racetrack/quick.o $(OBJ)/racetrack/opts.o \
                  $(OBJ)/racetrack/spawn_env.o $(COMMON_OBJS) $(OBJ)/libmarker/marker_proto.o \
                  $(OBJ)/common/inj_pio.o $(OBJ)/common/rp1_pio.o $(OBJ)/common/rp1_fw.o
$(OUT)/racetrack: LDLIBS = -lm
# The version in the result files' header (# racetrack <version> <argv>): git describe, rewritten
# only when it changes, so racetrack.o is rebuilt for a new commit.
RT_VERSION := $(shell git describe --always --dirty 2>/dev/null || echo unknown)
$(OBJ)/version.txt: FORCE
	@mkdir -p $(dir $@)
	@echo '$(RT_VERSION)' | cmp -s - $@ || echo '$(RT_VERSION)' > $@
$(OBJ)/racetrack/racetrack.o: $(OBJ)/version.txt
$(OBJ)/racetrack/racetrack.o: CFLAGS += -DRT_VERSION='"$(RT_VERSION)"'
$(OUT)/pio_blink: $(OBJ)/pio_blink/pio_blink.o $(OBJ)/common/rp1_fw.o $(OBJ)/common/rp1_pio.o

$(PROGRAMS) $(TARGETS):
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(OBJ)/%.o: src/%.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# Host-side unit test of the adaptive search (plain gcc, no QNX): a simulated noisy race.
HOSTCC = gcc
test-host: build/host/adaptive_test build/host/marker_proto_test build/host/sensorlog_test build/host/opts_test build/host/spawn_env_test
	build/host/adaptive_test
	build/host/opts_test
	sh tools/csv-header-test.sh
	build/host/marker_proto_test
	build/host/sensorlog_test
	build/host/spawn_env_test

build/host/spawn_env_test: test/spawn_env_test.c src/racetrack/spawn_env.c src/racetrack/spawn_env.h src/libmarker/racetrack/marker_proto.h
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -Isrc/racetrack -Isrc/libmarker -o $@ test/spawn_env_test.c src/racetrack/spawn_env.c

build/host/adaptive_test: test/adaptive_test.c src/racetrack/adaptive.c src/racetrack/quick.c src/racetrack/adaptive.h
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -Isrc/racetrack -o $@ test/adaptive_test.c src/racetrack/adaptive.c src/racetrack/quick.c -lm -pthread

build/host/opts_test: test/opts_test.c src/racetrack/opts.c src/racetrack/opts.h
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -Isrc/racetrack -o $@ test/opts_test.c src/racetrack/opts.c

build/host/marker_proto_test: test/marker_proto_test.c src/libmarker/marker_proto.c src/libmarker/racetrack/marker_proto.h
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -Isrc/libmarker -o $@ test/marker_proto_test.c src/libmarker/marker_proto.c

build/host/sensorlog_test: test/sensorlog_test.c src/targets/sensorlog/record.h src/libmarker/racetrack/marker_proto.h
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -Wextra -Isrc/libmarker -Isrc/targets/sensorlog -o $@ test/sensorlog_test.c

clean:
	rm -rf build

.PHONY: all clean test-host FORCE
FORCE:
.SECONDARY:

# ---- the marker library as a package (marker/: guide + example) ----
# The example target is built with everything else, so the guide's example is proven to compile.
all: $(OUT)/pair
$(OUT)/pair: marker/example/pair.c $(MARKER_LIB)
	$(CC) $(CFLAGS) -o $@ marker/example/pair.c $(MARKER_LIB)

# make marker-zip: build/racetrack-marker-<version>-qnx800-aarch64le.zip, a self-contained folder with
# the headers, the prebuilt library, the example and the guide (for the GitHub release).
MARKER_PKG = racetrack-marker-$(RT_VERSION)-qnx800-aarch64le
.PHONY: marker-zip
marker-zip: $(MARKER_LIB) $(OUT)/pair
	rm -rf build/$(MARKER_PKG) build/$(MARKER_PKG).zip
	mkdir -p build/$(MARKER_PKG)/include/racetrack build/$(MARKER_PKG)/lib build/$(MARKER_PKG)/example
	cp src/libmarker/racetrack/marker.h src/libmarker/racetrack/marker_proto.h build/$(MARKER_PKG)/include/racetrack/
	cp $(MARKER_LIB) build/$(MARKER_PKG)/lib/
	cp marker/example/pair.c marker/example/Makefile build/$(MARKER_PKG)/example/
	cp marker/README.md LICENSE build/$(MARKER_PKG)/
	# same sources -> same zip: file times from the last commit, fixed order, no extra fields
	T=$$(git log -1 --format=%cd --date=format:%Y%m%d%H%M.%S 2>/dev/null || echo 202601010000); \
	  find build/$(MARKER_PKG) -exec touch -h -t $$T {} +
	cd build && find $(MARKER_PKG) | LC_ALL=C sort | TZ=UTC zip -qX -D $(MARKER_PKG).zip -@
	@echo "built build/$(MARKER_PKG).zip"
