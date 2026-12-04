# Phoenix CAN: design

Status: 2026-12-04 (results and crash-point tests updated the same day). Tested only on QEMU 8.2.2's
`ctucan_pci` model. Words in **bold** are the guarantee we test, nothing more.

## The problem

A conventional QNX CAN driver is one process: resource manager plus hardware code.
HAM (or any supervisor) can restart it after a crash, but the restart is visible:

- every client's file descriptor dies (`EBADF`), so every client needs reconnect code;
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
     |  shared memory /phoenix-canN: header + RX ring + TX ring + journal
 +---v-----------------+
 | phoenix-be          |  small, crash-prone: maps the CTU core, IRQ, moves frames
 +---------------------+
     ^ restarted by phoenix-sup (our tiny supervisor) or by HAM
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
- **Supervisor**: anything that restarts the back end. `phoenix-sup` (waitpid + respawn)
  ships with the repo; HAM is the production option. The back end does its own recovery
  at start, so the supervisor needs no special logic.

## Shared memory

One object per unit, created by the front end (`phoenix-fe -c`) and reused when a front end
restarts (plain `phoenix-fe`; a missing or mismatched object is created fresh). All indices are 64-bit, only increase,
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

Wake-ups use two process-shared semaphores in the same object (`rx_sem`, `tx_sem`).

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

The `MOVS` trick is **x86 only**, and the build targets x86_64 only. Tags: [V] checked, [I]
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
against the other direction. The shared-memory layout is version 4
(`PH_VERSION`); an old segment is refused.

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
front end (`phoenix-sup -- phoenix-fe -uN`, or HAM) reuses the shared memory:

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

## Message IDs

`CAN_MSG.mid` carries the plain ID (11-bit, or 29-bit with `ext.is_extended_mid`). The QNX
docs describe the bits 18–28 form only for the mailbox message ID (GET/SET_MID, `canctl -m`).
That reading is ours, checked with stock `canctl` against Phoenix, not against a QNX driver on
real hardware [I]. SET_MID is stored per mailbox and returned by GET_MID, but not used as an
acceptance filter: the single RX mailbox receives every ID.

## The comparison we measure

Same load, same kill schedule (`kill -9` on the hardware process), three set-ups:

1. **none**: a conventional single-process driver, no supervisor;
2. **restart**: the same conventional driver restarted at once by HAM or `phoenix-sup`:
   clients reconnect, the core is reset;
3. **phoenix**: front end + back end + supervisor.

Reported per set-up: frames lost, frames duplicated, clients that saw an error, and the
longest gap in service around a kill.

## Results (QEMU 8.2.2 VM, `scripts/compare.sh`, 2026-12-04)

kill -9 on the hardware process; each frame carries a per-run ID, its sequence number and a
payload checked byte by byte; raw logs in `docs/results/`. "Restart" is the same driver code
in one process (`ctucan-mono`), respawned at once: by the real QNX HAM (`SUP=ham`, HAM from the
SDP, a CONDDEATH condition with a restart action attached by `phoenix-ham`) or by `phoenix-sup`.
In "phoenix" the same supervisor restarts only `phoenix-be`.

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

Phoenix back-end restart to serving: 2.7–3.2 ms in these runs (1.6–6.2 ms across all later
runs, 129-kill rerun min/median/max 1.89/2.54/5.19 ms), no core reset, FIFO contents
delivered. Every kill in "restart" costs each client an error and a reconnect, and the core
reset throws away the FIFO. The longest client-visible gap around a kill was about 8–11 ms in
every set-up that recovers (that is the restart time of a process on this VM), except one TX
gap of 108 ms in the phoenix-sup FD run, with no loss; the same run under HAM had 0.7 ms. Not
investigated; it did not repeat in the other runs [?].

Run-to-run variance: the baseline's losses change between runs of the same command (FD/HAM:
697/69, 284/13 and 616/35 (compare-20261204-121159, after the guard fixes); FD/phoenix-sup: 654/122 and 565/54); Phoenix lost 0 in every run. The
baseline resets the core on every start (`tools/ctucan-mono.c`, `reset_always = 1`), which is
what a conventional driver does and why its FIFO contents are lost.

Raw logs that are not results: `compare-20261204-091506.log` is an early run from before the
one-MOVS RX fix and with a harness bug that voided its TX column (TX lost 29898 in **both**
modes); its RX column (Phoenix lost 45 over 40 kills) is the "before" number for that fix; `compare-20261204-101834.log` is the no-kill latency
run (`-k 0`), so nothing is lost in any set-up.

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

**Random campaign** (`scripts/campaign.sh`, seed 4242): 30 rounds, each a random point with a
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
(overruns > 0) and frames were lost in the controller, as expected; at 50/s, none.

**Findings while building the tests.**
- [V] On QNX, `kill(getpid(), SIGKILL)` can return before the process is torn down, so the
  thread ran a little past the crash point: `tx_after_journal` fired 28 times but showed 0
  resends. `cp()` now follows the kill with `for (;;) pause();`; then 28/28 resends.
- [V] Frames left in the bus from an earlier run could be counted as delivered and hide a
  loss. The harness now uses per-run IDs (0x100|r, 0x200|r, r = run number mod 128) and a
  per-run payload nonce; other runs' frames are counted as stale (0 in all runs above).
- [?] One "RX state unclear, flushed FIFO" event (1 frame counted as rx_lost, never silent)
  in 703 crashes, at rx_before_commit:2 at 250/s while the FIFO was overflowing. Not seen
  again in the reruns above (1173 crashes); the script prints such lines in full.

## Not claimed

- Real-silicon timing; QEMU sends instantly and ignores bit timing. Latency numbers here are
  the software path on a VM.
- A front-end crash invisible to clients (see [Front-end restart](#front-end-restart)).
- Bus-level faults (bus-off, error passive) beyond counting them.
- That keeping the controller's state is always right. If a crash came from a bad
  controller state (a stuck buffer, a bus-off), keeping that state carries the fault into the
  new back end. A real driver needs a policy: after N restarts in a short time, reset the
  core and accept the loss. Not built yet. (A frame that crashes every back end is handled:
  see [Poison frames](#poison-frames-the-crash-loop-guard).)
- Exactly-once RX on CPUs other than x86 (see [above](#rx-exactly-once-on-other-cpus)).
- Upgrades across a shared-memory layout change. A front end that finds a /phoenix-canN of
  another version starts clean (`ph_shm_attach` falls back to create); a back end still running
  from the old build must be restarted too. Restart both when upgrading.
- Whole-SoC or power faults, or any safety certification (ISO 26262 or other). Nothing here
  is first or new as an idea: restartable drivers go back to MINIX 3, Nooks/shadow drivers
  and others; what Phoenix adds is doing it for a QNX CAN FD driver while keeping the
  controller's own state, measured frame by frame.
