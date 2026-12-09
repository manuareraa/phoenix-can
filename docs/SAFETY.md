# Phoenix and a safety argument

**Phoenix is not safety certified, and this page is not a safety case.** It runs on the standard
QNX SDP 8.0, it was tested only on QEMU's CTU CAN FD model, and no assessor has looked at it. This
page shows how the design maps to the questions a functional-safety engineer would ask (ISO 26262
vocabulary), and gives the numbers we measured, so someone building a real system can see what
they would still have to do.

## 1. Freedom from interference between the front end and the back end

The split ([DESIGN.md › The split](DESIGN.md#the-split)) is meant to keep a fault in one part from
spreading to the other.

**Spatial (memory):**
- `phoenix-fe` and `phoenix-be` are separate processes with separate address spaces. A wild pointer
  in one can't write to the other's private memory. Since 2026-12-05 neither can write the other's
  shared state either: each half's state is its own object, mapped read-only by the other side
  (opened `O_RDONLY`, so `mprotect` can't undo it). The only object both write is the one holding
  the two semaphores. What each side reads from the other is still treated as untrusted (below).
- Under [`config/phoenix-secpol.txt`](../config/phoenix-secpol.txt) the front end's type `phx_fe_t`
  has no hardware ability at all: no I/O privity, no interrupts, no physical memory. A bug in its
  client-message parsing can't reach the controller. The back end drops its own hardware abilities
  after set-up by switching to a derived type
  ([DESIGN.md › Least privilege](DESIGN.md#least-privilege-a-qnx-security-policy)).
- The front end checks every client message: data length clamped to 64, and the declared size
  clamped to the size actually received (a bug the fuzzer review found).

**The shared channel is three shared-memory objects** (mode 0600, created by the front end):
`/phoenix-can<N>` (front end writes, back end reads), `/phoenix-can<N>.be` (back end writes, front
end reads) and `/phoenix-can<N>.sync` (the semaphores) ([DESIGN.md › Shared memory](DESIGN.md#shared-memory)).
Each side reads what the other writes, so each must treat it as untrusted:

| direction | what is read | how it is bounded |
|---|---|---|
| front end → back end | TX frames | the back end maps the length through the DLC table (at most 64 bytes); ring indices are taken modulo the ring size |
| back end → front end | RX frames | the front end refuses an `rx_head` more than one ring ahead of `rx_tail` and a slot with the wrong sequence number (counted in `fe_ring_errors`, RX paused, TX goes on); it clamps the frame length to 64 before copying it into a client message. The client queue is in the front end's own object now, out of the back end's reach. `scripts/corrupt.sh` tests this |
| back end → front end | counters, health | copied as numbers; a wrong value gives a wrong report, not a memory fault |

**Gaps (not closed):**
- The fuzzer ([DESIGN.md › Fuzzing](DESIGN.md#fuzzing-the-front-end-scriptsfuzzsh-toolsphoenix-fuzzc))
  attacks the client devctl path. For the shared memory there are only three hand-written bad
  values (`scripts/corrupt.sh`), not a fuzzer. Random writes into the back-end part are still untested.
- A back end that is corrupting memory can still hand the front end wrong frame contents or a wrong
  sequence position. Phoenix can't tell a wrong payload from a right one. That is the job of
  end-to-end protection in the application (a counter plus CRC per message, as in AUTOSAR E2E). The
  test harness checks exactly that on every frame, and every result on the other pages includes it.

**Temporal (CPU time):** the back end runs at priority 10. In the kernel-trace test, four busy loops
at priority 9 (one per CPU) did not stretch recovery
([DESIGN.md › Kernel trace](DESIGN.md#kernel-trace-measurement-of-recovery-time)). That covers
lower-priority load only. Phoenix doesn't use adaptive partitioning, so a runaway thread at the same
or higher priority could still starve it. CPU budgets would be the next step. `phoenix-be -P prio`
runs the back end SCHED_FIFO with its memory locked (`mlockall`), and `FIFO=1 scripts/trace.sh`
measures recovery in that mode. The security policy grants the set-up type `phx_be_t` the
`priority:1-63` and `mem_lock` abilities for this, and the typed run passed: 20 kills, 3.12 to
4.13 ms kill → serving, every back end at SCHED_FIFO 20 with memory locked
(`docs/results/trace-20261205-101528.log`).

## 2. Fault model

| fault | how it is detected | reaction | measured result (QEMU) |
|---|---|---|---|
| back end killed (SIGKILL at 7 exact points in the RX and TX paths, and at random points) | QPLMS sees the process die | restart at once, no controller reset, resume from shared memory | 0 lost / 0 dup / 0 corrupt over 1173 kills at the 7 points (`crashpoints-20261204-094252.log`, `-094400.log`) and 836 at random points (`-102715.log`), at the tested rates; one earlier overload run (703 kills, RX FIFO overflowing at 250 frames/s) counted 1 frame lost after a flushed FIFO, reported, not silent |
| back end hangs (RX or TX side stuck) | progress-only heartbeat stops; QPLMS misses 2 × 100 ms | SIGKILL, then the same restart | 0 lost / 0 dup |
| controller wedged (TX never completes) | 1 s hardware-wait budget runs out, twice | restart, then controller reset, then alarm (QPLMS FAULT) | one wedge: 0 TX lost; permanent wedge: alarm after 3 resets, RX keeps flowing |
| poison frame (crashes every back end that handles it) | crash-loop guard: back ends keep dying in the same direction with no progress past a snapshot (`-p`, default 3) | drop that one frame, log it | the frames before and after it delivered |
| front end crashes | QPLMS / supervisor | restart; shared memory, queued frames and mailbox IDs kept | RX 0 lost / 0 dup, TX 0 lost / 1 dup; every client sees one error and must reopen |

**Not covered:** bus-off and error-passive handling on a real bus (implemented, tested only with a fake fault source); a back end that keeps beating while doing the
wrong thing (the heartbeat proves progress, not correctness); exactly-once RX off x86; frames sent on
the bus while the controller is being reset (the reset rung accepts that loss, and E2E flags it);
faults in QPLMS, procnto or the hypervisor; real-silicon timing. The full list of limits is in
[DESIGN.md › Not claimed](DESIGN.md#not-claimed).

## 3. Measured recovery times

From fault to serving again, on the QEMU VM. These are the largest values **seen** in the runs
listed, not proven bounds and not a worst-case execution time analysis:

| fault | detection | reaction | total | source |
|---|---|---|---|---|
| crash | QPLMS death notice (inside the total) | restart + recovery | our back end's kill → serving on this VM: **median 2.78–6.75 ms per run, 95th percentile up to 11.78 ms, worst 22.85 ms**, 280 kills at 500 frames/s; **up to 42.71 ms** (median 11.52) at 100 frames/s with idle CPUs; kernel timestamps on QEMU | `docs/results/trace-20261204-150625.log`, `trace-20261204-152739.log`, `trace-20261205-052206.log`, `trace-20261205-060141.log`, `trace-20261205-101528.log`, `trace-20261205-145346.log`, `trace-20261205-150712.log`, `trace-20261205-152505.log` |
| crash, with a [hot standby](DESIGN.md#hot-standby-taking-over-without-a-new-process) | QPLMS not involved: the kernel hands over the serving lock | takeover + recovery | **0.92–8.45 ms median, up to 27.95 ms max** kill → serving in 13 runs of 40 kills (harness timestamps; 2.64–8.45 ms on the final layout); plain restart in the same runs: 10.46–17.42 ms median, up to 31.52 ms max | `docs/results/standby-20261205-*.log` (DESIGN › Hot standby) |
| hang | 214–225 ms | 1.6–1.9 ms | **214.6–226.4 ms** | `docs/results/hang-20261204-153128.log` |
| one wedge | 2 × (1 s budget + about 0.2 s) | restarts + 1 controller reset | **TX out up to 2.46 s**, RX unaffected | `docs/results/wedge-20261204-162931.log` |

These are emulated-CPU numbers on a shared host, not a hardware latency claim. The hang time is set
by QPLMS's monitor interval (100 ms is its documented minimum), not by Phoenix.

## 4. How these numbers would feed a timing budget (illustration only)

Phoenix has no assumed ASIL and is not developed as a Safety Element out of Context; the following
only shows how its numbers would be used. ISO 26262 asks that a fault be detected (fault detection time interval, FDTI) and reacted to (fault
reaction time interval, FRTI) within the fault tolerant time interval (FTTI) of the safety goal it
could violate: **FDTI + FRTI ≤ FTTI**. The FTTI comes from the vehicle-level hazard analysis, not
from the driver.

> **Illustration only, numbers made up:** suppose a function that reads a CAN signal has an FTTI
> of 500 ms, and the application's own E2E timeout needs 100 ms to notice missing messages.
> - Crash: worst seen 42.7 ms (kernel timestamps; idle CPUs at 100 frames/s), 13.7 ms at 500
>   frames/s. Fits easily, and frames are delivered late rather than lost. A hot
>   standby shortens the typical case; a shorter worst case is not claimed.
> - Hang: about 226 ms worst seen. Fits, with about 170 ms left for the rest of the chain.
> - Wedge: up to 2.46 s of TX outage. **Does not fit.** It would need a shorter hardware-wait budget
>   and resetting on the first stall (`phoenix-be -e 1`), which we have not tested; or the
>   application treats a TX outage past its deadline as a fault and goes to its safe state.
>
> A function with an FTTI under about 250 ms could not rely on hang detection through QPLMS
> heartbeats alone, because detection alone takes 2 × 100 ms.

Phoenix makes the crash case short and lossless. It does not remove the need for the application
to have its own deadline monitoring and safe state.

## 5. What a real safety case would still need

- a safety-certified OS build and toolchain, and a development process to match;
- tests on real controllers and a real bus, with timing measured there;
- a shared-memory fuzzer, plus a review of every field one side reads from the other;
- evidence for the heartbeat monitor's diagnostic coverage (which stuck states it can and can't see);
- CPU budgets (adaptive partitioning) for temporal isolation;
- bus-off and error-state handling tested on a real bus (today only against a fake fault source);
- an assumed ASIL, and a hazard analysis that sets the FTTIs and the thresholds (stall budget, reset counts), which
  today are untuned defaults.
