# Build on the workhorse after: source ~/qnx800/qnxsdp-env.sh
CC      = qcc
ARCH   ?= x86_64
CFLAGS  = -Vgcc_nto$(ARCH) -Wall -Wextra -O2 -g -Iinclude
OUT     = build/$(ARCH)
HW      = src/ctucan_hw.c include/ctucan_hw.h include/ctucan_regs.h

all: $(OUT)/ctucan-probe $(OUT)/ctucan-loopback $(OUT)/ctucan-diag $(OUT)/ctucan-stress

$(OUT)/ctucan-probe: tools/ctucan-probe.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lpci

$(OUT)/ctucan-loopback: tools/ctucan-loopback.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-loopback.c src/ctucan_hw.c -lpci

clean:
	rm -rf build

.PHONY: all clean

$(OUT)/ctucan-diag: tools/ctucan-diag.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-diag.c src/ctucan_hw.c -lpci

$(OUT)/ctucan-stress: tools/ctucan-stress.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-stress.c src/ctucan_hw.c -lpci
