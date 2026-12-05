# Tidal - build with the QNX SDP 8.0 toolchain (qcc).
#   source ~/qnx800/qnxsdp-env.sh
#   make                # x86_64 (QEMU / PC)
#   make ARCH=aarch64le # Raspberry Pi 5 / ARM targets
ARCH     ?= x86_64
VARIANT  := gcc_nto$(ARCH)
CC       := qcc -V$(VARIANT)
LD_BIN   := $(if $(filter x86_64,$(ARCH)),x86_64-pc-nto-qnx8.0.0-ld,aarch64-unknown-nto-qnx8.0.0-ld)
OUT      := build/$(ARCH)
CFLAGS   := -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Isrc/common -D_QNX_SOURCE
LDLIBS   := -lm -lsecpol

BINS := $(OUT)/tidal-plant $(OUT)/lungsim $(OUT)/ventd $(OUT)/tidal-guard $(OUT)/tidal-web $(OUT)/tidal-stat

all: $(BINS)

$(OUT)/common.o: src/common/common.c src/common/tidal.h | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/tidal-plant: src/plant/tidal-plant.c $(OUT)/common.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(OUT)/lungsim: src/lungsim/lungsim.c $(OUT)/common.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(OUT)/ventd: src/ventd/ventd.c $(OUT)/common.o src/common/breath.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS) -lslog2

$(OUT)/tidal-guard: src/guard/tidal-guard.c $(OUT)/common.o src/common/breath.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS) -lslog2

# The dashboard HTML is linked into the binary as a raw blob.
$(OUT)/index.o: web/index.html | $(OUT)
	cd web && $(LD_BIN) -r -b binary -o ../$@ index.html

$(OUT)/tidal-web: src/web/tidal-web.c $(OUT)/common.o $(OUT)/index.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS) -lsocket

$(OUT)/tidal-stat: src/tools/tidal-stat.c $(OUT)/common.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(OUT):
	mkdir -p $@

clean:
	rm -rf build

.PHONY: all clean
