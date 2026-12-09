# Phoenix CAN

**Kill the CAN driver under load, and the clients don't notice.**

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
| one-process driver, resets the controller at start (what drivers do) | 651 | 36 | 36 RX / 24 TX | 36 | 96.7% |
| one-process driver, **keeps** the controller as it is | 281 | 37 | 36 RX / 24 TX | 513 (499 of them garbage frames that fail the integrity check) | 98.6% |
| **Phoenix** | **0** | **0** | **0** | **0** | **100%** |

One run, `docs/results/compare-20261204-160010.log`: CAN FD 64-byte frames, 20000 each way at
2500/s, 40 kills scheduled (36 landed on each baseline, 37 on Phoenix). Five more runs on the final
code (`compare-20261205-101835.log` to `-102310.log`, 34 or 35 kills landed in each): restart-at-start lost
603–639 RX frames, keep-as-is lost 153–879 with 348–1247 garbage frames, Phoenix 0 every time.
Other runs with a different restarter (HAM, or our own `phoenix-sup`) give the same picture: [DESIGN.md › Results](docs/DESIGN.md#results-qemu-822-vm-scriptscomparesh-2026-12-04).

**What these tables measure:** every row is a driver we wrote. The baselines are our own one-process
driver (`tools/ctucan-mono.c`); QPLMS or HAM only starts it again after the kill, and it loses about
the same frames whichever restarter is used. The losses come from the one-process design (the
hardware code and the client sessions die together), not from the restarter. Nothing here measures
or rates QNX's own software.

**Against the strongest conventional setups we could build**, 20 runs each (10000 frames each way at
2000/s, 8 kills per run; code at 4b24c43, before the bus-off and RX-filter work;
[details and limits](docs/results/baseline-20runs-20261206.md)):

| setup (our drivers; QPLMS restarts them unless noted) | RX lost, median (range) | TX lost, median (range) | client errors per run | runs with 0 lost |
|---|---|---|---|---|
| restart, resets the controller | 107 (94–533) | 2 (1–8) | 16 | 0 of 20 |
| restart, client reopens in a tight loop | 128 (112–149) | 3 (1–9) | 16 | 0 of 20 |
| **keeps** the controller, no reset | 25 (0–426) | 3 (0–6) | 16 | 0 of 20 |
| keeps the controller, tight reopen | 28 (0–89) | 2 (0–8) | 16 | 0 of 20 |
| restart, tight reopen, restarted by HAM | 137 (124–156) | 2 (0–6) | 16 | 0 of 20 |
| **Phoenix** | **0 (0–0)** | **0 (0–0)** | **0** | **20 of 20** |

Outage time (kill to next frame) is about the same for every setup, 6.9–8.8 ms median: Phoenix wins on
what happens to frames and clients during the outage, not on speed.

**A real job across crashes: reflashing an ECU** (`scripts/flash.sh`, [log](docs/results/flash-20261209-065825.log)).
A tester on unit 0 sends a 1 MiB image to a simulated ECU on unit 1 with UDS (RequestDownload,
TransferData, RequestTransferExit) over ISO-TP, the protocols diagnostic testers use
(`tools/phx-isotp.c`, written from the public protocol descriptions). While it runs, unit 0's driver is
killed with `kill -9` nine times and live-updated v1 → v2 once. The ECU checks the image's SHA-256.

| driver on the tester's side | session | time | block retries | ECU saw |
|---|---|---|---|---|
| no faults (reference, [log](docs/results/flash-20261209-065729.log)) | done | 40.0 s | 0 | a clean transfer |
| one-process driver (restarted by QPLMS), plain tester | **aborted** at block 31 of 257, on the second kill (flow-control timeout) | 6.8 s | 0 | a broken transfer |
| same driver, tester that reopens and retries a whole block (up to 5 times) | done | 49.2 s (+23%) | 4 | 4 aborted ISO-TP messages; image OK |
| **Phoenix**, 9 kills + 1 live update | **done, unchanged tester** | **40.6 s** | **0** | **a clean transfer, SHA-256 matches** |

Phoenix's session sent exactly the same 16,912 frames as the run with no faults. An earlier run of the
same test ([log](docs/results/flash-20261209-053957.log)) gives the same picture: Phoenix 33.1 s with 0
retries, the plain tester aborted at block 15 on the first kill, the retrying tester took 43.8 s with 4
retries. The time per run moves with the VM's load (about 31 KiB/s at best, set by the 1 ms gap
between ISO-TP frames).

