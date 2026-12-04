# Phoenix CAN

A CAN FD driver stack for **QNX 8.0** that survives its own crashes.

- `dev-can-ctucanfd`: driver for the CTU CAN FD controller (QEMU `ctucan_pci`), built on QNX's `libcan` DDK framework.
- `dev-can-mcp2518fd`: the same front end for the Microchip MCP2518FD (Raspberry Pi 5 + Waveshare 2-CH CAN FD HAT).
- Phoenix supervisor: restarts a crashed driver in milliseconds; shared-memory rings and generation-numbered client sessions mean no frame is lost or duplicated.

Status: early work. Built for QNX SDP 8.0, target x86_64 QEMU (Raspberry Pi 5 later), toolchain `qcc` from the SDP.

## Quick start (QEMU)
1. Start the QNX 8.0 QEMU image with the CAN devices:
   `-object can-bus,id=cb0 -object can-bus,id=cb1 -device ctucan_pci,canbus0=cb0,canbus1=cb1`
2. `scripts/run-on-vm.sh ctucan-probe`: finds the chip over PCI and reads its ID registers.

## Licence
Apache-2.0. Written from the CTU CAN FD datasheet and QEMU's device model; no GPL code is copied.
