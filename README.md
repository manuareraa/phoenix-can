# Phoenix CAN

**Kill the CAN driver's back end under load, and the clients don't notice.**

Phoenix is a CAN FD driver for **QNX 8.0**, split into a front end (the resource manager that clients
open) and a back end (the half that owns the controller). When the back end is killed, hangs, or is
swapped for a new binary under load, QPLMS starts a new one, and that new back end picks up the
controller's own state **without resetting it**. Clients that use the supported devctls (stock
`canctl` included) see no error, no lost frame and no duplicate, with no reconnect code. If a restart
can't fix it, Phoenix resets the controller, then raises an alarm. Everything is measured on
QEMU 8.2.2: x86_64 with KVM (CTU CAN FD and SJA1000 models), plus an aarch64le port under TCG
emulation ([AARCH64.md](docs/AARCH64.md)). Nothing has run on real silicon yet.

| kill -9 under load, the driver restarted at once | RX lost | TX lost | client errors | RX E2E faults | RX on time ≤ 10 ms |
|---|---|---|---|---|---|
| one-process driver, resets the controller at start (our one-process baseline) | 651 | 36 | 36 RX / 24 TX | 36 | 96.7% |
| one-process driver, **keeps** the controller as it is | 281 | 37 | 36 RX / 24 TX | 513 (499 of them garbage frames that fail the integrity check) | 98.6% |
| **Phoenix** | **0** | **0** | **0** | **0** | **100%** |

