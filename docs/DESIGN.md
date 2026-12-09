# Phoenix CAN: design

Status: 2026-12-05 (front-end crash points, hot standby, AI mutation testing and the boot image added on 2026-12-05; the rest on 2026-12-04). Tested only on QEMU 8.2.2's
`ctucan_pci` model. Words in **bold** are the guarantee we test, nothing more.

## The problem

A conventional QNX CAN driver is one process: resource manager plus hardware code.
A supervisor (QPLMS, HAM or our own) can restart it after a crash, but in that one-process design the restart is visible:

- every client's file descriptor dies (`EBADF`), so every client needs reconnect code. QNX's HAM
  client recovery library (`ha_attach`, `ha_open`, `ha_ReConnectAttach`, documented up to QNX 7.1)
  is that code: each client registers a handler that reopens the connection and rebuilds its own
  state. Which frames were in the dead driver's FIFO or in flight is not visible to the client;
- the new instance resets the controller, which throws away frames waiting in the RX FIFO;
- a frame being sent at the moment of the crash is either lost or sent twice when the
  client retries, and the client can't tell which.

## The split

![Phoenix CAN architecture](architecture.svg)

```
 clients (canctl, apps)
     |  open/devctl on /dev/canN/rx0, /dev/canN/tx0  (standard <sys/can_dcmd.h> devctls)
 +---v-----------------+
 | phoenix-fe          |  stable: owns client sessions, never touches hardware
 +---------------------+
     |  shared memory /phoenix-canN (FE part) + .sync (semaphores) + .be (BE part)
 +---v-----------------+
 | phoenix-be          |  small, crash-prone: maps the CTU core, IRQ, moves frames
 +---------------------+
     ^ restarted by QNX QPLMS (default; also its heartbeat watchdog), HAM, or phoenix-sup
```

