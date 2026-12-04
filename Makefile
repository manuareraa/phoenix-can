# Build on the workhorse after: source ~/qnx800/qnxsdp-env.sh
CC      = qcc
ARCH   ?= x86_64
CFLAGS  = -Vgcc_nto$(ARCH) -Wall -Wextra -O2 -g
OUT     = build/$(ARCH)

all: $(OUT)/ctucan-probe

$(OUT)/ctucan-probe: tools/ctucan-probe.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lpci

clean:
	rm -rf build

.PHONY: all clean
