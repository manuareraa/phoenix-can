# Phoenix CAN

A CAN FD driver stack for **QNX 8.0** that survives its own crashes.

- `dev-can-ctucanfd`: driver for the CTU CAN FD controller (QEMU `ctucan_pci`), built on QNX's `libcan` DDK framework.
- `dev-can-mcp2518fd`: the same front end for the Microchip MCP2518FD (Raspberry Pi 5 + Waveshare 2-CH CAN FD HAT).
- Phoenix supervisor: restarts a crashed driver in milliseconds; shared-memory rings and generation-numbered client sessions mean no frame is lost or duplicated.

Status: early work. Built for QNX SDP 8.0, target x86_64 QEMU (Raspberry Pi 5 later), toolchain `qcc` from the SDP.

## Quick start (QEMU)
1. Start the QNX 8.0 QEMU image with both CAN cores on one bus:
   `-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0`
2. `scripts/run-on-vm.sh ctucan-probe`: finds the chip over PCI and reads its ID registers.
3. `scripts/run-on-vm.sh ctucan-loopback -n 1000`: sends 1000 frames each way between the two cores (classic and FD, 11- and 29-bit IDs, 0-64 bytes) and checks every byte. Add `-i` to wait on the real interrupt (`InterruptAttachEvent` + `InterruptWait`) and print send-to-wake latency.
4. `scripts/run-on-vm.sh ctucan-diag`: dumps the core registers after reset, enable and one send.

Code layout: `include/ctucan_regs.h` (register map), `src/ctucan_hw.c` (PCI attach, reset, send, receive), `tools/` (test programs).

Hardware note: TX_PRIORITY resets to 0 and the emulated core never sends a buffer whose priority is 0, so `ctu_reset()` sets it to 0x1111.

## Licence
Apache-2.0. Written from the CTU CAN FD datasheet and QEMU's device model; no GPL code is copied.