One run, `docs/results/compare-20261204-160010.log`: CAN FD 64-byte frames, 20000 each way at
2500/s, 40 kills scheduled (36 landed on each baseline, 37 on Phoenix). Five more runs on the final
code (`compare-20261205-101835.log` to `-102310.log`, 34 or 35 kills landed in each): restart-at-start lost
603–639 RX frames, keep-as-is lost 153–879 with 348–1247 frames the harness could not match to anything sent, Phoenix 0 every time.
Earlier runs with other restarters (HAM, or our own `phoenix-sup`) also show Phoenix at 0 and our baseline losing frames: [DESIGN.md › Results](docs/DESIGN.md#results-qemu-822-vm-scriptscomparesh-2026-12-04).

**What these tables measure:** every row is a driver we wrote. The baselines are our own one-process
driver (`tools/ctucan-mono.c`); QPLMS (HAM in some earlier runs) only starts it again after the kill.
The losses come from that one-process design: the hardware code and the client sessions die
together. Nothing here measures or rates QNX's own software.

**Against the strongest conventional setups we could build**, 20 runs each (10000 frames each way at
2000/s, 8 kills per run; code at 4b24c43, before the bus-off and RX-filter work;
[details and limits](docs/results/baseline-20runs-20261206.md)):

| setup (our drivers, restarted by QPLMS) | RX lost, median (range) | TX lost, median (range) | client errors per run | runs with 0 lost |
|---|---|---|---|---|
| restart, resets the controller | 107 (94–533) | 2 (1–8) | 16 | 0 of 20 |
| restart, client reopens in a tight loop | 128 (112–149) | 3 (1–9) | 16 | 0 of 20 |
| **keeps** the controller, no reset | 25 (0–426) | 3 (0–6) | 16 | 0 of 20 |
| keeps the controller, tight reopen | 28 (0–89) | 2 (0–8) | 16 | 0 of 20 |
| **Phoenix** | **0 (0–0)** | **0 (0–0)** | **0** | **20 of 20** |

Outage time (kill to next frame) is about the same for every setup, 6.9–8.8 ms median: Phoenix wins on
what happens to frames and clients during the outage, not on speed.

**A real job across crashes: reflashing an ECU** (`scripts/flash.sh`, three runs: [1](docs/results/flash-20261209-092315.log), [2](docs/results/flash-20261209-092642.log), [3](docs/results/flash-20261209-092832.log)).
A tester on unit 0 sends a 1 MiB image to a simulated ECU on unit 1 with UDS (RequestDownload,
TransferData, RequestTransferExit) over ISO-TP, the protocols diagnostic testers use
(`tools/phx-isotp.c`, written from the public protocol descriptions). While it runs, unit 0's driver is
killed with `kill -9` nine times and live-updated v1 → v2 once (each log shows the `LIVE UPDATE v1->v2`
line and 6 back-end starts on software v2; `flash.sh` fails the run if the update does not take effect).
The ECU checks the image's SHA-256.

| driver on the tester's side | sessions completed | time | block retries |
|---|---|---|---|
| **Phoenix**, 9 kills + 1 live update, unchanged tester | **3 of 3, SHA-256 matches** | **32.2 s each** | **0** |
| our one-process driver (restarted by QPLMS), plain tester | 1 of 3: aborted at block 15 of 257 on the first kill, and at block 210 on the ninth (flow-control timeout); one run got through | 32.4 s for the one that finished | 0 |
| same driver, tester that reopens and retries a whole block (up to 5 times) | 3 of 3 | 34.3–40.6 s (+6% to +26%) | 1–4 |

Phoenix ran at the full line rate in every run (31.8 KiB/s, the best any session reached, set by the
1 ms gap between ISO-TP frames), so the faults cost it no measurable time. Whether the plain tester
survives depends on where the kills land. Two earlier runs agree: in
[`flash-20261209-053957.log`](docs/results/flash-20261209-053957.log) and
[`flash-20261209-065825.log`](docs/results/flash-20261209-065825.log) Phoenix finished with 0 retries,
the plain tester aborted (block 15, block 31) and the retrying tester needed 4 retries (+23–32%). In
`065825` the live update did not install (`mv: ... Operation not permitted`, a root-owned file left in
`/tmp` by an earlier run), so that run had 10 kills and no update; that is why `flash.sh` now checks.

**One hour of random faults** (`scripts/soak.sh`, [log](docs/results/soak-20261209-055450.log)): 15,332 faults
in 61 minutes on one back end under QPLMS: 11,418 `kill -9`, 3,162 hangs (the back end
frozen with SIGSTOP until the QPLMS heartbeat replaced it) and 752 live updates between v1
and v2, at random, about 4 a second. 360,000 CAN FD frames went each way while the first
15,199 back-end restarts happened (the harness's own count); the last 133 faults came after
the traffic had finished, because the script stopped the injector about 35 s late. **0 lost,
0 duplicated, 0 corrupt, 0 client errors**, in both directions; every fault was followed by a new
back end (0 stuck). The harness's `core_resets 1` is the first start; every later back end resumed
without resetting the controller. Frames that arrive while a back end is frozen wait until the
hang is detected, which our QPLMS configuration sets to 2 missed 100 ms heartbeats, so about
0.2–0.3 s; that is our configured detection period, not the driver's recovery time. So a quarter of
the frames came later than 10 ms (p99 latency 215 ms); none was lost. The back
end's own recovery step took a median 1.2 ms (p99 4.5 ms, worst 46.8 ms) over 15,333 starts. The log
keeps every fault, every back-end start line and the harness output (recovery times recomputed from it in
[`soak-20261209-055450.log.recovery`](docs/results/soak-20261209-055450.log.recovery), since the log's own summary step hit a script bug).

## For judges

| Criterion | What to look at | Where it is shown |
|---|---|---|
| Technological implementation | A new back end resumes from the controller's own RX FIFO pointer and TX status; exactly-once TX (journal plus TX status) and RX; a restart → reset → alarm ladder | [DESIGN.md › Recovery](docs/DESIGN.md#recovery-without-resetting-the-controller); `scripts/crashpoints.sh` (1173 kills at 7 exact crash windows, 0 lost, with a negative control that loses frames); `scripts/stepkill.sh` (a `SIGKILL` after every single instruction of the back end's RX, TX and recovery paths: 4,191 kills, 0 lost, 0 duplicated, 0 corrupt; with recovery compiled out, 816 of 2,027 kills fail; [STEPKILL.md](docs/STEPKILL.md)); [FORMAL.md](docs/FORMAL.md) (TLA+ model, checked with TLC); controller gaps closed: bus-off detection with ERCRST recovery, CTU bit timing, hardware RX timestamps, an RX ID filter (`scripts/driver-gaps.sh`, 37 checks; QEMU models no fault confinement or bit timing, so those parts are tested with a fake fault source and register read-back) |
| Design (a product, not a demo) | A 1 MiB UDS/ISO-TP ECU flash completes across 9 kills and a live update with an unchanged tester, 0 retries, at full line rate, 3 runs of 3 (on our one-process driver the same tester aborted in 2 of 3); 15,332 random faults in one hour (15,199 restarts during the traffic), 0 lost; starts from a QNX boot image under QPLMS; stock `canctl` works unchanged; a least-privilege security policy; a release build without test hooks; two controllers behind one front end | `scripts/flash.sh`, `scripts/soak.sh`, `scripts/boot-image.sh`, `scripts/canctl-test.sh`, `scripts/secpol.sh`, `scripts/sja1000.sh`; 18 test suites in `scripts/all-tests.sh` |
| Potential impact, and why a real-time OS | Live driver update and hang recovery with no client changes, for gateways, telematics units, bench and HIL rigs, diagnostics and flashing sessions; our back end's kill → serving median 2.8–6.7 ms (worst 22.9 ms) at 500 frames/s in the kernel trace on this VM | [IMPACT.md](docs/IMPACT.md), [SAFETY.md](docs/SAFETY.md), `scripts/trace.sh` |
| Innovation and AI | Driver state kept outside the driver process, plus resuming the controller instead of resetting it; AI mutation testing of the test suite (22/30 and 24/30 bugs caught on first contact) | [ai/README.md](ai/README.md) |
| Best use of QNX-specific technologies | Resource manager and message passing, QPLMS restart and heartbeat, security policy and privilege drop, robust shared mutexes (hot standby), kernel event trace, `mkqnximage` | the QNX evidence table below |

## Build and run

- **QNX version:** QNX SDP 8.0 (the free non-commercial licence works).
- **Toolchain:** `qcc -Vgcc_ntox86_64` from the SDP, on Linux (tested on Ubuntu 24.04 under WSL2); `make ARCH=aarch64le` builds with `-Vgcc_ntoaarch64le`.
- **Target:** the QNX 8.0 x86_64 QEMU image (`com.qnx.qnx800.quickstart.qemu`, built with `mkqnximage`) in QEMU 8.2.2 with KVM and `-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0`. Arm: a QNX 8.0 aarch64le guest on QEMU `virt` under TCG, set up by `scripts/vm-aarch64.sh` ([AARCH64.md](docs/AARCH64.md)).

Target image and VM (what `scripts/boot-image.sh` and `setup/vm.sh` run):
```
mkqnximage --noprompt --force --type=qemu --arch=x86_64 --hostname=phoenix --macaddr="$MAC" \
    --ssh-ident="$KEY" --cpu=2 --ram=1G --build
qemu-system-x86_64 -name phoenix -smp 4 --enable-kvm --cpu host -m 4G \
    -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
    -netdev bridge,br=virbr0,id=net0 -device virtio-net-pci,netdev=net0,mac=$MAC \
    -pidfile output/qemu.pid -nographic -kernel output/ifs.bin -serial file:output/qemu.out \
    -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
    -object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0 -device kvaser_pci,canbus=cb0 -device edu
```
Build and test:
```
source ~/qnx800/qnxsdp-env.sh
make                                   # -> build/x86_64/ (with test hooks); make release for the deploy build
VM_IP=<target> scripts/phoenix-demo.sh # kills the back end 4 times while stock canctl reads 30 frames, in order, once each
VM_IP=<target> scripts/all-tests.sh    # every test suite, one log in logs/
VM_IP=<target> scripts/flash.sh       # 1 MiB UDS/ISO-TP ECU flash across 9 kills + 1 live update, then the same on the one-process driver (~3 min)
VM_IP=<target> scripts/soak.sh        # one hour of random kill -9, hangs and live updates (SOAK_S=600 for 10 min)
```
Full set-up, every test script and the target image details: [docs/RUNNING.md](docs/RUNNING.md).

## QNX evidence (short)

| QNX feature | Code | Shown by |
|---|---|---|
| Resource manager at `/dev/canN/rx0`, `tx0`; stock `<sys/can_dcmd.h>` devctls | `src/phoenix_fe.c`: `io_devctl`, `fe_run` | `scripts/canctl-test.sh` (stock `canctl`) |
| Message passing: blocked readers answered later with `MsgReply`, `io_unblock` | `src/phoenix_fe.c`: `reply_msg`, `deliver`, `io_unblock` | `scripts/crashpoints.sh` |
| QPLMS restart, heartbeat watchdog, FAULT state | `config/phoenix.plms`; `src/phoenix_be.c`: `hb_init`, `hb_beat` | `scripts/crashpoints.sh`, `scripts/hang.sh`, `scripts/wedge.sh` |
| Security policy and privilege drop (`secpol_transition_type`) | `config/phoenix-secpol.txt`; `src/phoenix_be.c`: `be_drop_priv` | `scripts/secpol.sh` |
| Robust process-shared mutex (`EOWNERDEAD`) for hot standby | `src/phoenix_be.c`: `be_acquire` | `scripts/standby.sh` |
| Kernel event trace (`trace_logf`, `tracelogger`) | `src/phoenix_be.c`, `tools/phoenix-harness.c` | `scripts/trace.sh` |
| PCI server and MMIO (`pci_device_*`, `mmap_device_memory`) | `src/ctucan_hw.c`: `ctu_open_flags` | `scripts/run-on-vm.sh ctucan-probe` |
| Process debugging through procfs: single-step a thread (`DCMD_PROC_RUN`, `_DEBUG_RUN_STEP`), breakpoints, then `SignalKill` to that one thread | `tools/phoenix-step.c` | `scripts/stepkill.sh` ([STEPKILL.md](docs/STEPKILL.md)) |

All 18 rows: [RUNNING.md › QNX evidence](docs/RUNNING.md#qnx-evidence-feature-code-the-test-that-shows-it).

## Details

**Category fit (Low-level, QNX Driver Development Kit):** Phoenix keeps the DDK's CAN device paths
(`/dev/canN/rx0` and `tx0`) and answers the subset of the `<sys/can_dcmd.h>` devctls that stock
`canctl` uses, so the SDP's `canctl` works unchanged. It replaces only the resource-manager half of
the DDK's `libcan`: in that design it shares a process with the hardware code, and our design goal was a
client side that outlives a crash of the hardware side
([why](docs/RUNNING.md#how-phoenix-fits-the-qnx-driver-development-kit)).

**How it relates to the DDK CAN interface:** it is a subset, not the whole interface. The front end
answers twelve standard devctls (`READ_CANMSG_EXT`, `WRITE_CANMSG_EXT`, the raw RX/TX ones,
`GET_MID`/`SET_MID`, `GET_MFILTER`/`SET_MFILTER`, `GET_INFO`, `GET_STATS`, `ERROR`) plus its own private
ones, and has no `read()`/`write()`/`io_notify` handlers. `SET_MID` with `SET_MFILTER` is a software RX
filter in the front end, one per unit: it is shared by every `rx0` client (so one client can narrow what
the others see), and the IDE bit is not part of the mask.
A client that needs more than that will not work unchanged.

**Who it is for [I]:** the two strongest uses are live update of the driver under load and
recovery from a hung driver, both with no reconnect logic in the client. Realistic users: builders
of gateways and telematics units on QNX x86, HIL and bench rigs, and diagnostics or flashing
sessions, where a dropped frame costs a failed session rather than one late signal. We found no
field report of a CAN driver process crashing in production ([IMPACT.md](docs/IMPACT.md)).

**How Phoenix relates to QPLMS and HAM:** QPLMS starts and restarts processes and watches heartbeats, and
Phoenix uses it for exactly that. HAM's client recovery library (`ha_attach`, `ha_ReConnectAttach`) is
the documented way for a client to reconnect and rebuild its own state in client code. Phoenix works on the driver side and makes the restart invisible to
unchanged clients: they keep their file descriptors, and every frame in the controller's FIFO or in
flight is delivered exactly once. When a restart can't fix a fault (a wedged controller), it moves up
to a controller reset and then raises an alarm through QPLMS.

**Other QNX work close to this one [V, public pages read 2026-12-09]:** `NikhilGogu/qnx-ctucanfd`
is a `libcan` driver for the same QEMU CTU CAN FD controller; when it dies, a supervisor starts a new
one and clients reopen their devices, and its README says frames queued in the dead driver are lost.
`tpm-tis` keeps a QNX TPM driver restartable without resending a command, a different device.
Restarting a driver process is common to all of these. Phoenix is about the **controller's own
state**: the new back end resumes from the RX FIFO pointer and TX status the controller still holds,
so no CAN frame is lost or repeated and no client reopens.

Also measured, each with a negative control that fails:
- **1173 kills at 7 exact crash windows** in the RX and TX paths (`crashpoints-20261204-094252.log`: 318,
  `-094400.log`: 855 kills during recovery), plus 836 at random points (`-102715.log`): 0 lost, 0 duplicated,
  0 corrupt at the tested rates. With recovery compiled out, the same tests lose and duplicate frames.
  An earlier overload run (703 kills at 250 frames/s while the RX FIFO was overflowing) counted
  1 frame as lost after a flushed FIFO, reported by the driver, not silent ([DESIGN › Crash-point tests](docs/DESIGN.md#crash-point-tests-scriptscrashpointssh)).
- **Hangs:** a QPLMS heartbeat that only beats while both RX and TX are moving catches a stuck back
  end; serving again in about 220 ms, 0 lost.
- **Wedged controller** (TX stuck until the controller is re-initialised): restart, then controller
  reset, then alarm. With one wedge, TX was out about 2.5 s and 0 frames were lost. Without the ladder,
  2609 of 4000 frames were lost. With a permanent wedge: 3 resets, then the alarm, QPLMS marks the
  health component FAULT, RX keeps flowing, and an operator clear brings TX back.
- **Least privilege** (QNX security policy): the front end has no hardware access at all, and the back
  end drops its own after set-up. **Live update** of the back end under load, 0 lost.
  **Kernel-trace timing** (kernel timestamps on an emulated CPU, not target timing): our back end's
  kill → serving time at 500 frames/s has a median of 2.8–6.7 ms per run, 95th percentile up to 11.8 ms,
  worst 22.9 ms (280 kills in 7 trace logs, idle and loaded); with the
  back end at SCHED_FIFO 20 and memory locked, under the policy, 3.1–4.1 ms. With idle CPUs at
  100 frames/s it is slower (median 11.5 ms, worst 42.7 ms). The extra time falls before our new back
  end starts; we think the emulator's idle virtual CPUs cause it [I], and did not test on hardware.
- **Hot standby** (optional, `config/phoenix-standby.plms`): because the state lives outside the
  process, a second back end waits, already set up, on a robust mutex in the shared memory and takes
  over when the serving one dies, without a new process. Median kill → serving 0.9 to 8.5 ms
  against 10.5 to 17.4 ms for a plain restart in the same run (13 runs, 0 lost; 1.8 to 16 times
  faster; on the final code 2.6 to 8.5 ms, see DESIGN › Hot standby). The test's pass rule was changed from "2x faster" to "median lower" after a 1.9x run
  ([docs/results/README.md](docs/results/README.md)). A better worst case is not claimed.
- **A second controller:** `phoenix-be-sja` drives an SJA1000 (classic CAN, port I/O, QEMU
  `kvaser_pci`) behind the same front end, clients and harness. Its exactly-once uses no device
  query: a 2-instruction section with interrupts off, and a TX frame counts as sent only when the
  chip reports the transmission complete. In five runs (440 crash-point deaths, 150 random kills)
  no frame was lost or duplicated by a kill; one run lost one frame to a
  counted FIFO overrun, cause not proven [I]: an emulator stall, or the test build's 2 ms widened
  window with interrupts off. The same kills without interrupts-off went wrong 36 times in 150.
  This held on the tested configuration (one 4-vCPU KVM guest) and rests on kernel behaviour QNX
  does not document [I] ([docs/SJA1000.md](docs/SJA1000.md)). QEMU only.
- **Do the tests catch real bugs?** An AI model read the recovery code and wrote 30 realistic bugs;
  the suite caught **22 of 30** on first contact. A second round by a stronger model, 30 new bugs:
  **24 of 30**. The misses showed four real gaps in our tests (two per round), now closed, so
  **26 of 30** in each round after closing the gaps the mutants showed (not an out-of-sample score).
  The other 4 per round make no difference on x86 or in any reachable case, each argued
  ([ai/README.md](ai/README.md)).
- **Model-checked recovery:** a hand-written TLA+ model of the recovery, checked with TLC for small
  sizes (up to 4 frames, 3 back-end and 2 front-end kills): 36 of 36 models give the expected result
  (`docs/results/tla-20261205-165622.log`), controls and AI mutants are rejected, and it found two
  real bugs on the Arm path, both fixed in C. Not a proof, and not a check of the C code itself
  ([docs/FORMAL.md](docs/FORMAL.md)).
- **Boot image:** `scripts/boot-image.sh` builds a fresh QNX 8.0 image with `mkqnximage` in which
  QPLMS starts Phoenix at boot. Nothing is copied or started by hand.

**AI in development:** AI is used to test the tests, and it is not in the driver. Two Claude models
(Sonnet in round 1, Opus in round 2) were given the recovery code and asked to write small,
realistic bugs that slip past the tests. Each bug is one edit, applied mechanically to a fresh copy,
built, and run through the real suite on QNX 8.0. The prompt, the models' raw answers and every
per-mutant log are committed, so the run repeats with no AI access ([ai/README.md](ai/README.md)).

![Phoenix CAN architecture: clients, phoenix-fe resource manager, shared memory, phoenix-be restarted by QPLMS, CTU CAN FD controller not reset](docs/architecture.svg)

**How:** `phoenix-fe` is the resource manager at `/dev/canN/rx0` and `tx0`, with the stock
`<sys/can_dcmd.h>` devctls, so the SDP's own `canctl` works. It never touches hardware. `phoenix-be`
owns the controller and keeps all its state in shared memory. A new back end does **not** reset an
enabled controller. It reads what the hardware kept: frames waiting in the RX FIFO, and the TX buffer
state that says whether the in-flight frame left. Exactly-once RX relies on one x86 `MOVS` per FIFO
word, so **it holds on x86 only** ([why](docs/DESIGN.md#rx-exactly-once-on-other-cpus)). The
aarch64le build runs the demo, crash-point, standby and comparison tests under TCG, but there a kill
in one RX window loses the frames being moved (counted, never duplicated: 17 of 17 such kills)
([AARCH64.md](docs/AARCH64.md)).

**Run it:** `VM_IP=<target> scripts/phoenix-demo.sh` kills the back end 4 times while stock `canctl`
reads 30 frames in order, once each. `scripts/all-tests.sh` runs every test into one log.
Set-up and test list: [docs/RUNNING.md](docs/RUNNING.md).

**Use the pattern in your own driver:** [`template/`](template) is a small restartable back end
(versioned shared-memory state, journal plus "ask the device", QPLMS restart and heartbeat, privilege
drop) that runs without hardware. [docs/CODELAB.md](docs/CODELAB.md) walks through it step by step,
with Phoenix as the worked example. `scripts/template.sh` kills it at every crash window on QNX 8.0.

**Not claimed:** anything on real silicon (every number here is from QEMU 8.2.2's CTU CAN FD model); real-bus timing; bus-off on a real bus (detection and ERCRST recovery are implemented, but tested only with a fake fault source, as QEMU models none); a front-end crash being invisible (clients see it);
exactly-once RX off x86; RX frames sent while the controller is being reset (the reset rung accepts
that loss, and E2E flags it); behaviour on a real bus when nobody ACKs a frame [I, not tested]: the
controller retries that frame forever, the TX watchdog then restarts the back end in a loop, and the
ladder ends in a controller reset and an alarm for what is a normal bus condition (QEMU always ACKs);
any safety certification ([what that would need](docs/SAFETY.md)). Restartable drivers are an old idea (MINIX 3;
Nooks/shadow drivers; CuriOS, David et al., OSDI 2008, which keeps client state outside the
restartable server,
<https://www.usenix.org/legacy/events/osdi08/tech/full_papers/david/david_html/paper.html>;
user-level restartable drivers on seL4 [?], see [IMPACT.md](docs/IMPACT.md#7-prior-art-we-build-on)). What Phoenix adds is keeping the controller's own state across the restart on QNX, measured
frame by frame. Full list: [DESIGN.md › Not claimed](docs/DESIGN.md#not-claimed).

Docs: [DESIGN.md](docs/DESIGN.md) (design and every result) · [RUNNING.md](docs/RUNNING.md) (set-up,
tests, QNX evidence) · [CODELAB.md](docs/CODELAB.md) (make your own driver restartable) ·
[SAFETY.md](docs/SAFETY.md) (fault model, measured recovery times, freedom from interference; no certification) ·
[FORMAL.md](docs/FORMAL.md) (TLA+ model of the recovery) · [SJA1000.md](docs/SJA1000.md) (second controller) ·
[IMPACT.md](docs/IMPACT.md) (why it matters, sources) ·
[MCP2518FD.md](docs/MCP2518FD.md) (planned Raspberry Pi 5 back end, untested).

Licence: Apache-2.0. Written from register facts read from QEMU's CTU CAN FD model and the CTU CAN FD
datasheet (v2.7); no code copied from QEMU's GPL headers. The QEMU `virt` startup in
`platform/qemu-virt-aarch64/startup-main.c` is adapted from the Raspberry Pi 5 board startup in the QNX
BSP source (Copyright BlackBerry Limited, Apache-2.0), with that notice kept and our changes stated.
