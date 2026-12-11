# Build on the Linux build host after: source ~/qnx800/qnxsdp-env.sh
CC      = qcc
ARCH   ?= x86_64
# FAULT=1 (default): compile in the test-only fault hooks (PHOENIX_CRASH/HANG/POISON_ID); the test
# scripts need them. FAULT=0 or "make release": a build without them (build/<arch>-release), the one to
# deploy. With the hooks out, those variables do nothing.
FAULT  ?= 1
CFLAGS  = -Vgcc_nto$(ARCH) -Wall -Wextra -O2 -g -Iinclude $(if $(filter 1,$(FAULT)),-DPH_FAULT_HOOKS) $(if $(filter aarch64le,$(ARCH)),-DPH_PCI_DIRECT) $(EXTRA)
OUT    ?= build/$(ARCH)
HW      = src/ctucan_hw.c src/ctucan_timing.c include/ctucan_hw.h include/ctucan_timing.h include/ctucan_regs.h

all: $(OUT)/phoenix-fe $(OUT)/phoenix-be $(OUT)/phoenix-be-sja $(OUT)/ctucan-mono $(OUT)/phoenix-sup $(OUT)/phoenix-ham $(OUT)/phoenix-harness $(OUT)/phoenix-fuzz $(OUT)/phoenix-scribble $(OUT)/ctucan-probe $(OUT)/ctucan-loopback $(OUT)/ctucan-diag $(OUT)/ctucan-stress $(OUT)/ctucan-rxptr $(OUT)/phx-hog $(OUT)/phoenix-stat $(OUT)/ctucan-wedge $(OUT)/ctucan-reg $(if $(filter 1,$(FAULT)),$(OUT)/phoenix-be-fakefault) $(OUT)/rs-be $(OUT)/rs-client $(OUT)/phx-isotp

$(OUT)/ctucan-probe: tools/ctucan-probe.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lpci

$(OUT)/ctucan-loopback: tools/ctucan-loopback.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-loopback.c src/ctucan_hw.c src/ctucan_timing.c -lpci

clean:
	rm -rf build

.PHONY: all clean codelab release

release:
	$(MAKE) FAULT=0 OUT=build/$(ARCH)-release all

$(OUT)/ctucan-reg: tools/ctucan-reg.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-reg.c src/ctucan_hw.c src/ctucan_timing.c -lpci

$(OUT)/ctucan-diag: tools/ctucan-diag.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-diag.c src/ctucan_hw.c src/ctucan_timing.c -lpci

$(OUT)/ctucan-stress: tools/ctucan-stress.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-stress.c src/ctucan_hw.c src/ctucan_timing.c -lpci

$(OUT)/ctucan-rxptr: tools/ctucan-rxptr.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-rxptr.c src/ctucan_hw.c src/ctucan_timing.c -lpci

PH      = $(HW) src/phoenix_shm.c src/phoenix_be.c src/phoenix_fe.c include/phoenix_shm.h include/phoenix_be.h include/phoenix_fe.h include/phoenix_devctl.h

$(OUT)/phoenix-fe: tools/phoenix-fe.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-fe.c src/phoenix_fe.c src/phoenix_shm.c

$(OUT)/phoenix-be: tools/phoenix-be.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-be.c src/phoenix_be.c src/phoenix_shm.c src/ctucan_hw.c src/ctucan_timing.c -lpci -lsecpol -Bstatic -lplms -Bdynamic

# Test build: the fault state is read from /tmp/ph-fake-fault (QEMU has no fault confinement). scripts/driver-gaps.sh only.
$(OUT)/phoenix-be-fakefault: tools/phoenix-be.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DPH_FAKE_FAULT -o $@ tools/phoenix-be.c src/phoenix_be.c src/phoenix_shm.c src/ctucan_hw.c src/ctucan_timing.c -lpci -lsecpol -Bstatic -lplms -Bdynamic

# Second controller: SJA1000 (QEMU kvaser_pci), same shared memory and front end. See docs/SJA1000.md.
SJA     = src/phoenix_be_sja.c src/sja1000_hw.c include/sja1000.h
$(OUT)/phoenix-be-sja: tools/phoenix-be-sja.c $(SJA) $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-be-sja.c src/phoenix_be_sja.c src/sja1000_hw.c src/phoenix_shm.c -lpci -Bstatic -lplms -Bdynamic

$(OUT)/ctucan-mono: tools/ctucan-mono.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-mono.c src/phoenix_fe.c src/phoenix_be.c src/phoenix_shm.c src/ctucan_hw.c src/ctucan_timing.c -lpci -lsecpol -Bstatic -lplms -Bdynamic

$(OUT)/phoenix-sup: tools/phoenix-sup.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-sup.c

$(OUT)/phoenix-harness: tools/phoenix-harness.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-harness.c src/phoenix_shm.c src/ctucan_hw.c src/ctucan_timing.c -lpci

$(OUT)/phoenix-ham: tools/phoenix-ham.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-ham.c -Bstatic -lham -Bdynamic

$(OUT)/phoenix-fuzz: tools/phoenix-fuzz.c src/phoenix_shm.c include/phoenix_shm.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-fuzz.c src/phoenix_shm.c

# Test only: writes impossible values into the back-end part (scripts/corrupt.sh).
$(OUT)/phoenix-scribble: tools/phoenix-scribble.c src/phoenix_shm.c include/phoenix_shm.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-scribble.c src/phoenix_shm.c

$(OUT)/phx-hog: tools/phx-hog.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O0 -o $@ $<

$(OUT)/phoenix-stat: tools/phoenix-stat.c include/phoenix_devctl.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-stat.c -Bstatic -lplms -Bdynamic

$(OUT)/ctucan-wedge: tools/ctucan-wedge.c $(HW)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/ctucan-wedge.c src/ctucan_hw.c src/ctucan_timing.c -lpci

# Restartable-driver template (template/, docs/CODELAB.md)
RS      = template/rs_state.c template/rs_state.h template/rs_fakedev.h

$(OUT)/rs-be: template/rs_be.c $(RS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Itemplate -o $@ template/rs_be.c template/rs_state.c -lsecpol -Bstatic -lplms -Bdynamic

# Codelab exercise (docs/CODELAB.md): the back end with the journal and recover() left as TODOs.
# Not part of "all": it is meant to be edited. "make codelab" builds it and the client.
$(OUT)/rs-be-ex: template/exercise/rs_be.c $(RS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Itemplate -o $@ template/exercise/rs_be.c template/rs_state.c -lsecpol -Bstatic -lplms -Bdynamic

codelab: $(OUT)/rs-be-ex $(OUT)/rs-client

$(OUT)/rs-client: template/rs_client.c $(RS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Itemplate -o $@ template/rs_client.c template/rs_state.c

# Diagnostic flash over /dev/canN: clean-room ISO-TP (ISO 15765-2) + minimal UDS client and ECU simulator (scripts/flash.sh).
$(OUT)/phx-isotp: tools/phx-isotp.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

# Instruction-boundary kill sweep (docs/STEPKILL.md). Test tool: procfs single-step + SIGKILL.
$(OUT)/phoenix-step: tools/phoenix-step.c $(PH)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tools/phoenix-step.c src/phoenix_shm.c src/ctucan_hw.c src/ctucan_timing.c -lpci
