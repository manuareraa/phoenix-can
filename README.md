# Phoenix CAN

A CAN FD driver stack for **QNX 8.0**, aimed at surviving its own crashes.

**What works today (tested on QEMU 8.2.2's `ctucan_pci` model, QNX 8.0 guest):** a driver split into a stable front end and a crash-prone back end. You can `kill -9` the process that touches the hardware under load, and clients see no error, no lost frame and no duplicate. QNX's own HAM can be the supervisor.

| kill -9 x40, CAN FD 64 B at 2500 frames/s each way, HAM as supervisor | RX lost | TX lost | client errors |
|---|---|---|---|
| one-process driver, restarted by HAM | 697 | 69 | 40 |
| **Phoenix back end, restarted by HAM** | **0** | **0** | **0** |

It also survives being killed at each of 7 exact crash windows in the RX and TX paths, 318 times at full load and 855 times at the very worst moments, with 0 lost, 0 duplicated and 0 corrupt frames. With recovery compiled out, the same tests lose and duplicate frames, so the tests can catch a broken driver (see [Crash-point tests](#crash-point-tests)).

How (details and limits in [docs/DESIGN.md](docs/DESIGN.md)):
- `phoenix-fe`: a resource manager at `/dev/canN/rx0` and `tx0` that answers the standard `<sys/can_dcmd.h>` devctls, so stock `canctl` works. It never touches hardware.
- `phoenix-be`: owns the CTU CAN FD core and its interrupt; it keeps every bit of state in shared memory. A new back end does **not** reset an enabled core. It reads what the hardware kept: frames waiting in the RX FIFO, and the TX buffer state that says whether the in-flight frame already left.
- TX exactly once: one frame in flight, a journal, and TX_STATUS decide "done" or "send again".
- RX exactly once: each FIFO word goes straight into shared memory with one x86 `MOVS` (read + store in one instruction, so a kill cannot fall between them). At restart the controller's read pointer says how far the cut frame got.
- Supervisor: QNX **HAM** (`phoenix-ham` attaches a death condition with a restart action) or the tiny `phoenix-sup`. Back end restart to serving: 2.4–4.8 ms.

**Planned, not built yet:** a Microchip MCP2518FD back end (Raspberry Pi 5 + CAN FD HAT).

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
`[SUP=sup|ham] scripts/compare.sh [-f] [-n frames] [-r rate] [-k kills] [-K ms]` runs three set-ups under the same load and kill schedule: **none** (one-process driver `ctucan-mono`, no supervisor), **restart** (`ctucan-mono`, restarted at once) and **phoenix** (`phoenix-fe` + `phoenix-be`, the back end restarted at once). `SUP=ham` uses the real QNX HAM from the SDP for the restarts (`ham`, `hamctrl` and `phoenix-ham` are copied to the VM); `SUP=sup` (default) uses `phoenix-sup`. `phoenix-harness` plays the bus peer on core 1 and an ordinary client of `/dev/can0` that reopens and retries on errors. Every frame carries a per-run ID, its sequence number and a payload checked byte by byte, so loss, duplicates and corruption are exact, and frames left over from an earlier run can't be counted.

Results (2026-12-04, raw logs in `docs/results/`):

| run | set-up | supervisor | RX lost | TX lost | dup | client errors |
|---|---|---|---|---|---|---|
| classic 8 B, 2000/s, 10000 each way, 8 kills | none | – | 7986 | 7987 | 0 | 1 |
| | restart | HAM | 101 | 2 | 0 | 8 |
| | **phoenix** | **HAM** | **0** | **0** | **0** | **0** |
| | restart | phoenix-sup | 93 | 3 | 0 | 8 |
| | **phoenix** | **phoenix-sup** | **0** | **0** | **0** | **0** |
| FD 64 B, 2500/s, 20000 each way, 40 kills | none | – | 18680 | 17488 | 0 | 1 |
| | restart | HAM | 697 | 69 | 0 | 40 |
| | **phoenix** | **HAM** | **0** | **0** | **0** | **0** |
| | restart | phoenix-sup | 654 | 122 | 0 | 40 |
| | **phoenix** | **phoenix-sup** | **0** | **0** | **0** | **0** |

## Crash-point tests
A random `kill -9` rarely lands in the few instructions where recovery is hard. `scripts/crashpoints.sh` makes it land there on purpose: with `PHOENIX_CRASH=<point>:<n>` set, the back end sends itself SIGKILL every n-th time it passes that point, and every restarted back end does the same. Traffic flows both ways all the time.

| point (where the back end dies) | crashes | RX / TX lost, dup, corrupt | what the new back end did |
|---|---|---|---|
| `rx_after_pop` (word read, count not yet saved), every 401 words | 89 | 0 | resumed the cut frame 89 times |
| `rx_after_count` (count saved), every 401 words | 89 | 0 | resumed 89 times |
| `rx_before_commit` (frame staged, not yet published), every 211 frames | 28 | 0 | resumed 28 times |
| `rx_after_commit` (published, staging not cleared), every 211 frames | 28 | 0 | saw the frame was already published |
| `tx_after_fill` (buffer filled, no journal), every 211 frames | 28 | 0 | sent it from the ring |
| `tx_after_journal` (journal written, not sent) | 28 | 0 | sent it again: 28 resends |
| `tx_after_send` (on the bus, not marked done) | 28 | 0 | read TX_STATUS, marked done: 28, no resend |

6000 frames each way at 1500/s per point; recovery 2.4–4.8 ms; no core resets. Crashing during recovery itself (every 2–7 passes, 300 frames each way at 50/s): 855 crashes, 0 lost, 0 duplicated.

**Negative control:** `MUTANT=1` builds the back end with recovery compiled out. The same tests then fail: `rx_after_pop` loses 687 RX frames, `rx_before_commit` loses 28, `tx_after_send` sends 28 TX frames twice.

Limit: if the back end crashes every frame or two, each restart (8–10 ms on this VM) delivers about one frame. At 250 frames/s the 8 KiB RX FIFO then overflows and frames are lost in the controller itself (counted as overruns); at 50 frames/s it does not.

Code layout for Phoenix: `include/phoenix_shm.h` (shared memory), `src/phoenix_be.c`, `src/phoenix_fe.c`, `tools/phoenix-*.c` (`phoenix-ham.c` attaches HAM), `tools/ctucan-mono.c`, `scripts/compare.sh`, `scripts/crashpoints.sh`.

## Licence
Apache-2.0. Written from register facts (offsets, bit positions) read from QEMU's CTU CAN FD device model. No code, structs or comments were copied from its GPL-2.0+ headers.
