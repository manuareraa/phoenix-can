# Phoenix CAN

A CAN FD driver stack for **QNX 8.0**, aimed at surviving its own crashes.

**What works today (tested on QEMU 8.2.2's `ctucan_pci` model, QNX 8.0 guest):** a driver split into a stable front end and a crash-prone back end. You can `kill -9` the process that touches the hardware under load, and clients see no error, no lost frame and no duplicate. (That is for back-end kills; a front-end kill is visible to clients, see below.) The default supervisor is QNX 8.0's own **QPLMS** (Process Launch and Monitor Service); QNX HAM and our tiny `phoenix-sup` also work.

| kill -9 under load, CAN FD 64 B, 20000 frames each way at 2500/s | kills | RX lost | TX lost | client errors |
|---|---|---|---|---|
| one-process driver, restarted by QNX QPLMS | 33 | 576 | 42 | 33 |
| **Phoenix back end, restarted by QNX QPLMS** | **33** | **0** | **0** | **0** |
| one-process driver, restarted by QNX HAM | 34 | 644 | 32 | 34 |
| **Phoenix back end, restarted by QNX HAM** | **34** | **0** | **0** | **0** |

(Same command for both rows pairs: 40 kills scheduled 300 ms apart, and the 8 s of traffic ends after 33–34 of them. Logs: `compare-20261204-153711.log` (QPLMS), `compare-20261204-122509.log` (HAM).)

The baseline's losses vary run to run (the same 300 ms command under HAM also lost 629/38 and 616/35, under `phoenix-sup` 550/25; with kills 150 ms apart, all 40 land and HAM lost 697/69, `phoenix-sup` 654/122); Phoenix lost 0 in every comparison run reported here (an early run from before the RX fix lost 45, see [DESIGN](docs/DESIGN.md#results-qemu-822-vm-scriptscomparesh-2026-12-04)). The baseline resets the core on each start, as a conventional driver does (`tools/ctucan-mono.c`, `reset_always = 1`).

It also survives being killed at each of 7 exact crash windows in the RX and TX paths, 318 times at full load and 855 times at the very worst moments (1173 crashes in all), with 0 lost, 0 duplicated and 0 corrupt frames. With recovery compiled out, the same tests lose and duplicate frames, so the tests can catch a broken driver (see [Crash-point tests](#crash-point-tests)).

![Phoenix CAN architecture: clients, phoenix-fe resource manager, shared memory, phoenix-be restarted by QPLMS, CTU CAN FD controller not reset](docs/architecture.svg)

How (details and limits in [docs/DESIGN.md](docs/DESIGN.md)):
- `phoenix-fe`: a resource manager at `/dev/canN/rx0` and `tx0` that answers the standard `<sys/can_dcmd.h>` devctls, so stock `canctl` works. It never touches hardware.
- `phoenix-be`: owns the CTU CAN FD core and its interrupt; it keeps every bit of state in shared memory. A new back end does **not** reset an enabled core. It reads what the hardware kept: frames waiting in the RX FIFO, and the TX buffer state that says whether the in-flight frame already left.
- TX exactly once: one frame in flight, a journal, and TX_STATUS decide "done" or "send again".
- RX exactly once: each FIFO word goes straight into shared memory with one x86 `MOVS` (read + store in one instruction, so a kill cannot fall between them). At restart the controller's read pointer says how far the cut frame got. **x86 only:** Arm has no such instruction, so there a cut read is a counted loss; exactly once on Arm needs a controller with a non-destructive read or DMA ([details](docs/DESIGN.md#rx-exactly-once-on-other-cpus)).
- Crash-loop guard: a "poison" frame that crashes every new back end is dropped (and counted) after 3 restarts in a row stuck on it, so the frames behind it keep flowing; the drop itself survives being killed (`scripts/poison.sh`; [details](docs/DESIGN.md#poison-frames-the-crash-loop-guard)).
- Supervisor: QNX **QPLMS** by default (`config/phoenix.plms`: restart on death, forever, no delay), or QNX **HAM** (`phoenix-ham` attaches a death condition with a restart action), or the tiny `phoenix-sup`. Back end restart to serving: 1.6–6.2 ms across the HAM/`phoenix-sup` runs (median about 2.5 ms); kernel-traced numbers below.
- Hang recovery: the back end sends a QPLMS heartbeat (`fsp_plms_WatchdogHeartbeat`) from its main loop, and only while its TX thread is also alive. If either part gets stuck, QPLMS misses two 100 ms beats, kills the back end and restarts it through the same lossless path (`scripts/hang.sh`; [details](docs/DESIGN.md#hang-recovery-the-qplms-heartbeat)).
- Least privilege: under the shipped QNX security policy (`config/phoenix-secpol.txt`) the front end has no hardware ability at all. The back end starts with only I/O privity, IRQ 10 and the controller's 64 KiB register window (plus the QPLMS heartbeat and the one allowed type switch), and once set up it switches itself to a type with **no** hardware ability (`secpol_transition_type`). A wrong process trying to touch the hardware is refused and logged (`scripts/secpol.sh`; [details](docs/DESIGN.md#least-privilege-a-qnx-security-policy)).
- Live update: a new back-end binary is checked against the live shared-memory layout, installed, and swapped in under full load with 0 lost frames; an incompatible build is refused and the running back end is left alone (`scripts/live-update.sh`; [details](docs/DESIGN.md#live-back-end-update)).
- Kernel-trace proof: QNX's own kernel event log (`tracelogger`, instrumented kernel) times every kill → process destroyed → new process created → serving, with and without CPU hogs (`scripts/trace.sh`; [details](docs/DESIGN.md#kernel-trace-proof-of-bounded-recovery)).

**Planned, not built yet:** a Microchip MCP2518FD back end (Raspberry Pi 5 + CAN FD HAT). Waiting for hardware; the recovery design (SPI, UINC, transmit event FIFO) is in [docs/MCP2518FD.md](docs/MCP2518FD.md), untested.

**Why it matters:** drivers are a large share of OS failures (85% of Windows XP failures in 2003 data), real CAN drivers do get stuck under stress, and QNX's own docs say HAM restarts a driver but not that clients keep their data; a plain restart lost 576 + 42 frames under QPLMS and 644 + 32 under HAM in our tests. Sources and limits: [docs/IMPACT.md](docs/IMPACT.md).

Prior art: restartable drivers are an old idea (MINIX 3's reincarnation server, Nooks and shadow drivers on Linux); nothing here is new as an idea. QNX's NXP i.MX8M Plus BSP ships `devcan-flexcan` with CAN FD support, and QNX 8.0 has QPLMS (Process Launch and Monitor Service) and the older HAM (High Availability Manager) for restarting processes. Phoenix targets the CTU CAN FD (QEMU) and MCP2518FD controllers, and the state that a plain restart loses, measured frame by frame.

Not yet handled for real silicon: bit-timing setup (BTR/BTR_FD) and waiting for bus integration. QEMU ignores both. Phoenix keeps one TX frame in flight, so its send order holds; the raw test tools that queue several buffers at once rely on the core's buffer priority.

## How Phoenix fits the QNX Driver Development Kit
Phoenix is built on the DDK's CAN interface, not beside it:
- The client side is the DDK's own contract: the device paths `/dev/canN/rx0` and `tx0` and the `<sys/can_dcmd.h>` devctls (`CAN_DEVCTL_READ_CANMSG_EXT`, `WRITE_CANMSG_EXT`, `GET_MID`/`SET_MID`, `GET_INFO`, `GET_STATS`, `RX_FRAME_RAW_*`, `TX_FRAME_RAW` and the rest). The SDP's unmodified `canctl` is our test client (`scripts/canctl-test.sh`), so any application written for a DDK CAN driver works with Phoenix unchanged.
- What we did not use is `libcan.a`'s built-in resource manager (`can_resmgr_init`, `can_resmgr_create_device`, `can_drvr_funcs_t`). In libcan the driver's hardware code is a set of callbacks (`transmit`, `devctl`, `event_handler`) run inside the same process as the resource manager that holds the client sessions and message queues [V, `hw/libcan.h`]. So when the hardware code crashes, the open file descriptors and queued frames die with it. That is exactly the failure Phoenix exists to survive.
- Phoenix therefore splits the DDK driver in two: `phoenix-fe` keeps the libcan-style client side (sessions, mailboxes, queues) in a process that never touches hardware, and `phoenix-be` is the hardware half, with all its state in shared memory. Same devctl contract, but a back-end crash, hang or upgrade is invisible to clients.
- The planned MCP2518FD back end (Raspberry Pi 5, SPI) is the same kind of new-hardware driver work: the Pi 5 BSP lists no CAN driver [S].

## Requirements
- **QNX SDP 8.0** (the free non-commercial licence works) installed on a Linux host; tested on Ubuntu 24.04 under WSL2 with the SDP in `~/qnx800`. Toolchain: `qcc` (`-Vgcc_ntox86_64`) from the SDP.
- **Target: the QNX 8.0 x86_64 QEMU image** from the QNX Software Center package `com.qnx.qnx800.quickstart.qemu` (built and started with the SDP's `mkqnximage`), run headless in **QEMU 8.2.2** (Ubuntu 24.04's `qemu-system-x86`) with KVM. Add the two CTU CAN FD cores on one virtual bus, e.g. in `local/snippets/qemu_options.custom` of the image folder:
  `-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0`
  (our image also has `-smp 4 -device kvaser_pci,canbus=cb0 -device edu`; those are not needed).
- On the target: a user with passwordless `sudo` and SSH key login from the host (the QSTI image's `qnxuser` works). The scripts copy everything they need to `/tmp` on the target, including the SDP's own `canctl`, `plms`, `plmsctrl` and `libplms.so.1` (and `ham`, `hamctrl` for `SUP=ham`). `scripts/secpol.sh` compiles the policy with the SDP's `secpolcompile` and loads it with the target's `secpolpush` (watched by `secpolmonitor`); `scripts/trace.sh` records with the target's `tracelogger` and decodes with the SDP's `traceprinter`, which needs the instrumented kernel (the QSTI QEMU image we used has it).
- The scripts read three settings (see `scripts/env.sh`): `QNX_SDP` (default `~/qnx800`), `VM_IP` (the target's address, required) and `VM_USER` (default `qnxuser`).

Real hardware: none yet. Everything here runs on QEMU's `ctucan_pci` model; see [Not claimed](#not-claimed).

## Build
```
source ~/qnx800/qnxsdp-env.sh
make            # all programs -> build/x86_64/
```
`make` builds the Phoenix driver (`phoenix-fe`, `phoenix-be`), the supervisors (`phoenix-sup`, `phoenix-ham`, which links the SDP's `libham` statically; QPLMS itself is the SDP's `plms`, and `phoenix-be` links `libplms` statically and `libsecpol`), the test programs (`phoenix-harness`, `phoenix-fuzz`, `ctucan-mono`) and the bring-up tools (`ctucan-probe`, `-loopback`, `-stress`, `-diag`, `-rxptr`). `make EXTRA=-DPH_MUTANT_NO_RECOVERY` builds the negative-control back end. Only x86_64 is supported (see [the RX trick](docs/DESIGN.md#rx-exactly-once-on-other-cpus)).

## Quick start: run Phoenix
One command, using stock QNX tools only (this is also the demo in the video):
```
VM_IP=192.168.122.146 scripts/phoenix-demo.sh          # SUP=ham for QNX HAM, SUP=sup for phoenix-sup
```
It builds, copies the binaries to the target, starts Phoenix on unit 0 with its back end under **QNX QPLMS**, starts a second Phoenix stack on unit 1 as the other node on the bus, and sends 30 numbered frames from unit 1 while `kill -9`-ing unit 0's back end four times. Then the SDP's unmodified `canctl` reads unit 0: all 30 frames, in order, once each, and `pidin` shows a new back-end process. Expected last lines: `RESULT PASS: 30 frames, in order, no loss, no duplicate, across 4 back-end kills`. Log in `logs/demo-<time>.log`.

By hand on the target (after copying `build/x86_64/*` and the SDP's `canctl` to `/tmp`):
```
sudo /tmp/phoenix-fe -c -u0 &                              # front end: /dev/can0/rx0, /dev/can0/tx0
sudo /tmp/phoenix-sup -- /tmp/phoenix-be -u0 -c0 &        # back end on CTU core 0, restarted when it dies
#   or with QNX QPLMS, heartbeat watchdog included (copy the SDP's usr/sbin/plms, usr/lib/libplms.so.1
#   and config/phoenix.plms to /tmp; LD_LIBRARY_PATH=/tmp if libplms is not installed):
#   sudo /tmp/plms -v -m 10 -s be /tmp/phoenix.plms &
#   or with QNX HAM (also copy the SDP's target/qnx/x86_64/usr/sbin/ham to /tmp):
#   sudo /tmp/ham -t absolute & sleep 1; sudo /tmp/phoenix-ham phoenix-be '/tmp/phoenix-be -u0 -c0'
/tmp/canctl -u0 -i                                         # stock canctl talks to the resource manager
/tmp/canctl -u0 -w 0x123,0,hello                           # send (standard ID 0x123)
/tmp/canctl -u0 -r                                         # blocking read
sudo kill -9 <phoenix-be pid>                              # clients keep their fds; nothing is lost
```
`phoenix-fe -c` is a clean start; without `-c` it reattaches to the existing shared memory (a front-end restart).

## Bring-up tools (QEMU)
1. `scripts/run-on-vm.sh ctucan-probe`: finds the chip over PCI and reads its ID registers.
2. `scripts/run-on-vm.sh ctucan-loopback -n 1000`: sends 1000 pseudo-random frames each way between the two cores and checks every field and byte. The frames mix classic, FD and RTR, use the full 11- and 29-bit ID ranges and every valid length. One frame is in flight at a time. Add `-i` to wait on the real interrupt (`InterruptAttachEvent` + `InterruptWait`). Each wake must show RXI in the receiving core.
3. `scripts/run-on-vm.sh ctucan-stress`: adversarial tests, each with PASS/FAIL. They cover ID edges, every DLC, FIFO order, RX overflow and recovery, reset, sending while disabled, FD padding, classic DLC>8, and interrupt on/masked/ack.
4. `scripts/run-on-vm.sh ctucan-diag`: dumps the core registers after reset, enable and one send.

Code layout: `include/ctucan_regs.h` (register map), `src/ctucan_hw.c` (PCI attach, reset, send, receive), `tools/` (test programs).

QEMU note: TX_PRIORITY is 0 at power-on and RST does not change it. In QEMU 8.2.2 a buffer whose priority is 0 is never sent (newer upstream QEMU changed this), so `ctu_reset()` sets 0x1111. In this model the two cores share one interrupt line and each core drives it on its own, so the interrupt behaves as edge-like. That is a quirk of the model, not something to rely on.

## The kill -9 comparison
`[SUP=plms|sup|ham] scripts/compare.sh [-f] [-n frames] [-r rate] [-k kills] [-K ms]` runs three set-ups under the same load and kill schedule: **none** (one-process driver `ctucan-mono`, no supervisor), **restart** (`ctucan-mono`, restarted at once) and **phoenix** (`phoenix-fe` + `phoenix-be`, the back end restarted at once). `SUP=plms` (default) uses QNX QPLMS from the SDP (`config/mono.plms` for the baseline, `config/phoenix.plms` for Phoenix); `SUP=ham` uses QNX HAM (deprecated in QNX 8.0; `ham`, `hamctrl` and `phoenix-ham` are copied to the VM); `SUP=sup` uses `phoenix-sup`. `phoenix-harness` plays the bus peer on core 1 and an ordinary client of `/dev/can0` that reopens and retries on errors. Every frame carries a per-run ID, its sequence number and a payload checked byte by byte, so loss, duplicates and corruption are exact, and frames left over from an earlier run can't be counted.

Results (2026-12-04, raw logs in `docs/results/`):

| run | set-up | supervisor | RX lost | TX lost | dup | client errors |
|---|---|---|---|---|---|---|
| classic 8 B, 2000/s, 10000 each way, 8 kills 500 ms apart | none | – | 7986 | 7987 | 0 | 1 |
| | restart | HAM | 101 | 2 | 0 | 8 |
| | **phoenix** | **HAM** | **0** | **0** | **0** | **0** |
| | restart | phoenix-sup | 93 | 3 | 0 | 8 |
| | **phoenix** | **phoenix-sup** | **0** | **0** | **0** | **0** |
| | restart | QPLMS | 95 | 4 | 0 | 8 |
| | **phoenix** | **QPLMS** | **0** | **0** | **0** | **0** |
| FD 64 B, 2500/s, 20000 each way, 40 kills 150 ms apart (all 40 land) | none | – | 18680 | 17488 | 0 | 1 |
| | restart | HAM | 697 | 69 | 0 | 40 |
| | **phoenix** | **HAM** | **0** | **0** | **0** | **0** |
| | restart | phoenix-sup | 654 | 122 | 0 | 40 |
| | **phoenix** | **phoenix-sup** | **0** | **0** | **0** | **0** |
| FD as above, 40 kills 300 ms apart (traffic ends after 33–34) | restart | QPLMS | 576 | 42 | 0 | 33 RX / 24 TX |
| | **phoenix** | **QPLMS** | **0** | **0** | **0** | **0** |
| | restart | HAM | 644 | 32 | 0 | 34 RX / 24 TX |
| | **phoenix** | **HAM** | **0** | **0** | **0** | **0** |
| | restart | phoenix-sup | 550 | 25 | 0 | 33 RX / 24 TX |
| | **phoenix** | **phoenix-sup** | **0** | **0** | **0** | **0** |

Logs: HAM `compare-20261204-094644/094722/122509`, phoenix-sup `094516/094553/102013`, QPLMS `152836/153711`. The "none" rows come from the HAM runs (the other runs' none rows differ by under 1%).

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

A random campaign (`scripts/campaign.sh`, seed 4242: 30 random points and periods, 836 crashes) also gave 0 lost, 0 duplicated, 0 corrupt.

**Negative control:** `MUTANT=1` builds the back end with recovery compiled out. The same tests then fail: `rx_after_pop` loses 687 RX frames (666 in a later rerun), `rx_before_commit` loses 28, `tx_after_send` sends 28 TX frames twice.

Limit: if the back end crashes every frame or two, each restart (8–10 ms on this VM) delivers about one frame. At 250 frames/s the 8 KiB RX FIFO then overflows and frames are lost in the controller itself (counted as overruns); at 50 frames/s it does not.

## Front-end restart, latency, fuzzing

**Front-end crash.** The front end keeps its delivery queue (4096 frames), the message ID and its own generation in the same shared memory, so a restarted `phoenix-fe` picks up where the old one stopped. `scripts/fe-crash.sh` kills the front end 20 times under load: RX 0 lost / 0 dup, TX 0 lost / 1 dup, back end never restarted. But clients **do** see each front-end crash (an error and a reopen: 20+20 here), and a TX frame whose reply was lost can be resent by the client, hence the 1 dup. `scripts/canctl-test.sh` checks with stock `canctl` that frames queued while nobody reads, and one written while the front end is dead, all come out in order after the restart, with the message ID kept.

**Latency** (`phoenix-harness`, RX timed from the peer's hand-off to the client's read): with no kills the medians match the one-process driver (RX 391 vs 393 µs, TX 1.20 vs 1.19 ms), but the tail is longer in that run (RX p99 1.76 vs 0.75 ms, TX p99 3.1 vs 2.5 ms; one 10000-frame run, not repeated). Around a kill, the one-process driver loses the in-flight frames and is quick for the rest (after-kill RX median 0.84 ms, 629 RX lost in a 129-kill busy-bus run); Phoenix keeps every frame but hands the backlog over late (after-kill RX median 7.7 ms, 0 lost). QEMU ignores bit timing, so these are software-path numbers on a VM, not real-bus numbers.

**Fuzzing** (`scripts/fuzz.sh`): about 90000 random devctls (known and unknown codes, wrong sizes, cut blocking reads, open/close churn) against an unsupervised front end: no crash, no restart, exact traffic afterwards. Review while writing it found the front end trusted the client's declared size over the received length; fixed.

## QNX evidence (files and functions)
| QNX feature | where |
|---|---|
| Resource manager at `/dev/canN/rx0`, `tx0` (`resmgr_attach`, `iofunc`), stock `<sys/can_dcmd.h>` devctls | `src/phoenix_fe.c` (`io_devctl` line 180, `resmgr_attach` lines 303/305) |
| Message passing: blocked readers kept and answered later with `MsgReply` | `src/phoenix_fe.c` line 107 |
| QPLMS (Process Launch and Monitor Service): restart on death, heartbeat watchdog, per-process security type (`stype`) | `config/phoenix.plms`, `scripts/sup-lib.sh` |
| QPLMS heartbeat API: `fsp_plms_Connect`, `fsp_plms_WatchdogHeartbeat` | `src/phoenix_be.c` lines 517–540 |
| HAM (optional): `ham_attach`, `CONDDEATH` condition, `ham_action_restart` | `tools/phoenix-ham.c` lines 24–30 |
| Security policy: types, abilities limited to IRQ 10 and the BAR, `derive_type`, custom ability `plms/comp_heartbeat` | `config/phoenix-secpol.txt`, `scripts/secpol.sh` |
| Dropping privilege after set-up: `secpol_transition_type`, `procmgr_ability` (fallback), `ThreadCtl(_NTO_TCTL_IO)` refused afterwards | `src/phoenix_be.c` `be_drop_priv`, lines 549–563 |
| Interrupts: `InterruptAttachEvent`, `InterruptWait`, `InterruptUnmask` | `src/phoenix_be.c` lines 622, 653, 656 |
| Kernel event trace: `trace_logf` user events, `tracelogger`, `traceprinter` | `include/phoenix_shm.h` lines 125–131, `src/phoenix_be.c` lines 91/575/641, `tools/phoenix-harness.c` line 241, `scripts/trace.sh` |
| PCI server and MMIO: `pci_device_find/attach/read_ba/read_irq`, `mmap_device_memory` | `src/ctucan_hw.c` lines 36–73 |
| POSIX shared memory (`shm_open`) holding all driver state | `src/phoenix_shm.c`, `include/phoenix_shm.h` |
| Stock SDP `canctl` as the client | `scripts/canctl-test.sh`, `scripts/phoenix-demo.sh` |

## Not claimed
Real-bus timing (QEMU); a front-end crash invisible to clients; bus-off and other bus faults; a bad controller state that crashes every new back end with no TX stall and no frame involved (a TX stall is handled by the escalation ladder: restart, then controller reset, then alarm; a poison *frame* by the crash-loop guard); RX frames sent while the controller is being reset (the ladder's reset rung accepts that loss: 1 of 12000 in one test run, flagged by E2E); exactly-once RX on CPUs other than x86; whole-SoC or power faults; any safety certification. The watchdog catches a back end that stops making progress, not one that keeps beating while doing the wrong thing; on a real bus where a frame never gets an ACK, the TX liveness check (1 s budget) would restart the back end about once a second (not tested; QEMU always delivers). The live-update layout check catches a changed layout version or size, not a same-size field reorder without a version bump. Kernel-trace times are real kernel timestamps on an emulated CPU, not hardware latency. Details in [docs/DESIGN.md](docs/DESIGN.md#not-claimed).

Code layout for Phoenix: `include/phoenix_shm.h` (shared memory), `src/phoenix_be.c`, `src/phoenix_fe.c`, `config/phoenix.plms` (QPLMS), `config/phoenix-secpol.txt` (security policy), `tools/phoenix-*.c` (`phoenix-ham.c` attaches HAM), `tools/phx-hog.c` (CPU hog for the loaded trace run), `tools/ctucan-mono.c`, `tools/phoenix-fuzz.c`, `scripts/compare.sh`, `scripts/crashpoints.sh`, `scripts/campaign.sh` (random crash points), `scripts/fe-crash.sh`, `scripts/canctl-test.sh`, `scripts/fuzz.sh`, `scripts/poison.sh` (crash-loop guard), `scripts/phoenix-demo.sh` (one-command demo), `scripts/hang.sh` (heartbeat watchdog), `scripts/secpol.sh` (least privilege), `scripts/live-update.sh`, `scripts/trace.sh` (kernel trace), `scripts/all-tests.sh` (all of them, one log).

## Licence
Apache-2.0. Written from register facts (offsets, bit positions) read from QEMU's CTU CAN FD device model. No code, structs or comments were copied from its GPL-2.0+ headers.
