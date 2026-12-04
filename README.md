# Phoenix CAN

A CAN FD driver stack for **QNX 8.0**, aimed at surviving its own crashes.

**What works today (tested on QEMU 8.2.2's `ctucan_pci` model, QNX 8.0 guest):** a driver split into a stable front end and a crash-prone back end. You can `kill -9` the process that touches the hardware under load, and clients see no error, no lost frame and no duplicate.

| kill -9 x40, CAN FD 64 B at 2500 frames/s each way | RX lost | TX lost | client errors |
|---|---|---|---|
| one-process driver, restarted at once (what a HAM restart gives) | 565 | 54 | 40 |
| **Phoenix** | **0** | **0** | **0** |

How (details and limits in [docs/DESIGN.md](docs/DESIGN.md)):
- `phoenix-fe`: a resource manager at `/dev/canN/rx0` and `tx0` that answers the standard `<sys/can_dcmd.h>` devctls, so stock `canctl` works. It never touches hardware.
- `phoenix-be`: owns the CTU CAN FD core and its interrupt; it keeps every bit of state in shared memory. A new back end does **not** reset an enabled core. It reads what the hardware kept: frames waiting in the RX FIFO, and the TX buffer state that says whether the in-flight frame already left.
- TX exactly once: one frame in flight, a journal, and TX_STATUS decide "done" or "send again".
- RX exactly once: each FIFO word goes straight into shared memory with one x86 `MOVS` (read + store in one instruction, so a kill cannot fall between them). At restart the controller's read pointer says how far the cut frame got.
- `phoenix-sup` respawns the back end (HAM can do the same job). Back end restart to serving: 2.4–4.4 ms.

**Planned, not built yet:** a Microchip MCP2518FD back end (Raspberry Pi 5 + CAN FD HAT); HAM as the supervisor.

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

## The kill -9 comparison
`scripts/compare.sh [-f] [-n frames] [-r rate] [-k kills] [-K ms]` runs three set-ups under the same load and kill schedule: **none** (one-process driver `ctucan-mono`, no supervisor), **restart** (`ctucan-mono` under `phoenix-sup`) and **phoenix** (`phoenix-fe` + `phoenix-sup -- phoenix-be`). `phoenix-harness` plays the bus peer on core 1 and an ordinary client of `/dev/can0` that reopens and retries on errors. Every frame carries its sequence number, so loss and duplicates are exact. Raw logs: `docs/results/`.

Code layout for Phoenix: `include/phoenix_shm.h` (shared memory), `src/phoenix_be.c`, `src/phoenix_fe.c`, `tools/phoenix-*.c`, `tools/ctucan-mono.c`.

## Licence
Apache-2.0. Written from register facts (offsets, bit positions) read from QEMU's CTU CAN FD device model. No code, structs or comments were copied from its GPL-2.0+ headers.