**One hour of random faults** (`scripts/soak.sh`, [log](docs/results/soak-20261209-055450.log)): 15,332 faults
in 60 minutes on one back end under QPLMS: 11,418 `kill -9`, 3,162 hangs (the back end
frozen with SIGSTOP until the QPLMS heartbeat replaced it) and 752 live updates between v1
and v2, at random, about 4 a second, while 360,000 CAN FD frames went each way. **0 lost,
0 duplicated, 0 corrupt, 0 client errors**, in both directions; every fault was followed by a new
back end (0 stuck). Frames that arrive while a back end is frozen wait for the heartbeat (about
0.2 s), so a quarter of them came later than 10 ms (p99 latency 215 ms); none was lost. The back
end's own recovery step took a median 1.2 ms (p99 4.5 ms, worst 46.8 ms) over 15,333 starts. The log
keeps every fault, every back-end start line and the harness output (recovery times recomputed from it in
[`soak-20261209-055450.log.recovery`](docs/results/soak-20261209-055450.log.recovery), since the log's own summary step hit a script bug).

## For judges

| Criterion | What to look at | Where it is shown |
|---|---|---|
| Technological implementation | A new back end resumes from the controller's own RX FIFO pointer and TX status; exactly-once TX (journal plus TX status) and RX; a restart → reset → alarm ladder | [DESIGN.md › Recovery](docs/DESIGN.md#recovery-without-resetting-the-controller); `scripts/crashpoints.sh` (1173 kills at 7 exact crash windows, 0 lost, with a negative control that loses frames); [FORMAL.md](docs/FORMAL.md) (TLA+ model, checked with TLC); controller gaps closed: bus-off detection with ERCRST recovery, CTU bit timing, hardware RX timestamps, an RX ID filter (`scripts/driver-gaps.sh`, 37 checks; QEMU models no fault confinement or bit timing, so those parts are tested with a fake fault source and register read-back) |
| Design (a product, not a demo) | A 1 MiB UDS/ISO-TP ECU flash completes across 9 kills and a live update with an unchanged tester, in the time of a fault-free run (the one-process driver aborts it); 15,332 random faults in one hour, 0 lost; starts from a QNX boot image under QPLMS; stock `canctl` works unchanged; a least-privilege security policy; a release build without test hooks; two controllers behind one front end | `scripts/flash.sh`, `scripts/soak.sh`, `scripts/boot-image.sh`, `scripts/canctl-test.sh`, `scripts/secpol.sh`, `scripts/sja1000.sh`; 18 test suites in `scripts/all-tests.sh` |
| Potential impact, and why a real-time OS | Live driver update and hang recovery with no client changes, for gateways, telematics units, bench and HIL rigs, diagnostics and flashing sessions; kill → serving in 2.3–13.7 ms in the kernel trace | [IMPACT.md](docs/IMPACT.md), [SAFETY.md](docs/SAFETY.md), `scripts/trace.sh` |
| Innovation and AI | Driver state kept outside the driver process, plus resuming the controller instead of resetting it; AI mutation testing of the test suite (22/30 and 24/30 bugs caught on first contact) | [ai/README.md](ai/README.md) |
| Best use of QNX-specific technologies | Resource manager and message passing, QPLMS restart and heartbeat, security policy and privilege drop, robust shared mutexes (hot standby), kernel event trace, `mkqnximage` | the QNX evidence table below |

## Build and run

- **QNX version:** QNX SDP 8.0 (the free non-commercial licence works).
- **Toolchain:** `qcc -Vgcc_ntox86_64` from the SDP, on Linux (tested on Ubuntu 24.04 under WSL2); `make ARCH=aarch64le` builds with `-Vgcc_ntoaarch64le`.
- **Target:** the QNX 8.0 x86_64 QEMU image (`com.qnx.qnx800.quickstart.qemu`, built with `mkqnximage`) in QEMU 8.2.2 with KVM and `-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0`. Arm: a QNX 8.0 aarch64le guest on QEMU `virt` under TCG, set up by `scripts/vm-aarch64.sh` ([AARCH64.md](docs/AARCH64.md)).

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

All 17 rows: [RUNNING.md › QNX evidence](docs/RUNNING.md#qnx-evidence-feature-code-the-test-that-shows-it).

## Details

**Category fit (Low-level, QNX Driver Development Kit):** Phoenix keeps the DDK's CAN device paths
(`/dev/canN/rx0` and `tx0`) and answers the subset of the `<sys/can_dcmd.h>` devctls that stock
`canctl` uses, so the SDP's `canctl` works unchanged. It replaces only the resource-manager half of
the DDK's `libcan`, because that half runs in the same process as the hardware code and dies with it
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

**What Phoenix adds on top of QPLMS or HAM:** they restart a crashed driver, and Phoenix uses QPLMS for exactly that. HAM's client
recovery library (`ha_attach`, `ha_ReConnectAttach`) lets each client reconnect and rebuild its own
state, with client code. Phoenix works on the driver side and makes the restart invisible to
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
- **1173 kills at 7 exact crash windows** in the RX and TX paths, plus 836 at random points:
  0 lost, 0 duplicated, 0 corrupt at the tested rates. With recovery compiled out, the same tests lose and
  duplicate frames.
- **Hangs:** a QPLMS heartbeat that only beats while both RX and TX are moving catches a stuck back
  end; serving again in about 220 ms, 0 lost.
- **Wedged controller** (TX stuck until the controller is re-initialised): restart, then controller
  reset, then alarm. With one wedge, TX was out about 2.5 s and 0 frames were lost. Without the ladder,
  2609 of 4000 frames were lost. With a permanent wedge: 3 resets, then the alarm, QPLMS marks the
  health component FAULT, RX keeps flowing, and an operator clear brings TX back.
- **Least privilege** (QNX security policy): the front end has no hardware access at all, and the back
  end drops its own after set-up. **Live update** of the back end under load, 0 lost.
  **Kernel-trace timing** (kernel timestamps on an emulated CPU, not target timing): kill → serving
  in 2.3–13.7 ms (160 kills at 500 frames/s); the same with the
  back end at SCHED_FIFO 20 and memory locked, under the policy (3.1–4.1 ms). With idle CPUs at
  100 frames/s it is slower (median 11.5 ms, worst 42.7 ms), and the trace shows why: the kernel
  takes longer to tear down the dead process.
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