- **Front end (`phoenix-fe`)**: a resource manager at `/dev/canN/rx0` and `/dev/canN/tx0`
  answering the standard CAN devctls (READ/WRITE_CANMSG_EXT, RX_FRAME_RAW_(NO)BLOCK,
  TX_FRAME_RAW, GET/SET_MID, GET_INFO, GET_STATS, ERROR). Stock `canctl` is the
  compatibility test. Like the dev-can-* drivers it has one shared receive queue per
  mailbox: every frame goes to exactly one reader. Clients never see the back end die.
  Its own state (that queue, the mailbox IDs) is in shared memory too, so it can be
  restarted as well; its clients then see one error and reopen (see
  [Front-end restart](#front-end-restart)).
- **Back end (`phoenix-be`)**: maps one CTU core, waits on its interrupt, copies RX
  frames into the RX ring and sends frames from the TX ring. It holds no state that is
  not in shared memory or in the controller itself.
- **Supervisor**: anything that restarts the back end. The default is QNX 8.0's QPLMS
  (Process Launch and Monitor Service, `config/phoenix.plms`), which also runs the heartbeat
  watchdog ([Hang recovery](#hang-recovery-the-qplms-heartbeat)) and starts each process under
  its security type. HAM (deprecated in QNX 8.0) and `phoenix-sup` (waitpid + respawn) also work.
  The back end does its own recovery at start, so the supervisor needs no special logic.

## Shared memory

Three objects per unit (layout version 10), created by the front end (`phoenix-fe -c`) and reused
when a front end restarts (plain `phoenix-fe`):

| Object | Holds | Front end maps it | Back end maps it |
|---|---|---|---|
| `/phoenix-canN` | header, everything the front end writes: TX ring, client queue, `rx_tail`, mailbox IDs, `alarm_clear_req` | read-write | **read-only** |
| `/phoenix-canN.sync` | the two semaphores (`rx_sem`, `tx_sem`); both sides must write them | read-write | read-write |
| `/phoenix-canN.be` | everything the back end writes: RX ring, `rx_head`, `tx_done`, journals, staging, counters, `be_lock`, alarm | **read-only** | read-write |

Each process maps the three next to each other (one `PROT_NONE` reservation, then each object over
its slice with `MAP_FIXED`), so the code still sees one struct. The read-only side is opened
`O_RDONLY`, so that process cannot make its mapping writable again with `mprotect`. So a back end
gone bad cannot write the client queue or the TX ring, and the front end cannot write the back end's
state; a stray write traps instead of corrupting the other half. Tools (`phoenix-harness`,
`phoenix-fuzz`) map all three read-only; `phoenix-be -C` only reads them with `pread`. Until 2026-12-05 this was one object that
both sides mapped read-write; a reviewer pointed out that this made the "untrusted input" argument
only half true, so it was split.

What the front end reads from the back-end part is still treated as untrusted: an `rx_head` more
than one ring ahead of `rx_tail`, or an RX slot whose sequence number is not the expected one, is
refused (nothing is consumed), counted in `fe_ring_errors` (in `phoenix-stat`'s HEALTH line; it counts RX passes, about one per 20 ms, for as long as the bad value stands) and
logged once per back-end generation; TX keeps working. A frame length above 64 is clamped on the way
to the client. `scripts/corrupt.sh` writes such values with `tools/phoenix-scribble.c` and checks
the front end stays up.

The one value the front end used to write in the back end's state, "an operator cleared the alarm",
is now a request counter in its own part (`alarm_clear_req`, +1 per clear); the back end acts on it
and stores the value it acted on (`alarm_clear_done`). No clear is lost or acted on twice. One narrow race is left [I: from review, not seen]: if the
back end clears an old alarm and raises a new one between the operator's read of `alarm=1` and the
increment, the new alarm is cleared by the request meant for the old one.

`ph_shm_attach`: no objects, or a front-end part of size 0 (a create that died halfway), is created
fresh (the front-end part is made last, so a back end that finds it finds the other two); objects of
another layout version or size are **refused**, not wiped ("run phoenix-fe -c"), so a wrong binary
can never destroy queued frames. All indices are 64-bit, only increase,
and are published with C11 release/acquire atomics. Each ring has exactly one producer
and one consumer.

| Field | Writer | Meaning |
|---|---|---|
| `generation` | back end | +1 at every back-end start |
| `be_pid`, `be_start_ns` | back end | who is serving, since when |
| RX ring `head` / `tail` | back end / front end | frames in, frames taken |
| TX ring `head` / `done` | front end / back end | frames queued, frames finished |
| TX journal `{seq, buf}` | back end | which frame sits in which TX buffer |
| RX staging `{start_ptr, nwords, words[]}` | back end | frame being read from the FIFO |
| counters | both | sent, received, overruns, recovered, lost |
| `fe_generation`, `fe_pid` | front end | +1 at every front-end start; who is serving |
| client queue `q_head` / `q_tail` / `q[4096]` | front end | frames waiting for a client, each tagged with its RX-ring seq |
| `mbox_mid[2]` | front end | SET/GET_MID per mailbox |

Wake-ups use two process-shared semaphores (`rx_sem`, `tx_sem`) in the `.sync` object. Every timed
wait uses `CLOCK_MONOTONIC` (`sem_timedwait_monotonic`, `pthread_mutex_timedlock_monotonic`), so
setting the wall clock cannot stretch or cut a wait.

**Why shared memory between the halves, not QNX message passing.** Message passing is what clients
use to reach `phoenix-fe`, and it is the right tool there. Between the two halves it would be the
wrong one, for three reasons. (1) The state has to outlive the back end: a message in flight to a
process that dies is gone, while a shared object keeps the RX ring, the TX journal and the FIFO
staging words for the next back end to read. (2) A back end blocked in `MsgSend` to a stalled
front end would stop draining the controller; with a ring it only waits when the ring is full, and
it keeps its heartbeat going while it waits (see `publish`, tested by `scripts/fe-stall.sh`).
(3) The exactly-once arguments are about single stores to known addresses (a commit index, a
journal word); with messages, "was it received before the crash?" comes back as the same question
one level up. The cost is that each side must treat the object as untrusted input
([SAFETY.md](SAFETY.md#1-freedom-from-interference-between-the-front-end-and-the-back-end)).

**Back-pressure is not a hang.** When the front end stops reading (a stalled or stopped
`phoenix-fe`), the RX ring fills and the back end waits in `publish`. Before 2026-12-05 it did not
beat while waiting, so a front-end stall longer than ring-fill time plus 200 ms would have made
QPLMS kill a healthy back end. Now it beats in that loop (still only while the TX thread moves).
`scripts/fe-stall.sh` stops the front end with `SIGSTOP` under traffic and checks that the back end
is not restarted.

## Recovery without resetting the controller

A restarted back end **does not reset the core** if it is already enabled. The hardware
kept running while no process existed: the RX FIFO kept filling, and the TX buffer kept
its state. The new back end reads that state instead of destroying it.

**TX (exactly once).** One frame is in flight at a time. The back end:

1. takes TX ring entry `seq = done`;
2. picks a TX buffer, moves it to EMPTY;
3. writes the frame into the buffer;
4. writes the journal `{seq, buf}` (release);
5. writes TX_COMMAND = ready;
6. when TX_STATUS for `buf` says TOK, sets `done = seq + 1`.

At start (in the TX thread, so a TX frame still waiting for the bus never holds up RX service), if `journal.seq == done` (a frame was in flight):

| buffer state | meaning | action |
|---|---|---|
| TOK | sent, not yet recorded | `done = seq + 1` (no resend) |
| EMPTY | crash before step 5 | send it again (it never left) |
| READY / TRANSMITTING | still going | wait for TOK, then as above |
| ERROR / ABORTED | bus refused it | count an error, send again |

So **a frame queued in the TX ring is sent exactly once, whatever instant the back end is
killed**. The remaining risk is the controller itself, not the process.

**RX.** Each word read from RX_DATA leaves the FIFO for good. The back end stores each
word in the staging area right after reading it, and publishes the frame to the RX ring
only when it is complete. At start it compares the controller's RX read pointer with the
staging record:

- pointer moved by exactly `nwords`: the staged words are the whole truth; finish reading
  the frame and publish it;
- pointer moved by `nwords + 1`: on x86 the last word is already in staging (see below), so
  finish the frame and publish it. On other CPUs this means the kill landed between a FIFO
  read and its store; that frame is counted as **lost**, the rest of it is skipped, and the
  FIFO is back on a frame boundary.

**One instruction for read + store (x86).** The first stress run showed that the "few
instructions" window is not rare on a VM: 46 frames lost over 40 kills. Under KVM a guest
MMIO read traps to the host, and a pending kill is delivered as soon as the guest resumes,
which is right after the read and before the store. The fix: pop each word with a single
`MOVS` instruction, which reads RX_DATA and writes the staging word in shared memory as one
instruction. Signals and interrupts are taken only between instructions, so a word that left
the FIFO is always in shared memory. The staging page is touched with a locked add of 0 at
start, so the `MOVS` can't page-fault after its MMIO read. Same stress run after the fix:
0 lost, the cut frames resumed.

So, on x86, **every frame that reached the RX FIFO is delivered exactly once, whatever
instant the back end is killed**. On CPUs without a memory-to-memory move (Arm), a frame
whose read is cut between a load and its store is counted, never silently dropped or
duplicated (see [RX exactly once on other CPUs](#rx-exactly-once-on-other-cpus)). Frames that arrive while no back end runs wait in the
FIFO (8 KiB: about 100 FD-64 frames or 500 classic-8 frames). If the restart takes longer
than the FIFO lasts, the controller's overrun flag is counted as `hw_receive_overflows`.

### RX exactly once on other CPUs

The `MOVS` trick is **x86 only**. The build also targets aarch64le (`make ARCH=aarch64le`, [AARCH64.md](AARCH64.md)); there RX is at most once across a kill in one window (counted, never duplicated). Tags: [V] checked, [I]
our inference, [?] not checked.

- [I] Arm (AArch64) has no instruction that reads one memory location and writes another as a
  single step the way `MOVS` does: a load and a store are two instructions, and a kill can land
  between them. Armv8.8's `CPY*` memory-copy instructions can be interrupted part way by
  design [?: and whether they may touch Device memory at all], so they don't close the window.
- [V] The window can't be closed in software on the back end's side: `SIGKILL` can't be
  blocked or deferred, and that is exactly the crash the tests use.
- [I] So on Arm with a destructive-read FIFO like CTU's, the honest result is what the code's
  generic path already does: when the read pointer moved by `nwords + 1`, the frame is
  **counted as lost** (`c_rx_lost`), the rest of it is skipped, and the FIFO is back on a frame
  boundary. Never a silent loss and never a duplicate, but not exactly once.
- [I] Exactly once on Arm needs help from the hardware, one of:
  1. a controller whose RX read does **not** pop the frame, with a separate "advance" write
     (Microchip MCP2518FD's UINC works this way [?: confirm on the datasheet]). Then the risk
     turns into a duplicate, which a "published" flag in shared memory removes; the full design
     is in [MCP2518FD.md](MCP2518FD.md), not built;
  2. a controller that moves received frames into memory by DMA, so no CPU read can be cut;
  3. a controller that lets software read the FIFO head and then move the read pointer.
- [?] We have not checked whether the CTU CAN FD core has any of these modes on real silicon.
  QEMU's model pops on each RX_DATA read [V].

## Poison frames: the crash-loop guard

A "poison frame" is a frame that crashes the back end every time it handles it (think of a
parser bug one ID triggers). Because a new back end resumes the frame it was handling, a
poison frame makes every new back end crash at the same spot: a crash loop, and every frame
behind it is stuck. Keeping state is what makes Phoenix lose nothing, and also what makes a
crash loop possible, so it needs a guard.

**What the guard does** (`loop_guard()` in `src/phoenix_be.c`, option `-p n`, default 3,
`-p 0` turns it off). Every back end that starts a recovery:

1. takes a small snapshot in shared memory of where each direction stood: RX read pointer,
   `rx_head`, staging state; TX `tx_done`; plus the generation that took it (`snap_gen`);
2. at the next restart, checks for each direction (RX and TX separately) whether the dead back
   end **started handling a frame in that direction** (a "touch generation" each path stamps
   before it touches a frame) and still made **no progress** past the snapshot;
3. counts such restarts in a row per direction; at `n` in a row it **drops that one frame**:
   - RX: discards the rest of the cut frame through the same staging area as a normal read,
     with a "drop" flag set, so a back end killed in the middle of a drop is resumed by the
     next one and the drop finishes (tested: killed after every discarded word). If the frame
     boundary is unknown it flushes the FIFO instead. Counts `c_rx_lost` and `c_poison_rx`
     (or `c_poison_flush`);
   - TX: if the buffer already shows TOK the frame went out, so it is marked done and nothing
     is dropped; otherwise aborts the TX buffer, clears the journal, moves `tx_done` past the
     frame, counts `c_poison_tx`. The client's write already returned, so the loss shows only
     in the counter.

"No progress" is measured against the generation that took the snapshot, not "the previous
generation", so back ends that fail before they get that far (for example a failed start)
are not mistaken for the culprit. Until a back end has reset the controller for this shared memory (a `core_init` flag in it;
new shared memory from `phoenix-fe -c` starts at 0), the back end always resets it, because a
controller left enabled by an earlier run holds frames that no snapshot describes. A flag, not
"generation 1", so a first start that fails early does not skip the reset. Before it drops a
frame the guard takes a fresh snapshot, so a back end killed while dropping is not counted
against the other direction. The shared-memory layout is version 8
(`PH_VERSION`, `include/phoenix_shm.h`); an old segment is refused.

Per direction, because a TX poison loop must be caught while RX traffic keeps flowing; the
touch generation, because a crash during recovery must not count against an innocent
direction. If both directions are stuck, the guard drops one frame at a time, alternating.

**Test** (`scripts/poison.sh`, 2026-12-04) [V]. The test hook `PHOENIX_POISON_ID=0x666` (an
environment variable, like `PHOENIX_CRASH`; unset in normal use) makes the back end segfault on
any frame with that ID, RX or TX:

| case | result |
|---|---|
| RX: peer sends f1..f5, poison, f6..f10; guard `-p 3` | f1..f10 delivered, poison dropped after 4 crashes |
| TX: unit sends t1..t5, poison, t6..t10 while the peer sends r1..r10 to it | peer got t1..t10, unit got r1..r10, poison dropped after 4 crashes |
| drop killed: RX case, poison hits mid-read (`PHOENIX_POISON_WHERE=read`) and the back end is also killed after every word it discards (`PHOENIX_CRASH=rx_drop_mid:1`) | f1..f10 delivered, exactly one frame dropped |
| control: RX case with `-p 0` | 31 restarts (phoenix-sup capped at 30), only f1..f5 delivered |

Every case also checks that exactly one frame was dropped, and the drop-killed case checks
that a drop really was killed and resumed. The regression tests (crash points, kill -9
comparison, front-end crash, stock `canctl`, fuzz) print the guard counters and must show
0 drops (a normal kill always makes progress). `crashpoints.sh`, `fe-crash.sh`, `fuzz.sh`,
`poison.sh` and `phoenix-demo.sh` end with a `RESULT` verdict and a nonzero exit code on
failure; `compare.sh` and `canctl-test.sh` print their results for a person to read.

**Limits.** [I] The guard handles a frame that crashes the back end. It does not handle a
**bad controller state** that crashes every new back end with no frame involved; that needs
a "reset the core after N fast restarts" policy, not built. A frame that crashes the back
end only some of the time is not dropped unless it fails `n` times in a row. False
positives are possible when a direction is stuck for a reason that is not the frame and the
back end is killed from outside `n` times in a row at that moment: RX, if the front end stops
draining and the RX ring fills; TX, if a frame waits for an ACK that never comes (no other node
on the bus). Then one good frame is dropped (counted; a TX frame already sent, TOK, is never
dropped). We have not seen it in tests. Dropping is a
choice: one known-bad frame is lost (counted) so that the bus keeps working.

## Front-end restart

The front end is small and never touches hardware, but it can still crash. A restarted
front end (restarted by QPLMS, `phoenix-sup -- phoenix-fe -uN` or HAM) reuses the shared memory:

- RX ring to client queue: the pump writes the slot (seq + frame), publishes `q_head`, then
  advances the RX ring's `rx_tail`. At start, if the last queued frame's seq + 1 is past
  `rx_tail`, the front end died between those two stores, and `rx_tail` is moved on, so the
  frame is not queued twice.
- client queue to client: reply first, then advance `q_tail`. If the reply fails (the client
  is gone) the frame stays queued for the next reader.

**Frames queued for clients, and frames that arrive while no front end runs, survive a
front-end crash; so do the mailbox IDs.** What it cannot hide: QNX has no transparent
reconnect from a client to a new resource manager, so every open fd breaks (one error per
client per crash) and clients must reopen, as with any restarted driver. A crash between a
reply and its commit can hand one RX frame out twice, and a TX write whose reply was lost
is retried by the client and can be sent twice.

Measured (`scripts/fe-crash.sh`, classic 8 B, 1000/s, 10000 each way, 20 front-end kills every
400 ms, both processes under `phoenix-sup`): RX 0 lost / 0 duplicated, TX 0 lost / 1
duplicated, 20 + 20 client errors, 0 back-end restarts. `scripts/canctl-test.sh` with stock
`canctl`: 3 frames queued with no reader, front end killed, a 4th frame sent while it was
down, front end restarted: all 4 read back in order, then an empty read; GET_MID kept.

**Front-end crash points** (`scripts/fe-crashpoints.sh`, added 2026-12-05). Random kills almost never
land between two adjacent stores, and AI-written mutants that swapped such stores survived every
random-kill test ([ai/README.md](../ai/README.md)). So the front end, like the back end, has exact
crash points, compiled in only with the fault hooks: `PHOENIX_FE_CRASH=<point>:<n>` makes it SIGKILL
itself on every n-th pass through that window while traffic flows both ways and `phoenix-sup`
restarts it; the back end is never touched. CAN FD 64 B, 1000/s, 6000 each way, crash every 301 passes
(`docs/results/fe-crashpoints-20261205-085303.log`):

| point | window | deaths | RX | TX |
|---|---|---|---|---|
| `fe_rx_after_queue` | frame copied to the client queue, ring slot not yet released | 19 | 6000/6000, 0 lost, 0 repeated | 0 lost, 0 repeated |
| `fe_rx_after_reply` | frame replied to a client, queue not yet advanced | 19 | 6000/6000, 0 lost, 19 repeated (1 per death) | 0 lost, 0 repeated |

The 19 repeats are the designed trade: reply first, commit second, so a crash can repeat a frame
but never lose one; the receiver's E2E check flags each (`repeated=19`).

## Message IDs

`CAN_MSG.mid` carries the plain ID (11-bit, or 29-bit with `ext.is_extended_mid`). The QNX
docs describe the bits 18–28 form only for the mailbox message ID (GET/SET_MID, `canctl -m`).
That reading is ours, checked with stock `canctl` against Phoenix, not against a QNX driver on
real hardware [I]. SET_MID is stored per mailbox and returned by GET_MID, but not used as an
acceptance filter: the single RX mailbox receives every ID.

## The comparison we measure

Same load, same kill schedule (`kill -9` on the hardware process), four set-ups:

1. **none**: a conventional single-process driver, no supervisor;
2. **restart**: the same conventional driver restarted at once by QPLMS, HAM or `phoenix-sup`:
   clients reconnect, the core is reset;
3. **noreset**: the same one-process driver restarted at once, but it does **not** reset an
   enabled core (`ctucan-mono -n`); see [A fairer baseline](#a-fairer-baseline-no-reset-e2e-and-on-time-views);
4. **phoenix**: front end + back end + supervisor.

Reported per set-up: frames lost, frames duplicated, clients that saw an error, and the
longest gap in service around a kill.

## Results (QEMU 8.2.2 VM, `scripts/compare.sh`, 2026-12-04)

kill -9 on the hardware process; each frame carries a per-run ID, its sequence number and a
payload checked byte by byte; raw logs in `docs/results/`. "Restart" is the same driver code
in one process (`ctucan-mono`), respawned at once: by QNX QPLMS (`SUP=plms`), by the real QNX HAM (`SUP=ham`, HAM from the
SDP, a CONDDEATH condition with a restart action attached by `phoenix-ham`) or by `phoenix-sup`.
In "phoenix" the same supervisor restarts only `phoenix-be`.

Scope: every set-up here is our own code. QPLMS, HAM and `phoenix-sup` are only the restarter, and
the baseline loses about the same frames under each of them, so the losses belong to the one-process
driver design, not to the restarter. These runs do not measure or rate QNX software.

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

QPLMS rows (`SUP=plms`, the default; `config/mono.plms` / `config/phoenix.plms`):
`compare-20261204-152836.log` and `compare-20261204-153711.log`. With kills 300 ms apart the
8 s of traffic ends after 33–34 of the 40 scheduled kills, in every supervisor. The 300 ms HAM
and phoenix-sup rows are `compare-20261204-122509.log` and `compare-20261204-102013.log`; the
150 ms rows are `094553`/`094722`, the classic rows `094516`/`094644`. The "none" rows come
from the HAM runs (the other runs' none rows differ by under 1%).

Phoenix back-end restart to serving: 2.7–3.2 ms in these runs (1.6–6.2 ms across all later
runs, 129-kill rerun min/median/max 1.89/2.54/5.19 ms), no core reset, FIFO contents
delivered. Every kill in "restart" costs each client an error and a reconnect, and the core
reset throws away the FIFO. The longest client-visible gap around a kill was about 8–11 ms in
every set-up that recovers (that is the restart time of a process on this VM), except one TX
gap of 108 ms in the phoenix-sup FD run, with no loss; the same run under HAM had 0.7 ms. Not
investigated; it did not repeat in the other runs [?].

Run-to-run variance: the baseline's losses change between runs of the same command (FD/HAM:
300 ms apart: 629/38, 616/35 and 644/32 in `102358`, `121159` and `122509`; FD/phoenix-sup, 150 ms apart:
654/122 and 565/54 in `094553` and `092011`); Phoenix lost 0 in every comparison run reported here. The
baseline resets the core on every start (`tools/ctucan-mono.c`, `reset_always = 1`), which is
what a conventional driver does and why its FIFO contents are lost.

Raw logs that are not results: `compare-20261204-091506.log` is an early run from before the
one-MOVS RX fix and with a harness bug that voided its TX column (TX lost 29898 in **both**
modes); its RX column (Phoenix lost 45 over 40 kills) is the "before" number for that fix; `compare-20261204-101834.log` is the no-kill latency
run (`-k 0`), so nothing is lost in any set-up.

## A fairer baseline: no reset, E2E and on-time views

A reviewer's fair point: the "restart" baseline resets the core on every start, and that reset is
what throws away the FIFO. So is Phoenix only beating a reset? To check, `compare.sh` now runs a
fourth set-up, **noreset**: the same one-process driver (`ctucan-mono -n`, QPLMS component
`mono-nr` in `config/mono.plms`) that keeps an enabled core as it is and reads on from whatever
the FIFO holds. What it does not have is Phoenix's saved state (that died with the process's
private memory) or Phoenix's split (so clients still lose their file descriptors).

The harness now also reports two receiver-side views next to the exact frame counts:

- **E2E** (`E2E ... faults faults_per_kill`): the check an AUTOSAR-E2E-style receiver would run on
  the arrival order. Each frame's sequence number is a counter: +1 is OK, a jump of up to 2 is
  "OK, some lost", a bigger jump is WRONG_SEQUENCE, 0 or backwards is REPEATED, and a frame whose
  bytes fail the check or whose ID nobody sent counts as an integrity failure. Faults =
  wrong sequence + repeated + integrity failures. This is modelled on the E2E counter check; it
  is not an AUTOSAR implementation. `-E` sets the allowed jump.
- **ONTIME** (`-D ms`, default 10 ms): the share of all frames sent that reached the receiver
  within the deadline. A lost frame counts as never on time.
- `RESULT` lines gained `unknown=` (frames with an ID nobody sent), and every script that checks
  Phoenix is exact now also requires `unknown=0`.

| run (QPLMS) | set-up | RX lost | TX lost | client errors | RX E2E faults (per kill) | RX on time ≤10 ms | RX after-kill p50 | RX normal p99 |
|---|---|---|---|---|---|---|---|---|
| FD 64 B, 2500/s, 20000 each way, 36 kills (37 on Phoenix) | restart | 651 | 36 | 36 RX / 24 TX | 36 (1.00) | 96.7% | 0.84 ms | 1.25 ms |
| | noreset | 281 | 37 | 36 RX / 24 TX | **513 (14.25)**: 499 garbage frames + 14 jumps | 98.6% | 5.20 ms | 3.87 ms |
| | **phoenix** | **0** | **0** | **0** | **0** | **100%** | 5.95 ms | 4.83 ms |
| classic 8 B, 2000/s, 10000 each way, 8 kills | restart | 90 | 3 | 8 / 8 | 8 (1.00) | 99.1% | | |
| | noreset | 3 | 2 | 8 / 8 | 4 (0.50): 4 garbage frames | 99.97% | | |
| | **phoenix** | **0** | **0** | **0** | **0** | **100%** | | |

Logs: `compare-20261204-160010.log` (FD) and `compare-20261204-160303.log` (classic). TX E2E
faults: restart 12 and 1, noreset 13 and 0, Phoenix 0 and 0.

What this shows:

1. **Not resetting is better than resetting, but not enough.** noreset keeps most of the FIFO,
   so it loses fewer frames (281 vs 651 RX in the FD run; 3 vs 90 in the classic run). But a kill
   that lands in the middle of reading a frame leaves the FIFO's read pointer inside that frame,
   and the new process, with no saved state, reads the rest of it as the start of a new frame.
   That turns into **garbage frames with IDs nobody sent** (the count is measured [V]; that this
   misaligned read is the cause is our reading of it [I]) (499 in the FD run, 4 in the classic
   run; this log predates the `unknown=` field, but `integrity_fail=499` with `corrupt=0` means
   none of them was a known frame with a bad payload) until it happens to line up again. To an E2E receiver that is worse than a loss: 14.25
   faults per kill against 1.00 for the plain restart. Phoenix avoids it because its saved
   count of words already read says exactly where the cut frame stands (see
   [Recovery without resetting](#recovery-without-resetting-the-controller)).
2. **Clients still see every crash** in both one-process set-ups (one error and a reconnect per
   kill, both ways). Only the split removes that.
3. **The latency cost is the price of not losing frames, not of Phoenix.** noreset's RX after-kill
   median (5.20 ms) and normal p99 (3.87 ms) are close to Phoenix's (5.95 / 4.83 ms), because both
   deliver the frames that waited in the FIFO during the restart. The plain restart looks fast
   only because it counts survivors: the frames that would have been late are the ones it threw
   away. The on-time view counts every frame sent, and there Phoenix is the only set-up with
   100%.
4. The classic run is kinder to noreset (an 8 B frame is 6 FIFO words against 20 for a 64 B frame,
   so a kill lands mid-frame less often). Its remaining cost there is the client errors and a few garbage frames.

Limits: one run of each, on QEMU; the on-time view uses the VM's clock (`CLOCK_MONOTONIC`) and
QEMU ignores bit timing, so the 10 ms deadline is a software-path number. The `restart` set-up
stays in every run and in the verdict (it is what a conventional driver does); `noreset` is
reported, not judged.

## Latency (`phoenix-harness`, same VM, 2026-12-04)

Per frame: RX latency is from the peer handing the frame to its CTU core to our client's read
returning; TX is from the scheduled send time to the peer reading it. (A first version timed RX
from the schedule slot too; on a busy bus the peer falls behind its schedule, which showed up
as about 3 s of fake latency in every set-up. Fixed by timestamping the real hand-off.)

| run | set-up | RX p50 / p99 | TX p50 / p99 | lost |
|---|---|---|---|---|
| no kills, 1000/s | mono (none) | 393 µs / 754 µs | 1194 µs / 2494 µs | 0 |
| no kills, 1000/s | phoenix | 391 µs / 1756 µs | 1199 µs / 3075 µs | 0 |
| 20 kills | phoenix | after a kill: p99 6.8 ms | – | 0 |
| FD 64 B busy bus, 129 kills (HAM) | restart | after a kill: p50 0.84 ms | – | 629 RX / 38 TX |
| FD 64 B busy bus, 129 kills (HAM) | phoenix | after a kill: p50 7.7 ms | normal p99 15.8 ms | 0 |

With no crashes the medians match; the tail was longer for Phoenix in this one run (raw log `docs/results/compare-20261204-101834.log`, run with `-k 0`, which is why nothing is lost in it). Not repeated, so treat the p99 gap as unexplained [?]. Around a kill the honest
reading is: **restart loses the frames that were in flight and is fast for the ones that
survive; Phoenix keeps every frame but delivers the backlog late** (it waits for the new back
end, about one process start). The 15.8 ms TX p99 on the busy bus is backlog drain near the
VM's capacity, not steady-state cost. QEMU ignores bit timing, so none of this is a real-bus
number.

## Fuzzing the front end (`scripts/fuzz.sh`, `tools/phoenix-fuzz.c`)

Random known and unknown devctl codes with random sizes and contents (including lengths larger
than the message actually sent), blocking reads cut by timers, and open/close churn, against a
front end with no supervisor (so any crash shows). Seed 20261204: 89786 devctls (EOK 21447,
ENOTTY 52530, EINVAL 10172, EAGAIN 4668, EINTR 969); front end and back end alive, no
generation change, and a 3000-frame exact-delivery run afterwards had 0 lost / 0 dup. Reviewing
the devctl path while writing the fuzzer found one real bug: the front end trusted the client's declared `nbytes` over the length of
the message it actually received; it now clamps to `msglen`.
Writing [SAFETY.md](SAFETY.md) found a second, on the other side: the front end copied an RX frame
from shared memory using the length stored there, so a back end corrupting memory could overflow a
client message. It now clamps that length to 64. Shared-memory contents are not fuzzed yet.

## Crash-point tests (`scripts/crashpoints.sh`)

A random kill -9 rarely lands in the few instructions where recovery is hard, so the back end
has test-only crash points. With `PHOENIX_CRASH=<point>:<n>` in its environment it sends
itself SIGKILL the n-th time it passes `<point>`; every restarted back end inherits the
variable and dies again n passes later. Unset, each point is one predictable branch.

| point | between | expected recovery |
|---|---|---|
| `rx_after_pop` | FIFO word read (MOVS) and `st_nwords` store | read pointer shows the word was taken; resume the frame |
| `rx_after_count` | `st_nwords` store and the next word | resume the frame |
| `rx_before_commit` | frame copied to its ring slot and `rx_head` store | publish the staged frame |
| `rx_after_commit` | `rx_head` store and `st_active = 0` | frame already published; just clear staging |
| `tx_after_fill` | TX buffer filled and journal write | no journal: send the ring's frame normally |
| `tx_after_journal` | journal write and TX_COMMAND | buffer not sent: send it again (`tx_resent`) |
| `tx_after_send` | TX_STATUS = TOK and `tx_done` store | already on the bus: mark done, no resend (`tx_recovered_tok`) |
| `rx_drop_mid` | each word discarded while the crash-loop guard drops a frame | resume the drop and finish it (used by `scripts/poison.sh`, not by this script) |

Results, 6000 frames each way at 1500/s per point (`-k 0`, no outside kills):

| point:n | crashes | lost / dup / corrupt (RX and TX) | recovery counters |
|---|---|---|---|
| rx_after_pop:401 | 89 | 0 / 0 / 0 | rx_resumed 89 |
| rx_after_count:401 | 89 | 0 / 0 / 0 | rx_resumed 89 |
| rx_before_commit:211 | 28 | 0 / 0 / 0 | rx_resumed 28 |
| rx_after_commit:211 | 28 | 0 / 0 / 0 | rx_resumed 0 |
| tx_after_fill:211 | 28 | 0 / 0 / 0 | tx_resent 0, tx_recovered_tok 0 |
| tx_after_journal:211 | 28 | 0 / 0 / 0 | tx_resent 28 |
| tx_after_send:211 | 28 | 0 / 0 / 0 | tx_recovered_tok 28 |

Recovery 2.4–4.8 ms, core_resets 0, overruns 0. Crash during recovery (a new back end dies
after 2–7 passes, often before it finishes the previous recovery), 300 frames each way at
50/s: rx_after_pop:7 257 crashes, rx_before_commit:2 299, tx_after_journal:3 149 (149
resends), tx_after_send:2 150 (150 TOK recoveries); all 0 lost, 0 dup, 0 overruns.

**Random campaign** (`scripts/campaign.sh`, seed 4242, `docs/results/crashpoints-20261204-102715.log`): 30 rounds, each a random point with a
random n in 2–401 (list in the log), 2000 frames each way at 1000/s: 836 crashes, all 0 lost /
0 dup / 0 corrupt / 0 client errors, rx_resumed 716, tx_recovered_tok 62, tx_resent 23,
recovery 2.2–4.6 ms (last recovery per round), no core resets, no overruns.

**Negative control.** `MUTANT=1` builds `phoenix-be` with `-DPH_MUTANT_NO_RECOVERY` (no
tx_recover/rx_recover; staging is just cleared). Same settings:
rx_after_pop:401 lost 687 RX (and 6 TX duplicates), rx_before_commit:211 lost 28 RX,
tx_after_send:211 sent 28 TX frames twice (and lost 123 RX). A rerun after the front-end
changes (2000 frames each way) gave rx_after_pop:401 666 RX lost and tx_after_send:211 28 TX
dup, while the real build had 0 at every point. So the harness does catch the failures
recovery exists to prevent.

**Throughput limit.** When the back end dies every frame or two, each restart (8–10 ms on this
VM, mostly process start) delivers about one frame, so traffic must stay below roughly one
frame per restart. At 250/s with a crash every 2 passes the 8 KiB RX FIFO overflowed
(overruns > 0) and frames were lost in the controller, as expected; at 50/s, none. That 250/s run is
`docs/results/crashpoints-20261204-122634.log` (RX lost 264 and 354): an expected failure, kept on
purpose; see [docs/results/README.md](results/README.md).

**Findings while building the tests.**
- [V] On QNX, `kill(getpid(), SIGKILL)` can return before the process is torn down, so the
  thread ran a little past the crash point: `tx_after_journal` fired 28 times but showed 0
  resends. `cp()` now follows the kill with `for (;;) pause();`; then 28/28 resends.
- [V] Frames left in the bus from an earlier run could be counted as delivered and hide a
  loss. The harness now uses per-run IDs (0x100|r, 0x200|r, r = run number mod 128) and a
  per-run payload nonce; other runs' frames are counted as stale (0 in all runs above).
- [?] One "RX state unclear, flushed FIFO" event (1 frame counted as rx_lost, never silent)
  in 703 crashes, at rx_before_commit:2 at 250/s while the FIFO was overflowing. Not seen
  again in the reruns above (1173 crashes: `crashpoints-20261204-094252.log`, 318, and `-094400.log`,
  855, all 0 lost); the script prints such lines in full. So the 0-lost claim covers those 1173, not
  the 703-crash overload run.

## QPLMS as the supervisor

QNX 8.0 ships QPLMS (Process Launch and Monitor Service, `plms`) for starting, restarting and
watching processes; HAM is deprecated in 8.0. `config/phoenix.plms` declares two components:

- `fe`: `phoenix-fe -u0` (not `-c`, so a restart reuses the shared memory), restart on death.
- `be`: `phoenix-be -u0 -c0`, `repair = "RESTART"`, `max_tries` = INT_MAX, `wait_time = 0`; a
  `monitor` task (heartbeat interval 100 ms, `max_miss = 2`, `start_delay = 300` ms) and a
  `stop` task with signal 9 (a hung driver will not handle SIGTERM).
- `stype` on each task: the security type each process starts under when the policy is loaded.

There is no `depend` between the two: the back end already waits up to 5 s for the front end's
shared memory, and a restart of one must not restart the other. All test scripts take
`SUP=plms` (default), `SUP=ham` or `SUP=sup` (`scripts/sup-lib.sh`), so every result can be
reproduced under any of the three.

## Hang recovery: the QPLMS heartbeat

A crash is easy to see; a hang (alive, stuck in a loop or a wait) is not. The back end connects to
QPLMS first thing at start (`fsp_plms_Connect`, so a hang during start-up is also covered) and calls
`fsp_plms_WatchdogHeartbeat` at most every 20 ms from its main loop and from inside the RX drain.
It beats **only if the TX thread has also moved** since the last beat (a frame finished, an idle
pass at least every 10 ms, or a hardware wait still inside its 1 s budget). So beats stop when the
RX side is stuck, or the TX thread is stuck. QPLMS then kills the back end (SIGKILL) after two
missed 100 ms intervals and restarts it through the same no-reset recovery as a crash. A false
trip costs one lossless restart, so the watchdog can be aggressive.

Test (`scripts/hang.sh`): `PHOENIX_HANG=<point>:<n>` makes the back end spin forever at an exact
point on every n-th pass (every restarted back end inherits it). Points: `rx_after_pop` (main
loop stuck mid-frame) and `tx_after_journal` (TX thread stuck with a frame half done), plus
`be_start` (stuck before the first beat). Results: in the battery run of 2026-12-04 15:31 UTC
(`docs/results/hang-20261204-153128.log`, CAN FD 64 B, 3000 frames each way at 250/s) every hang
was caught: 2 hangs at each mid-run point, hang → serving again 214.6–226.4 ms, of which
214–225 ms is QPLMS detecting the missed beats and 1.6–1.9 ms is the restart. Detection is
two 100 ms monitor intervals (100 ms is the documented minimum `interval`; [V]
[QPLMS `interval`](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.plms/topic/interval.html))
plus up to one poll of QPLMS's watchdog thread, which we run every 10 ms (`plms -m 10`; default
100 ms, minimum 10) plus the time since the last beat (beats at most every 20 ms); 0 lost, 0 duplicated, 0 corrupt, 0 client errors in both directions.
The start-up hang was killed and restarted 10 times in 4 s (about one try every 0.5 s: the
300 ms start delay plus two missed intervals), so a back end that can never start does not
wedge QPLMS. The outage is set by the monitor interval, not by Phoenix; a shorter interval
gives a shorter outage at the cost of more beats.
Negative control (`SUP=sup`, restart on death only; `docs/results/hang-20261204-143311.log`):
the hang happened and was never recovered (hangs 1, starts 1), so the traffic stopped.

## Hot standby: taking over without a new process

A restart on this QNX 8.0 QEMU target takes about 10 to 15 ms from the kill until the new back end
starts. That time covers the old process ending plus spawning and loading a new one, on this VM;
a plain shell loop as the supervisor gives the same 9 to 15 ms median (2026-12-05, LOGBOOK). Phoenix
can skip that step, because its state lives outside the process: a second back end can wait,
already set up, and take over.

How it works (`be_acquire` in `src/phoenix_be.c`, `be_lock` in `include/phoenix_shm.h`):

- `/phoenix-can0.be` holds `be_lock`, a **robust, process-shared** pthread mutex. The serving back end
  holds it for its whole life. Every back end takes it before it touches shared state or the
  controller (it may only read the core's ID register before that), so two back ends can never
  serve at once, whoever starts them.
- A second back end ("standby") does everything that needs no shared state first: it attaches the
  PCI device, maps the registers and creates its TX thread (blocked until it serves). Then it
  blocks in `pthread_mutex_timedlock` with a 20 ms timeout, and beats the QPLMS watchdog after each
  timeout, so a waiting standby is watched like a serving one.
- When the serving back end dies, the kernel hands the lock to the waiting one with `EOWNERDEAD`.
  It calls `pthread_mutex_consistent`, and then runs the normal start-up from the generation bump
  on: recovery from shared memory and the controller (the same code as after a restart), IRQ
  attach, privilege drop, serve. QPLMS restarts the dead one, which becomes the new standby.
- `config/phoenix-standby.plms` runs two identical components, `be` and `be2`, as a QPLMS module
  `standby`. Without it nothing changes: a single back end finds the lock free (or its last holder
  dead) and starts as before.

The standby log line `took over: ...` times each phase. Recovery takes about 0.07 ms and the IRQ
attach about 0.05 ms; occasionally one of them takes 2 to 7 ms while the dead process is still
being cleaned up. Doing the device attach and the thread creation before waiting mattered:
done after the takeover, they took 0.4 to 19 ms because they compete with that clean-up.

Result (`scripts/standby.sh`, same traffic and kill times as the closed-loop test: setpoints every
10 ms both ways, 40 SIGKILLs of the serving back end, 900 ms apart; seven runs on 2026-12-05, all
in `docs/results/`: `standby-20261205-051847.log`, `-052712.log` (inside a full battery),
`-093724.log` (inside the battery on the final code), then `-094342.log`, `-094520.log`,
`-094701.log` and `-101656.log`, run on their own after it):

| run (date-time) | kill → serving, median / max | kill → next frame (outage) rx, median / max | tx, median / max | frames |
|---|---|---|---|---|
| plain restart (`phoenix.plms`), 05:18 | 12.02 / 19.33 ms | 12.15 / 19.53 ms | 12.14 / 19.52 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby (`phoenix-standby.plms`), 05:18 | **4.42** / 23.26 ms | 9.62 / 23.52 ms | **5.55** / 23.08 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 39 of 40 kills taken over |
| plain restart, 05:27 (battery) | 15.09 / 23.67 ms | 15.23 / 23.93 ms | 15.33 / 23.87 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 05:27 (battery) | **0.92** / 11.14 ms | 9.96 / 13.71 ms | **1.19** / 10.83 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 40 of 40 kills taken over |
| plain restart, 09:37 (battery) | 10.46 / 27.73 ms | 10.50 / 28.22 ms | 10.46 / 27.98 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 09:37 (battery) | **5.39** / 27.95 ms | 10.38 / 28.07 ms | **5.78** / 28.09 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 40 of 40 kills taken over; 1.9 times faster: missed the test's old "under half" check (see below) |
| plain restart, 09:43 | 16.05 / 31.52 ms | 16.20 / 31.85 ms | 15.89 / 31.74 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 09:43 | **1.65** / 16.30 ms | 9.43 / 16.47 ms | **7.58** / 19.09 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 40 of 40 kills taken over |
| plain restart, 09:45 | 15.67 / 19.70 ms | 15.89 / 19.96 ms | 14.79 / 19.86 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 09:45 | **4.57** / 16.76 ms | 10.12 / 16.94 ms | **6.27** / 16.68 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 40 of 40 kills taken over |
| plain restart, 09:47 | 11.87 / 16.40 ms | 12.06 / 16.53 ms | 12.03 / 16.58 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 09:47 | **1.00** / 10.49 ms | 9.50 / 15.62 ms | **1.16** / 12.81 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 39 of 40 kills taken over |
| plain restart, 10:16 | 17.42 / 22.99 ms | 17.72 / 23.27 ms | 17.26 / 23.20 ms | 3900 of 3900 each way, 0 lost / dup / corrupt |
| hot standby, 10:16 | **2.23** / 16.75 ms | 9.78 / 17.93 ms | **6.76** / 17.37 ms | 3900 of 3900 each way, 0 lost / dup / corrupt; 40 of 40 kills taken over |

Six more runs came on the final shared-memory layout (v9, commits 1704d1a and 00d3174); the first three
ran on their own, the last three inside full batteries (`standby-20261205-143851.log`, `-144703.log`, `-144955.log`,
`-145935.log`, `-151305.log`, `-153055.log`):
| run | standby kill → serving, median / max | plain restart, median / max | takeovers | note |
|---|---|---|---|---|
| 14:38 | 5.08 / 26.58 ms | 16.23 / 24.77 ms | 35 of 40 | FAIL: 5 kills found the serving lock failing with EINVAL; fell back to plain restarts |
| 14:47 | 2.64 / 25.89 ms | 12.88 / 15.96 ms | 34 of 40 | FAIL: same; the back end now retries the lock (1 ms × 50) |
| 14:49 | 5.70 / 21.06 ms | 16.18 / 21.63 ms | 40 of 40 | 2 retries |
| 14:59 | 3.69 / 15.88 ms | 14.28 / 25.11 ms | 40 of 40 | 3 retries |
| 15:13 | 6.23 / 12.34 ms | 15.39 / 28.07 ms | 40 of 40 | 0 retries |
| 15:30 | 8.45 / 16.46 ms | 15.39 / 22.70 ms | 40 of 40 | 3 retries; full battery on 00d3174 |
Every frame was delivered in all six (3900 of 3900 each way). On v9 the standby's median is higher
than in the earlier runs (2.6 to 8.5 ms against 0.9 to 5.4 ms). The lock retries happen in at most
3 of 40 kills, so they do not explain it; the cause has not been studied [?].
Across all 13 runs the standby's median kill → serving was 0.9 to 8.5 ms against 10.5 to 17.4 ms
for a plain restart in the same run: always faster, but by 1.8 to 16 times, not by a fixed amount.
`scripts/standby.sh` first checked "under half", and the 09:37 run inside the battery on the final
code missed it (5.39 against 10.46 ms). Because the speed-up varies that much from run to run, the
check now asks only that the standby's median be lower than the plain restart's in the same run,
and prints the ratio; the 10:16 run is the first under the new check (7.8 times faster). The 09:37
run stays in the table.

These are the harness's own timestamps (kill call to `be_ready_ns`) at 100 setpoints a second,
with the virtual CPUs mostly idle. The kernel trace at the same rate gives the same plain-restart
median (11.5 ms); with idle CPUs the extra time falls before our new back end starts
([details](#kernel-trace-measurement-of-recovery-time)). At 500 frames a second a plain restart takes
3 to 6 ms median. The standby skips the new-process steps, but it still waits for the kernel to
release the dead holder's lock to it. Compare plain against standby within one run, not across runs.

Killing the waiting standby 10 times left the same back end serving (same generation, same pid),
and QPLMS brought the standby back each time. Earlier experiment runs gave standby medians of
2.15 and 5.16 ms against plain medians of 13 and 14 ms.

What is not claimed: **a better worst case.** In the 05:27 battery run the standby's worst was 11 ms
against 24 ms plain, but in the first run it was 23 ms against 19 ms, in the 09:37 run 28 ms against
28 ms, and earlier experiment runs reached 29 ms. On this VM the slowest takeovers are the ones where the standby waits longest for the dead
holder's lock to be handed over, and a standby cannot avoid that wait. The RX outage median improves less
than TX, because a received frame also has to wait for the next 10 ms send slot of the peer.

Operational notes:

- **Live update with a standby:** install the new binary, kill the **standby** first (QPLMS
  restarts it on the new binary), then the serving back end. Killing the serving one first lets
  the old standby take over, still running the old version.
- **Least privilege:** a waiting standby has not dropped its set-up abilities yet (it drops them
  right after taking over, like any start), so for as long as it waits it holds I/O privity under
  `phx_be_t`. It runs no client-facing code while waiting: it reads no frames and no requests,
  only blocks on the lock. The serving back end has dropped them as before.
- A quirk we hit [V]: right after the serving back end is killed, the waiting one's timed lock now
  and then returns `EINVAL` instead of `EOWNERDEAD` (6 of 40 kills in one run; cause unknown [?]).
  Treated as fatal, each such kill fell back to a plain restart and the takeover check failed
  (34 of 40). The standby now retries (1 ms apart, up to 50 times); in the next run it retried twice,
  succeeded at once both times, and took over 40 of 40.
- `phoenix-fe -c` (a clean start that removes and recreates the `/phoenix-can0*` objects) while a standby is
  waiting strands it on the old object; restart the back ends after a clean start, as you would
  without a standby.

## Escalation ladder: when a restart is not enough

Keeping the controller's state is what makes a restart lossless, but it also means a fault that
lives *in* the controller survives every restart. The test fault: `tools/ctucan-wedge` writes the
CTU core's `TX_PRIORITY` register to 0. QEMU 8.2.2's model then never sends a READY buffer
(checked on the VM), and the register survives a process restart: only a controller reset clears
it. A real-silicon analogue would be a stuck TX buffer or a controller in a bad mode [I].

The ladder (all state in the shared memory, so it survives the restarts it counts):

1. **Restart, keep the controller.** The TX thread's hardware wait has a 1 s budget
   (`PH_TX_HW_BUDGET_NS`). Past it, the back end stamps `hw_stall_gen` and stops heartbeats, so
   QPLMS kills it and starts a new one; the restart is the usual lossless no-reset recovery. A
   start whose previous generation stalled counts `stall_starts`. That start does not count
   against the crash-loop guard's TX streak (a stall is not a poison frame).
2. **Reset the controller.** At `stall_starts >= esc_n` (default 2, `phoenix-be -e`), the start
   drains RX into the ring, reads the in-flight TX buffer's state, resets and re-enables the core.
   An in-flight frame the core shows as sent (TOK) is marked done; any other in-flight frame is
   resent once (`tx_resent`). Frames still in the RX FIFO after the drain are counted as lost
   (`esc_rx_lost`).
3. **Alarm.** If the ladder wants another reset after `alarm_m` resets (default 3, `-a`) inside
   `esc_win_s` (default 60 s, `-w`), resets do not help. The back end latches `alarm`, parks TX (queued frames wait, the TX
   thread keeps beating so QPLMS does not loop it) and keeps serving RX. QPLMS component
   `health` (`phoenix-stat -w`, `repair = "FAULT"`) sees the alarm over the front end's private
   `GET_HEALTH` devctl and exits, so QPLMS puts it in FAULT, notifies subscribers and runs
   `on_fault`, which writes a HEALTH report line to `/tmp/health.log`.
4. **Operator clear.** `sudo on -T phx_ops_t phoenix-stat -c`: the `CLEAR_ALARM` devctl (front end
   accepts it only from root) makes the back end restart, and that start resets the controller and
   resends the parked frame; then `phoenix-stat` asks QPLMS to start `health` again
   (`fsp_plms_Action START`). QPLMS checks the custom ability `plms/control` for that call; in
   `config/phoenix-secpol.txt` only type `phx_ops_t` has it. The same call from plain root
   (type default) gets EPERM, which the test checks.

Results (`scripts/wedge.sh`, QEMU 8.2.2 VM, CAN FD 64 B both ways at 500/s, under QPLMS
`-s all`, 2026-12-04; all checks pass in `docs/results/wedge-20261204-162931.log`; the earlier
`wedge-20261204-162607.log` is the run where a reset missed 1 RX frame, see below):

| Case | What | Result |
|---|---|---|
| A | one wedge 3 s into a 4000-frame run, ladder on | TX 4000/4000, 0 lost / dup / corrupt; 2 stalled starts then exactly 1 controller reset; TX outage max 2.46 s (2.47 s in the earlier run; 2 × (1 s budget + about 0.2 s QPLMS detection) + restarts), 1419 TX frames late vs a 10 ms deadline, none lost; RX 4000/4000 on time; no alarm, `health` STARTED |
| B | same wedge, ladder off (`-e 0`), negative control | TX lost 2609 of 4000 (2610 in the earlier run): 10 stalled back ends, restarts alone never clear it; RX 4000/4000 |
| C | wedge re-written every 1 ms, 12000 frames | 3 resets, then the alarm: TX parked (1024 queued, none dropped), RX served throughout; QPLMS put `health` in FAULT and `on_fault` wrote the report; after `phoenix-stat -c` a new 4000-frame run was lossless both ways, the backlog drained, `health` STARTED again |

What the ladder costs, measured, not hidden:

- **A controller reset can miss RX frames.** Frames already in the FIFO are drained first, so
  they are kept. A frame sent on the bus while the core is in reset (a few register accesses)
  never reaches the controller at all, as with any CAN node in reset, and the driver cannot
  count it. In one case-C run 1 of 12000 RX frames went missing this way over 3 resets
  (`wedge-20261204-162607.log`; the next run: 0); the receiver's E2E sequence check flagged it (`ok_some_lost`), nothing was duplicated
  or corrupt. The test allows at most 1 lost RX frame per reset at this rate and requires every
  loss to show in E2E. That is the trade: a reset is the rung where Phoenix accepts loss.
- **A frame the core was sending when reset is resent**, so if it had in fact reached the bus,
  the receiver sees it twice; E2E sequence counters catch that. The wedge never sends, so the
  test cannot show it.
- **A no-ACK frame on a real bus would also climb the ladder** (the controller keeps retrying,
  the 1 s budget runs out). That is arguably right, since a node nobody ACKs is cut off, but untested.
- The thresholds (2 stalled starts, 3 resets per 60 s) are defaults, not tuned for a vehicle.
- **Mixed faults reset the count.** `stall_starts` counts back-to-back stalled starts; a start after
  any other kind of restart (a crash, a hang) sets it back to 0 (`phoenix_be.c`, `escalate`). A wedge
  that alternates with crashes would keep restarting and never reach the reset rung. Not tested.

## Least privilege: a QNX security policy

`config/phoenix-secpol.txt` (compiled with `secpolcompile -m`, loaded with `secpolpush`):

| type | who | abilities |
|---|---|---|
| `phx_fe_t` | `phoenix-fe` | path names under `/dev/can0` only, a public channel; **no** hardware ability |
| `phx_be_t` | `phoenix-be` while it sets up | `io`, `interrupt:10`, `mem_phys` inside the CTU BAR (0xfeb90000–0xfeb9ffff), `plms/comp_heartbeat`, `settypeid:phx_be_run_t` |
| `phx_be_run_t` | `phoenix-be` while it serves | `plms/comp_heartbeat` only; **no** hardware ability |

Set-up needs `io` only because libpci reads PCI config space with port I/O [V: without
`ThreadCtl(_NTO_TCTL_IO)`, `pci_device_read_ba` faults; MMIO register access works without it].
Once the core is mapped and the interrupt attached, `be_drop_priv` (`src/phoenix_be.c`):

1. drops the thread's I/O privity level;
2. switches the process to its derived type (`secpol_transition_type(NULL, NULL, 0)`, with
   `derive_type phx_be_t run phx_be_run_t;` in the policy);
3. checks that `ThreadCtl(_NTO_TCTL_IO)` is now refused, and logs it.

Only `scripts/secpol.sh` loads the policy. Every other test runs without it, so there
`secpol_transition_type` fails and the back end logs `no type change (Security type invalid):
io ability denied and locked`: it falls back to `procmgr_ability(DENY|LOCK)` for I/O, which is
the expected path on a system with no policy loaded [V: the message, `src/phoenix_be.c`
`be_drop_priv`; that the missing policy is the reason is our reading [I]].

Why not `procmgr_ability(DENY|LOCK, AID_IO)`: we tried it first. It works on an untyped process,
but under a policy type it returns EOK and leaves the policy-granted ability in place [V, tested
on the VM]. That matches the QNX 8.0 docs: by default "calls to procmgr_ability() that specify
locked abilities do not fail" ([migration guide](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.qnxsdp.migration/topic/kernel.html)),
and a process may change policy-granted abilities only if a rule `unlock`s them
([policy language](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.security.system/topic/manual/secpol_language.html)).
Our policy unlocks nothing; changing type is the documented way
([`secpol_transition_type`](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.security.system/topic/secpol_transition_type.html):
called once after initialization, it fails with ENOTSUP when no policy is in effect). With no policy loaded (`secpol_transition_type`
fails), the back end falls back to `procmgr_ability` deny+lock, which does work there.

Every restart sets up again as `phx_be_t` (QPLMS starts it with `stype`), so recovery keeps
working. The drop takes 0.05–0.4 ms per start.

Test (`scripts/secpol.sh`, 24 checks): three denials must fail and `secpolmonitor` must name the
type and the missing ability: the back-end binary under `phx_fe_t` (no I/O), the front end asked to
register `/dev/can1` (no path ability), and the back-end binary started directly as
`phx_be_run_t` (no I/O). Then Phoenix runs under its types with the back end killed, the front
end killed and a hang caught: 0 lost and 0 corrupt every time, 0 duplicated for the back-end
kills and the hangs (front-end kills may resend a TX frame, see [Front-end restart](#front-end-restart);
one run had 2 such duplicates). `secpolmonitor` shows
`phx_be_t` used exactly INTERRUPT, IO, MEM_PHYS (inside the BAR) and SETTYPEID, and `phx_be_run_t`
used none of IO, INTERRUPT or MEM_PHYS; no denial for any Phoenix type during the run. (By
default `secpolmonitor` reports only the first use of each ability per process, so these are
lists of abilities used, not counts; [doc](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/s/secpolmonitor.html).)
One battery run failed check 2c (`all-tests-20261204-152655.log`, `secpol-20261204-152655.log`):
the kernel did refuse the I/O ability, but `secpolmonitor`'s line reached its log a few hundred
ms after the script looked. The script now polls up to 5 s for the line; since then every run
passed (`secpol-20261204-153517`, `153605`, and the full battery `all-tests-20261204-154037.log`,
11 of 11 tests, 0 failures). Both failed logs are kept on purpose.

## Live back-end update

Because a back-end restart is lossless, an update is just a restart into a new binary
(`scripts/live-update.sh`): run the new binary with `-C` (it attaches read-only, compares the live
`/phoenix-can0` layout version and size with its own, prints compatible or not, and touches
nothing); only if compatible, install it in place of `/tmp/phoenix-be` and `kill -9` the running
back end; the supervisor starts the new one, which recovers through the normal path. Clients are
not told anything.

Test, under one run of 20000 CAN FD 64 B frames each way at 2500/s: a build with layout version
99 is refused and the same back-end pid keeps running; a build with the same version but a
different layout (`-DPH_TEST_PAD=64`) is refused too (rc 3, same pid). Since the parts are
page-rounded (layout v9), 64 bytes no longer change `sizeof`: the header's `fields_sig`, where the
fields end before the padding, is what refuses it [V: the 5 Dec run without it accepted this build]; then v1 → v2 and v2 → v1
(rollback) under load. Result (battery run 2026-12-04 15:32 UTC, `docs/results/live-update-20261204-153212.log`): both bad
builds refused with the same pid still serving; v2 then v1 started and served (recovery 1.64 ms
and 2.32 ms); 20000 of 20000 frames delivered each way, 0 lost, 0 duplicated, 0 corrupt,
0 client errors.
Limit: a same-size field reorder without a `PH_VERSION` bump is not detected (see Not claimed).
With a [hot standby](#hot-standby-taking-over-without-a-new-process), kill the standby first, so
that the one taking over runs the new binary.

## Kernel-trace measurement of recovery time

Our own recovery times come from our own code. `scripts/trace.sh` instead uses QNX's kernel event
log: `tracelogger` on the instrumented kernel records process destroy/create, and four
`trace_logf` user events mark the harness's kill and the new back end's start and serving
(`include/phoenix_shm.h`). For every kill the script pairs, in kernel timestamp order:
kill → PROCDESTROY of the victim → PROCCREATE of the next `phoenix-be` → "be start" →
"be serving", and checks that no trace events were dropped in any recovery window.

| run (20 kills, 8000 classic frames each way at 500/s, under QPLMS and the policy types) | kill → serving min / median / p95 / max | lost / dup / corrupt |
|---|---|---|
| idle, run 1 | 3.64 / 4.87 / 5.63 / 5.93 ms | 0 / 0 / 0 |
| loaded, run 1: 4 busy-loop processes at priority 9, one per CPU | 2.34 / 2.78 / 3.00 / 3.21 ms | 0 / 0 / 0 |
| idle, run 2 (full battery) | 4.78 / 5.58 / 6.58 / 7.69 ms | 0 / 0 / 0 |
| loaded, run 2 (full battery) | 2.68 / 3.29 / 3.69 / 6.43 ms | 0 / 0 / 0 |
| idle, run 3 (full battery, 2026-12-05) | 4.21 / 5.29 / 6.39 / 11.65 ms | 0 / 0 / 0 |
| loaded, run 3 (full battery, 2026-12-05) | 2.37 / 2.91 / 3.30 / 3.44 ms | 0 / 0 / 0 |
| idle, run 4: 1600 frames at **100/s** (2026-12-05) | 4.82 / 11.52 / 14.54 / 42.71 ms | 0 / 0 / 0 |
| loaded, run 4: 1600 frames at **100/s** | 2.44 / 2.63 / 3.00 / 3.03 ms | 0 / 0 / 0 |
| idle, run 5 (2026-12-05) | 4.71 / 5.56 / 6.74 / 13.67 ms | 0 / 0 / 0 |
| loaded, run 5 | 3.01 / 3.37 / 3.83 / 3.99 ms | 0 / 0 / 0 |
| loaded, run 5, back end **SCHED_FIFO 20 with memory locked** (`phoenix-be -P 20`), still typed | 3.12 / 3.66 / 4.02 / 4.13 ms | 0 / 0 / 0 |

(Run 1: `docs/results/trace-20261204-150625.log`; run 2: `docs/results/trace-20261204-152739.log`;
run 3: `docs/results/trace-20261205-052206.log`; run 4: `docs/results/trace-20261205-060141.log`;
run 5: `docs/results/trace-20261205-101528.log`, with `FIFO=1`.
At 500 frames a second the medians are 2.8 to 5.6 ms; the two slowest kills were idle ones,
11.65 ms in run 3 and 13.67 ms in run 5. Three later runs on the final code
(`trace-20261205-145346.log`, `-150712.log`, `-152505.log`) gave medians of 2.9 to 6.7 ms and a worst
kill of 22.85 ms (95th percentile 11.78 ms, idle, in `-152505`). Runs
at the same settings differ by up to about 2 ms, which is how much the emulated timing moves between
runs.) Under QNX's priority scheduling the back end (priority 10) preempts the hogs, so load does not
stretch recovery. The FIFO row checks that the real-time mode works under the security policy:
every one of the 21 back ends that started ran SCHED_FIFO at priority 20 with its memory locked,
and switched types as usual. Its times match the round-robin loaded run, as they should when
nothing competes at the back end's priority; [I] the mode matters when something does.

**Why an idle target recovers more slowly.** The script times each step of a recovery, and run 4
shows where the extra time goes. At 100 frames a second with idle CPUs, kill → PROCDESTROY (the trace event that ends the
old process, before our new back end is created) takes 1.0 to 38 ms, typically 7.5 ms. With the
CPU hogs it takes 0.5 to 0.7 ms, and at 500 frames a second it takes 0.7 to 1.2 ms. The steps after
PROCDESTROY (create, load, start-up, recovery) take 1.6 to 11 ms, with a median of 2.8 to 4.3 ms in
every run, at 100 or 500 frames a second. So [V] the
difference is the step before PROCDESTROY, and it grows as the virtual CPUs sit idle more. [I] The likely
cause is the emulator waking halted virtual CPUs; we did not test this on
hardware. The 42.71 ms kill is the worst recovery seen in any run: 38 ms of it came before PROCDESTROY.
The harness's own RESTART line, which reads the back end's timestamps from shared memory, matches
the kernel trace in each run (run 3 idle: 5.32 vs 5.29 ms median; run 4 idle: 11.54 vs 11.52 ms).
So the 12 to 15 ms medians in the 100-setpoints-a-second tests (hot standby, closed loop) are this
same idle-CPU effect, not a measurement artefact. **Caveat:** these are real kernel timestamps on an emulated CPU that shares the
host with other work; they are QEMU numbers, not a hardware latency claim.

## The restartable-driver template

[`template/`](../template) is the Phoenix pattern cut down to about 500 lines of C with no hardware (the back end, `rs_be.c`, is 222), so it
can be copied into another driver. [CODELAB.md](CODELAB.md) walks through it. A fake device in shared
memory (`rs_fakedev.h`) counts how many times each request took effect, which is the test oracle. The
back end (`rs_be.c`) keeps its state in one versioned shared-memory object, brackets each request with
a journal, asks the device after a crash, beats a QPLMS heartbeat only on progress, and switches to a
derived security type after set-up.

`scripts/template.sh` runs 6000 requests per case at 1500/s on QNX 8.0 under QPLMS and the template's
own policy. One run, `docs/results/template-20261204-165528.log`, 10 of 10 checks pass:

| case | restarts | recovery branch taken | lost | duplicated |
|---|---|---|---|---|
| no faults | 0 | none | 0 | 0 |
| crash after the journal write, before the device | 40 | resend (`rec_reissued=40`) | 0 | 0 |
| crash after the device, before `done` | 40 | count, don't resend (`rec_done=40`) | 0 | 0 |
| crash after `done`, before the journal clear | 40 | nothing (`rec_stale=40`) | 0 | 0 |
| 15 random `kill -9` from outside, windows widened by 300 µs (`RS_SLOW_US`) | 15 | 11 count, 4 resend | 0 | 0 |
| hang after the device (QPLMS heartbeat, 100 ms × 2) | 15 | count, don't resend (`rec_done=15`) | 0 | 0 |
| **negative control:** resend without asking the device, crash after the device | 40 | resend every time (`rec_reissued=40`) | 0 | **40** |

- Every one of the 156 back-end starts held I/O privity during set-up (the policy grants `io` to
  `rs_be_t`, standing in for hardware set-up), switched to `rs_be_run_t`, and then found it refused.
  A probe thread checks both, since I/O privity is per thread.
- An object made by another build (layout version + 1) is refused: `rs-be` prints one "refusing"
  line, waits 1 s so QPLMS does not restart it in a tight loop, exits 1, and the object's checksum is
  unchanged. An object whose header is still zero (its creator never finished it) is waited for 5 s,
  then refused the same way.

Honest notes:
- Without widening, outside kills almost always land while the back end is idle between requests:
  in the first run (`template-20261204-164156.log`) all 15 did, so no recovery branch was exercised.
  The test now widens both windows with a 300 µs busy wait and requires at least 3 of the kills to
  need recovery; in this run all 15 did. The widening is test-only (`RS_SLOW_US`, off by default).
- The template's front end is the test client itself, and its device is fake. It shows the pattern;
  it is not a second driver.
- The fake device always answers "did seq take effect?" correctly, and the checker counts how many
  times each request took effect, not their order. A real device can only be as exact as the status
  it exposes (step 4 of the codelab).

## How Phoenix fits the QNX DDK

The client side keeps the DDK's device paths (`/dev/canN/rx0`, `tx0`) and answers the subset of the
`<sys/can_dcmd.h>` devctls that stock `canctl` uses (no `read`/`write`/`io_notify`; details in
[RUNNING.md](RUNNING.md#how-phoenix-fits-the-qnx-driver-development-kit)), tested with the SDP's
unmodified `canctl`. What Phoenix does not use is `libcan`'s built-in resource
manager, because there the hardware callbacks run in the same process as the client sessions and
queues, so a hardware-side crash takes them down. Phoenix keeps the libcan-style client side in
`phoenix-fe` and moves the hardware half into `phoenix-be`, with all state in shared memory.

## Mutation testing: do the tests catch real bugs?

A claim like "0 lost over 1173 crash-window kills" only means something if the same tests fail when the
code is wrong. An AI model (Claude) read the recovery code and wrote 30 small, realistic bugs, each
one edit, in the RX ring, RX and TX recovery, barriers, heartbeat, crash-loop guard, ladder, standby
and the shared-memory layout. `scripts/mutate.sh` applies each to a fresh copy, builds it and runs the
suite on the VM. Full details, every mutant and every log: [ai/README.md](../ai/README.md).

- First run (2026-12-05): **22 of 30 caught.** Three more "kills" did not reproduce alone and are
  not counted.
- Two survivors pointed at real gaps in the tests: the front end's two-store RX windows (random kills
  never land there) and the reset timing of the ladder (an off-by-one still gave "exactly 1 reset").
  Fixed with front-end crash points (see [Front-end restart](#front-end-restart)) and a timing check in
  `wedge.sh`; the 4 mutants are then caught, and the unmutated code still passes.
- **Now 26 of 30.** Left: two narrow cases with no test yet, one timing window no test hits reliably,
  and one change that made no difference in any tested case.
- Second round, a fresh 30 from a stronger model (Claude Opus): **24 of 30 caught**, then **26 of 30**
  after two new checks: `first-frame.sh` (a kill inside the very first frame, before the read-pointer
  step is learned) and a check in `wedge.sh` that a back end parked by the alarm is not restarted by
  the watchdog. Left: two barrier changes that x86's store order hides (they would matter on ARM), one
  guard change with no observable effect, and one check that is redundant by construction.

## Not claimed

- Real-silicon timing; QEMU sends instantly and ignores bit timing. Latency numbers here are
  the software path on a VM. Not yet written for real silicon either: bit-timing set-up
  (BTR/BTR_FD) and waiting for bus integration, which QEMU ignores. Phoenix keeps one TX frame
  in flight, so its send order holds; the raw test tools that queue several buffers at once rely
  on the core's buffer priority.
- A shorter worst-case outage from the [hot standby](#hot-standby-taking-over-without-a-new-process):
  it cuts the median kill-to-serving time (0.9 to 8.5 ms against 10.5 to 17.4 ms in the 13 runs
  above; the test's pass rule was changed from "under half" to "median lower" after a 1.9x run), but its worst case was better in some runs and no better in others; on QEMU the slowest takeovers
  wait longest for the dead holder's lock.
- That a restart outage is shorter with Phoenix than with a restarted one-process driver: both
  are 10 to 25 ms on this target (`scripts/closed-loop.sh`, report only). Phoenix's difference is
  that nothing is lost or duplicated across it, and with a standby the median outage is shorter.
  The test stays report only because on this VM the actuator also sees gaps with **no kill at
  all**: its `ACTGAP` line names the largest gap and when each side acted, and in a kill-free run
  the largest TX gap was 66 ms, and the client's write for that frame returned 57 ms after its
  send slot (`wr_ms`). The test cannot yet tell whether the client thread or the front end
  answering it was the one held up, but no restart was involved. One earlier run showed a 136 ms
  gap. Two reruns did not show it again. [I] It is most likely the same kind of scheduling
  stall, but that is not proven.
- A front-end crash invisible to clients (see [Front-end restart](#front-end-restart)).
- Bus-off and error-passive handling on a real bus. Detection, counting and ERCRST recovery are implemented (see Fault confinement and bus-off, below) but tested only with a fake fault source.
- That keeping the controller's state is always right. A controller fault that stalls TX is
  handled by the [escalation ladder](#escalation-ladder-when-a-restart-is-not-enough) (restart,
  then reset, then alarm), and a frame that crashes every back end by the
  [crash-loop guard](#poison-frames-the-crash-loop-guard). A bad controller state that crashes
  every new back end with no TX stall and no frame involved is not detected.
- Exactly-once RX on CPUs other than x86 (see [above](#rx-exactly-once-on-other-cpus)).
- Live upgrades across a shared-memory layout change. A binary built for another layout is
  refused (see [Live back-end update](#live-back-end-update)); such an upgrade needs a clean
  start of both halves (`phoenix-fe -c`). The check compares layout version and size, so a
  same-size field reorder without a `PH_VERSION` bump would not be caught: any layout change
  must bump `PH_VERSION`.
- That the watchdog catches every fault. It catches a back end that stops making progress (main
  loop or TX thread stuck), not one that keeps beating while doing the wrong thing. On a real
  bus where a frame is never ACKed, the TX liveness check (1 s budget for the controller to
  finish a frame) would restart the back end about once a second; not tested (QEMU always delivers).
- Hardware latency from the kernel trace: the timestamps are the kernel's, but the CPU is
  emulated and shares the host with other work.
- Production hardening is partial. The test-only fault hooks (`PHOENIX_CRASH`, `PHOENIX_HANG`,
  `PHOENIX_POISON_ID`) are compiled in by default because every test uses them; `make FAULT=0`
  builds without them. `/dev/canN/*` is mode 0660 by default (`phoenix-fe -m`). `phoenix-be -P prio`
  runs it SCHED_FIFO with memory locked; the policy grants `phx_be_t` the `priority:1-63` and
  `mem_lock` abilities for that (used at start, before the drop), and the typed FIFO trace run
  passed. The other tests use the default priority 10 round-robin.
- Whole-SoC or power faults, or any safety certification (ISO 26262 or other). Nothing here
  is first or new as an idea: restartable drivers go back to MINIX 3, Nooks/shadow drivers
  and others; what Phoenix adds is doing it for a QNX CAN FD driver while keeping the
  controller's own state, measured frame by frame.

## Controller gaps: bit timing, fault confinement, RX filter, timestamp

Added 2026-12-06 (branch `driver-gaps`, shared-memory layout **v10**; script `scripts/driver-gaps.sh`, log
`docs/results/driver-gaps-*.log`). The back end used to leave four things of a CAN driver out because QEMU does not need them.
This section says what each now does, how it was tested, and, as plainly, what QEMU cannot show. Labels: [V] verified
by a run or a read of the datasheet (CTU CAN FD IP core datasheet v2.7), [I] inference, not checked.

**What QEMU 8.2.2's CTU model does (probed on the VM with `ctucan-reg`)** [V]: BTR and BTR_FD read back 0 after a write;
FAULT_STATE, EWL/ERP, REC/TEC and the error counters stay 0, `MODE.TSTM` plus `CTR_PRES` change nothing, so no bus-off
can be forced; the RX timestamp is non-zero and advances; at roughly 80 MHz [I] (frames 2 s apart gave deltas of 2.17 s when read
as 80 MHz ticks, so the clock rate is an assumption). Everything below that touches timing or fault registers is therefore tested up to the register
write and with a fake, not against a controller that behaves like the silicon.

### Bit timing (`include/ctucan_timing.h`, `src/ctucan_timing.c`)

- `phoenix-be` and `ctucan-mono` take `-b nominal_bps` (default 500000), `-d data_bps` (default 2000000, 0 = same as nominal),
  `-k clock_hz` (default 80000000, the integrator's choice; the CTU core is an IP block with no fixed clock) and
  `-T timebase_hz` (rate of the RX timestamp counter, default = `-k`).
- BTR is PROP [6:0], PH1 [12:7], PH2 [18:13], BRP [26:19], SJW [31:27]; BTR_FD is the same with 6/5/5-bit segments (datasheet
  section 2.8, table 1.1) [V]. The calculation takes the smallest prescaler (finest time quantum) that divides the clock to the rate exactly with a
  legal number of time quanta, splits the bit at a sample point of 80 % (nominal) or 75 % (data), and sets SJW to a tenth of
  the bit time, at least 1 and at most PH1, PH2 and 31. Rates are never rounded: if no prescaler 1..255 divides the clock to
  the rate exactly with a legal bit time, the start is refused (exit 2, reason on stderr), as are zero values, nominal
  above 1 Mbit/s, data above 8 Mbit/s, data below nominal.
- At 80 MHz, 500k/2M the words are BTR `0x800c1fc0` (BRP 1, PROP 64, PH1 63, PH2 32, SJW 16, sample point 80 %) and BTR_FD `0x2009470f`
  (BRP 1, PROP 15, PH1 14, PH2 10, SJW 4, sample point 75 %). `tools/ctu-timing-test.c` is a host unit test (no QNX): 3059 checks over 324 clock and
  rate combinations, each accepted pair encoded, decoded, and checked for the exact rate and a sample point within 1.5
  time quanta of the request; 49 combinations are refused. The datasheet's own 100 MHz, 500k/2M example is one of the cases checked.
- The words are written only in the start that resets the controller (`SETTINGS.ENA` is 0 there, the only time the core
  accepts them) and are **not rewritten** when a back end restarts without a reset: the core keeps them. Checked: after
  `kill -9` of the back end the log says "recovering without reset" and `phoenix-stat -f` shows the same `btr_set` and
  one controller reset in total [V].
- After writing, the back end reads the registers back. A mismatch refuses the start. A read-back of 0 in both registers
  (what QEMU gives) is recorded as `timing_ok=2` "written but unverifiable" and the back end goes on; on a core that
  implements the registers a wrong read-back is `timing_ok=0` and a refusal. **The read-back path with real registers has
  never run**: [I] it is simple, but untested. GET_INFO's `bit_rate` and segment fields are computed from the read-back,
  so on QEMU they show 0 (honest) and `btr_set` / `btr_fd_set` in GET_FAULT show what was written.
- `CAN_DEVCTL_SET_TIMING` is still not supported: a running controller cannot change BTR (ENA must be 0), and switching
  rate would be a controller reset, which Phoenix keeps for the escalation ladder. Set the rate at start.

### Fault confinement and bus-off (`phoenix_fault`, `PHOENIX_DEVCTL_GET_FAULT` 0x52)

- The back end samples FAULT_STATE, REC/TEC, ERR_NORM/ERR_FD and EWL at most every 5 ms (and at start) and publishes
  state (0 error-active, 1 error-passive, 2 bus-off, 3 integrating), the counters, an event sequence number and the age of
  the last change. GET_STATS fills `error_warning_state_count`, `error_passive_state_count` and `bus_off_state_count`;
  `phoenix-stat -f` prints it all as one `FAULT` line. HEALTH stays at v2; the existing `CAN_DEVCTL_ERROR` (device-specific
  `drvr1..4`, already used for the generation and recovery counts) is not changed, so no event is pushed: a client polls
  `event_seq` [I: the QNX CAN devctl set in `can_dcmd.h` has no asynchronous error notification, none found in it].
- Bus-off: on the first sample that shows it the back end writes `COMMAND.ERCRST`. That starts the bus-integration
  (129 x 11 recessive bits) and keeps the RX FIFO and the TX buffers; it does not reset the core, so a recovered bus-off
  loses no queued frame [datasheet V, behaviour on silicon I]. It is requested once per bus-off, not repeatedly. A restarted
  back end that finds bus-off again repeats ERCRST once and does not count a second bus-off. After enabling a core the
  state is "integrating" until the core reports error-active; that is not counted as a bus-off.
- While the state is bus-off or integrating the TX thread refreshes its stall timer, both before a frame is loaded and
  inside the wait for it to leave (`tx_one`, `tx_wait`): a frame that cannot go out because the node is off the bus is
  not a hung controller, so it must not trigger the escalation ladder [I, not tested: QEMU sends every frame at once, so
  no controller here holds one].
- An escalation reset (`esc_reset`) writes the bit timing again before re-enabling the core, as a normal start does, and
  sets the state to integrating; the reset returns BTR/BTR_FD to their defaults [datasheet I; QEMU reads them as 0].
- Known gaps: no transmitter delay compensation (TDC/SSP) is set up, which real transceivers need at data rates of
  2 Mbit/s and above; the RX filter is one per unit, so any `rx0` client can narrow what the others see, and the IDE bit
  is not in the mask; the RX timestamp rate is assumed to be the core clock unless `-T` says otherwise.
- **Tested against a fake** (`make` builds `phoenix-be-fakefault`, `-DPH_FAKE_FAULT`): the fault state is read from
  `/tmp/ph-fake-fault` and every ERCRST appends a line to `/tmp/ph-fake-fault.ercrst`; the test edits the file the way a
  controller would change state. `scripts/driver-gaps.sh` D1-D4 [V]: error-warning counted once, error-passive counted once
  and the event number advances, bus-off counted once with one ERCRST, GET_STATS carrying the three counters, back-end
  `kill -9` during bus-off (state kept, ERCRST repeated, still one bus-off), return to error-active counted as one
  recovery, data flowing afterwards. This tests our state machine, not the controller.
- **Not tested at all**: a real bus-off and reintegration, the REC/TEC and counter encodings on silicon, EWL timing,
  and that ERCRST keeps the TX buffers on a real core. The register positions come from the datasheet; the QEMU model
  has none of them.

### RX filter: SET_MID and SET_MFILTER

- Software, in the front end (`rx_accept`): a frame is queued if `((id_word ^ MID) & MFILTER) == 0`, where `id_word` is the
  CTU identifier word (standard IDs in bits 18..28 as GET/SET_MID use them, extended IDs as 29 bits). **MFILTER 0, the
  default, means no filtering**, so SET_MID alone changes nothing (the `canctl-test` mailbox-ID check depends on it).
  A refused frame is consumed from the RX ring exactly like a queued one, so exactly-once is unchanged: the filter
  and the ring tail live in shared memory, so after a front-end kill the same decision is made for the frames not yet queued.
  The filter bits are in the FE part of the shared memory (`mbox_mfilter`), refused frames are counted in `c_fe_filtered`
  (not yet shown by a devctl, readable from shared memory).
- The IDE bit is not part of the mask (the QNX `mid` has none), so a standard filter can match an extended frame whose
  top 11 bits are equal; test with the 29-bit ID `0x1abcdef` showed it refused by a filter for standard 0x123 [V].
- Not the controller's hardware filters (FILTER_A/B/C): that would drop frames before the FIFO, which is a smaller
  load, but a filter change would mean touching registers while the core runs. Chosen for exact semantics and a
  recovery story that stays the same [decision].
- Tested (`driver-gaps.sh` C1-C4) [V]: filter 0x1FFC0000 on MID 0x48C0000 delivers only 0x123 of six sent frames; back-end
  `kill -9` between accepted and refused frames: accepted ones once each in order; front-end `kill -9` with frames pending
  and arriving while it is down: same; the filter and the ID survive; `-f 0` switches it off.

### RX timestamp

- The back end decodes the controller's 64-bit receive timestamp (words 2 and 3 of the RX frame in the FIFO), carries it
  through shared memory (`ctu_frame.ts`, layout v10) and the front end converts it to microseconds with the time-base
  rate (`hw_ts_hz`, `-T`, default the core clock): `ext.timestamp = ts * 10^6 / ts_hz`, truncated to 32 bits (it wraps about
  every 71.6 minutes). If the controller's timestamp is 0, or the rate is unknown, the front end uses its own
  CLOCK_MONOTONIC in microseconds at the moment it hands the frame over; the two clocks have no common epoch.
- QEMU: the timestamp is non-zero and tracks real time as 80 MHz ticks, so the fallback never runs there [V]; the
  fallback is untested [I]. Which instant of the frame the real core stamps (start or end) is a core setting we do not
  configure; QEMU gives the time it received the frame [I]. On silicon the time base must be wired and its rate given with `-T`.

### What these changes do not claim

- No test of any of this on a real CTU core or a real bus. Timing registers are only proved to be written with the words
  the host test checks; QEMU ignores them.
- Layout version 9 mentions elsewhere in this file (the hot-standby
  numbers and the live-update layout paragraph) describe the layout at the time of those runs; the layout is now **v10**
  (kept as records of those runs; the "Three objects per unit" paragraph now says v10).
- `phoenix-be -b/-d/-k` on a unit does not change a running controller; changing the rate means a start that resets it.
