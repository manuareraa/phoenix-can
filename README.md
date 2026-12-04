# Phoenix CAN

A CAN FD driver stack for **QNX 8.0**, aimed at surviving its own crashes.

**What works today (tested on QEMU 8.2.2's `ctucan_pci` model, QNX 8.0 guest):** a user-space hardware layer for the CTU CAN FD controller. It covers PCI attach, reset, send and receive of classic and FD frames with 11- and 29-bit IDs and 0-64 bytes, and the RX interrupt through `InterruptAttachEvent`. It comes with loopback, stress and register-dump tools.

**Planned, not built yet:**
- `dev-can-ctucanfd`: a QNX resource manager on top of this layer.
- A Microchip MCP2518FD back end (Raspberry Pi 5 + 2-channel CAN FD HAT).
- The Phoenix supervisor: restarts a crashed driver, and keeps client sessions and in-flight frames so the restart is invisible to clients. None of its guarantees are claimed until they are measured.

Prior art: QNX's NXP i.MX8M Plus BSP ships `devcan-flexcan` with CAN FD support, and QNX 8.0 has HAM (High Availability Manager) for restarting processes. Phoenix targets the CTU CAN FD (QEMU) and MCP2518FD controllers, and the state that a plain restart loses.

Not yet handled for real silicon: bit-timing setup (BTR/BTR_FD) and waiting for bus integration. QEMU ignores both. Also, with more than one frame queued, the core picks buffers by priority, so send order is not guaranteed yet.

## Quick start (QEMU)
1. Start the QNX 8.0 QEMU image with both CAN cores on one bus:
   `-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0`
2. `scripts/run-on-vm.sh ctucan-probe`: finds the chip over PCI and reads its ID registers.
3. `scripts/run-on-vm.sh ctucan-loopback -n 1000`: sends 1000 pseudo-random frames each way between the two cores and checks every field and byte. The frames mix classic, FD and RTR, use the full 11- and 29-bit ID ranges and every valid length. One frame is in flight at a time. Add `-i` to wait on the real interrupt (`InterruptAttachEvent` + `InterruptWait`). Each wake must show RXI in the receiving core.
4. `scripts/run-on-vm.sh ctucan-stress`: adversarial tests, each with PASS/FAIL. They cover ID edges, every DLC, FIFO order, RX overflow and recovery, reset, sending while disabled, FD padding, classic DLC>8, and interrupt on/masked/ack.
5. `scripts/run-on-vm.sh ctucan-diag`: dumps the core registers after reset, enable and one send.

Code layout: `include/ctucan_regs.h` (register map), `src/ctucan_hw.c` (PCI attach, reset, send, receive), `tools/` (test programs).

QEMU note: TX_PRIORITY is 0 at power-on and RST does not change it. In QEMU 8.2.2 a buffer whose priority is 0 is never sent (newer upstream QEMU changed this), so `ctu_reset()` sets 0x1111. In this model the two cores share one interrupt line and each core drives it on its own, so the interrupt behaves as edge-like. That is a quirk of the model, not something to rely on.

## Licence
Apache-2.0. Written from register facts (offsets, bit positions) read from QEMU's CTU CAN FD device model. No code, structs or comments were copied from its GPL-2.0+ headers.
