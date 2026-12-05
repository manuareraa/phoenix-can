# Phoenix CAN: running it, test scripts, QNX evidence

The [README](../README.md) is the one-screen summary; [DESIGN.md](DESIGN.md) has the design and every result.

## How Phoenix fits the QNX Driver Development Kit
Phoenix keeps the DDK's CAN client interface (device paths and devctls) but does not use its `libcan` library:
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

Real hardware: none yet. Everything here runs on QEMU's `ctucan_pci` model; see [Not claimed](DESIGN.md#not-claimed).

## Build
```
source ~/qnx800/qnxsdp-env.sh
make            # all programs -> build/x86_64/
```
`make` builds the Phoenix driver (`phoenix-fe`, `phoenix-be`), the supervisors (`phoenix-sup`, `phoenix-ham`, which links the SDP's `libham` statically; QPLMS itself is the SDP's `plms`, and `phoenix-be` links `libplms` statically and `libsecpol`), the test programs (`phoenix-harness`, `phoenix-fuzz`, `ctucan-mono`) and the bring-up tools (`ctucan-probe`, `-loopback`, `-stress`, `-diag`, `-rxptr`). `make EXTRA=-DPH_MUTANT_NO_RECOVERY` builds the negative-control back end. Only x86_64 is supported (see [the RX trick](DESIGN.md#rx-exactly-once-on-other-cpus)).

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
#   or with a hot standby: a second back end waits, set up, and takes over without a new process
#   (copy config/phoenix-standby.plms too; DESIGN.md, "Hot standby"):
#   sudo /tmp/plms -v -m 10 -s standby /tmp/phoenix-standby.plms &
#   or with QNX HAM (also copy the SDP's target/qnx/x86_64/usr/sbin/ham to /tmp):
#   sudo /tmp/ham -t absolute & sleep 1; sudo /tmp/phoenix-ham phoenix-be '/tmp/phoenix-be -u0 -c0'
sudo /tmp/canctl -u0 -i                                         # stock canctl talks to the resource manager
sudo /tmp/canctl -u0 -w 0x123,0,hello                           # send (standard ID 0x123)
sudo /tmp/canctl -u0 -r                                         # blocking read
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

## Test scripts
Every script logs each step to `logs/<name>-<time>.log` and ends with `RESULT ... 0 failure(s)` or
the failed checks. `scripts/all-tests.sh` runs them all into one log. Results and their meaning:
[DESIGN.md](DESIGN.md).

| script | what it proves |
|---|---|
| `compare.sh` | kill -9 under load: one-process driver (reset / no reset) vs Phoenix, same kill schedule |
| `crashpoints.sh`, `campaign.sh` | kills at 7 exact crash windows and at random points; `MUTANT=1` negative control |
| `fe-crash.sh`, `canctl-test.sh` | front-end restart; stock `canctl` as the client; `/dev/canN` mode 0660 (non-root refused) |
| `codelab.sh <step>` | the codelab checker ([CODELAB.md](CODELAB.md)): builds `template/exercise/rs_be.c`, no QPLMS or policy change up to step 7 |
| `fe-stall.sh` | front end frozen with `SIGSTOP` under traffic: the back end waits and keeps beating, QPLMS does not restart it |
| `fuzz.sh` | about 90000 random devctls against the front end |
| `poison.sh` | crash-loop guard: a frame that crashes every back end is dropped and counted |
| `hang.sh` | QPLMS heartbeat catches a stuck back end |
| `wedge.sh` | escalation ladder: restart, then controller reset, then alarm + QPLMS FAULT |
| `secpol.sh` | least privilege under a QNX security policy, refusals seen by `secpolmonitor` |
| `live-update.sh` | swap in a new back-end binary under load; refuse an incompatible one |
| `trace.sh` | kernel event trace of kill -> serving, idle and with CPU hogs; `FIFO=1` adds a run with `phoenix-be -P 20` (SCHED_FIFO, `mlockall`) |
| `phoenix-demo.sh` | the one-command demo |
| `template.sh` | the reusable restartable-driver template ([CODELAB.md](CODELAB.md)): crash windows, kills, hangs, negative control, privilege drop |

## QNX evidence (files and functions)
Function names rather than line numbers, so the table stays right as the code changes.

| QNX feature | where |
|---|---|
| Resource manager at `/dev/canN/rx0`, `tx0` (`resmgr_attach`, `iofunc`), stock `<sys/can_dcmd.h>` devctls | `src/phoenix_fe.c`: `io_devctl`, `fe_run` |
| Message passing: blocked readers kept and answered later with `MsgReply` | `src/phoenix_fe.c`: `reply_msg`, `deliver` |
| Private devctls next to the standard ones; `CLEAR_ALARM` checks the caller with `iofunc_client_info_ext` (root only) | `include/phoenix_devctl.h`, `src/phoenix_fe.c`: `io_devctl` |
| QPLMS: restart on death, heartbeat watchdog, a watcher component with `repair = "FAULT"`, `NOTIFY_ALL` and an `on_fault` report task | `config/phoenix.plms`, `scripts/sup-lib.sh`, `scripts/wedge.sh` |
| QPLMS module grouping two identical back-end components (hot standby) | `config/phoenix-standby.plms`, `scripts/standby.sh` |
| Robust process-shared mutex in shared memory (`PTHREAD_MUTEX_ROBUST`, `EOWNERDEAD`, `pthread_mutex_consistent`): the serving lock a hot standby waits on | `include/phoenix_shm.h`: `ph_shm_init`; `src/phoenix_be.c`: `be_acquire` |
| QPLMS heartbeat API: `fsp_plms_Connect`, `fsp_plms_WatchdogHeartbeat` | `src/phoenix_be.c`: `hb_init`, `hb_beat` |
| QPLMS control API: `fsp_plms_Action(START)`, checked by QPLMS against custom ability `plms/control` | `tools/phoenix-stat.c`: `rearm` |
| HAM (optional): `ham_attach`, `CONDDEATH` condition, `ham_action_restart` | `tools/phoenix-ham.c` |
| Security policy: types, abilities limited to IRQ 10 and the BAR, `derive_type`, custom abilities `plms/comp_heartbeat` and `plms/control`, operator type `phx_ops_t` | `config/phoenix-secpol.txt`, `scripts/secpol.sh`, `scripts/wedge.sh` |
| Dropping privilege after set-up: `secpol_transition_type`, `procmgr_ability` (fallback), `ThreadCtl(_NTO_TCTL_IO)` refused afterwards | `src/phoenix_be.c`: `be_drop_priv` |
| Real-time scheduling (optional): `pthread_setschedparam(SCHED_FIFO)`, `mlockall` | `tools/phoenix-be.c` (`-P`) |
| Interrupts: `InterruptAttachEvent`, `InterruptWait`, `InterruptUnmask` | `src/phoenix_be.c`: `be_run` |
| Kernel event trace: `trace_logf` user events, `tracelogger`, `traceprinter` | `include/phoenix_shm.h` (`PH_TRACE_*`), `src/phoenix_be.c`, `tools/phoenix-harness.c`, `scripts/trace.sh` |
| PCI server and MMIO: `pci_device_find/attach/read_ba/read_irq`, `mmap_device_memory` | `src/ctucan_hw.c`: `ctu_open_flags` |
| POSIX shared memory (`shm_open`) holding all driver state | `src/phoenix_shm.c`, `include/phoenix_shm.h` |
| Stock SDP `canctl` as the client | `scripts/canctl-test.sh`, `scripts/phoenix-demo.sh` |

## Code layout
`include/phoenix_shm.h` (shared memory), `src/phoenix_be.c`, `src/phoenix_fe.c`, `config/phoenix.plms` (QPLMS), `config/phoenix-secpol.txt` (security policy), `tools/phoenix-*.c` (`phoenix-ham.c` attaches HAM), `tools/phx-hog.c` (CPU hog for the loaded trace run), `tools/ctucan-mono.c`, `tools/phoenix-fuzz.c`, `scripts/compare.sh`, `scripts/crashpoints.sh`, `scripts/campaign.sh` (random crash points), `scripts/fe-crash.sh`, `scripts/fe-stall.sh` (front end frozen), `scripts/canctl-test.sh`, `scripts/fuzz.sh`, `scripts/poison.sh` (crash-loop guard), `scripts/phoenix-demo.sh` (one-command demo), `scripts/hang.sh` (heartbeat watchdog), `scripts/standby.sh` and `config/phoenix-standby.plms` (hot standby), `scripts/closed-loop.sh` (model actuator, report only), `scripts/wedge.sh` (escalation ladder), `tools/phoenix-stat.c` (health, alarm clear), `tools/ctucan-wedge.c` (wedge injection), `include/phoenix_devctl.h` (private health devctls), `scripts/secpol.sh` (least privilege), `scripts/live-update.sh`, `scripts/trace.sh` (kernel trace), `template/` (reusable restartable-driver template, [CODELAB.md](CODELAB.md)), `scripts/template.sh`, `scripts/all-tests.sh` (all of them, one log).
