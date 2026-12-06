# Phoenix CAN on aarch64le (QNX 8.0 guest on QEMU `virt`, TCG)

Status, 2026-12-06: Phoenix builds for `aarch64le` and runs its demo, crash-point, hot-standby and
comparison tests on a QNX 8.0 aarch64le guest under QEMU TCG. This is an emulated Arm CPU on an x86
host. It is **not** evidence about real Arm memory ordering or real Arm hardware (see Limits).

## How to run
```
# once: the SDP has no startup for QEMU virt; build one from the rpi5 BSP sources (outside git)
platform/qemu-virt-aarch64/build-startup.sh          # needs ~/qnx-qemuvirt-startup/bsp-rpi5/src/hardware/startup
source ~/qnx800/qnxsdp-env.sh
make ARCH=aarch64le                                   # x86_64 stays the default: plain `make`
scripts/vm-aarch64.sh all                             # mkqnximage image + IFS with disk, start, wait for ssh; prints IP
ARCH=aarch64le VM_USER=root VM_IP=<ip> scripts/phoenix-demo.sh
ARCH=aarch64le VM_USER=root VM_IP=<ip> scripts/crashpoints.sh -n 1200 -r 150 -k 0
ARCH=aarch64le VM_USER=root VM_IP=<ip> scripts/standby.sh
ARCH=aarch64le VM_USER=root VM_IP=<ip> scripts/compare.sh -n 3000 -r 200 -k 8 -K 500
```
`VM_IP` is the per-VM address, so a second VM next to the x86_64 one (own MAC 52:54:00:a6:4c:01,
image dir `~/qnx800/images/qemu/phoenix-aarch64`) needs only a different `VM_IP`. The default
(`ARCH=x86_64`, `VM_USER=qnxuser`) is unchanged. Every script logs to `logs/`; the guest console is in
`<image dir>/output/qemu.out`. Guest: 2 CPUs (`CPU=`), 1 GB (`RAM=`), CAN card pair `ctucan_pci` +
`kvaser_pci` on one `can-bus`, virtio-net on `virbr0`.

## What had to be built for the guest (and why)
| gap in the SDP / QEMU | what was done |
|---|---|
| no `startup-qemu-virt` in the SDP (it is in the myQNX package, login needed) | wrote `platform/qemu-virt-aarch64/` from the rpi5 BSP source: PL011, GICv2, PSCI SMP, RAM from the device tree (x0) |
| no `devb-virtio` for aarch64le | the disk image rides in the IFS, is copied to `/dev/shmem` and served by `devb-loopback`; fs-qnx6 mounted with `sync=optional` (no hardware SYNC). The root file system is RAM only: it is lost on stop |
| no PCI hardware module for a generic ECAM host (only rpi5), so `pci-server` cannot run | `src/ctucan_hw.c` with `-DPH_PCI_DIRECT` (set by `make ARCH=aarch64le`) scans the ECAM at 0x4010000000, assigns BARs, enables MEM+BME and derives the legacy IRQ from the virt interrupt map; no PCI stack is involved |
| `qnxuser`/`sudo` absent in the image | root over ssh, plus a one-line `sudo` shim so the scripts run unchanged |
| `pause` is x86 only | `PH_CPU_RELAX()` is `yield` on Arm |

## Results (logs in `docs/results/aarch64-*`)
Rates were lowered because TCG is slow and the guest has 2 emulated cores. Numbers are therefore
**not comparable** with the x86 KVM numbers in the README.

| test | rate used (x86 default) | result | log |
|---|---|---|---|
| `ctucan-loopback` (2 cores, IRQ 36, polled) | 1000 frames each way | PASS 2000/2000 | `aarch64-ctucan-loopback-aarch64-20261206-083728.log` |
| `phoenix-demo.sh` (plms, 4 kills) | 30 frames | PASS: 30 in order, none lost, none duplicated | `aarch64-demo-20261206-082414.log` |
| `crashpoints.sh`, 7 windows | 1200 frames, 150 /s (6000, 1500 /s) | 6 of 7 windows: 0 lost, 0 duplicated; **`rx_after_pop`: 17 of 17 kills lost one frame** (`rx_lost 17`), 0 duplicated | `aarch64-crashpoints-20261206-082446.log` |
| `standby.sh` | 100 /s (same as x86), 3900 frames | 0 failures; 40/40 kills taken over by the standby; median kill-to-serving 15.55 ms standby vs 60.53 ms plain restart | `aarch64-standby-20261206-083312.log*` |
| `compare.sh` | 3000 frames, 200 /s, 8 kills (10000, 2000 /s) | phoenix 0 lost / 0 dup / 0 client errors, rx and tx; restart baseline lost 142 rx frames with 8 client errors; none = driver never came back | `aarch64-compare-20261206-083516.log` |

Back-end recovery (start to serving) over the compare run: median 22.8 ms, min 3.7, max 29.0 (28
recoveries), under TCG. In the crash-point run the per-point values were 6-20 ms.

## Is RX exactly once on the Arm path? No, and the logs show why
On x86 the RX read and the store into shared memory is one `movsl`; a `kill -9` cannot land between
the two (`PH_READ_STORE_ATOMIC=1`). On Arm it is a load followed by a store
(`PH_READ_STORE_ATOMIC=0`). If the back end dies between them, the word has left the controller FIFO
but is not in memory. Phoenix detects that and counts it (`c_rx_lost`), it never replays it
as a duplicate. So the Arm path gives **at most once on RX in that one window, with the loss counted**,
and exactly once everywhere else (TX, and RX at the other crash points). The `rx_after_pop` run above
is that window hit on purpose: 17 kills, 17 frames lost, 0 duplicated, 0 corrupt, loss reported in
`rx_lost`. The README claim "exactly once" holds on x86 and does not hold on Arm for RX.

## Limits (read before quoting any of this)
- TCG on an x86 host. Memory ordering seen by the guest is the host's (x86, strong), not Arm weak
  ordering. Passing here says nothing about reordering bugs on real Arm cores. Kill timing and
  all latencies are emulator artefacts.
- The ECAM shim is not a PCI stack: no hot-plug, no MSI, no other PCI devices, no resource manager.
  It works for the QEMU `virt` layout only (addresses taken from the virt device tree).
- The disk is RAM backed and is rebuilt by `vm-aarch64.sh build`; nothing persists.
- Only the CTU CAN FD path is ported. SJA1000 / Kvaser uses x86 I/O ports and is out of scope on Arm.
  `tools/ctucan-probe` has its own libpci code and was only compiled, not run.
- The startup needs the rpi5 BSP source tree (not in git, from the QNX package). An alternative
  that removes the startup, `devb-virtio` and PCI workarounds is the QSC `qemuvirt` BSP package
  (needs a myQNX login); not tried.
- No real Arm hardware was used.
