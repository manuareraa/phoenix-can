# Phoenix CAN: design

Status: design for the `phoenix-core` branch, 2026-12-04 (results and crash-point tests updated the same day). Tested only on QEMU 8.2.2's
`ctucan_pci` model. Words in **bold** are the guarantee we test, nothing more.

## The problem

A conventional QNX CAN driver is one process: resource manager plus hardware code.
HAM (or any supervisor) can restart it after a crash, but the restart is visible:

- every client's file descriptor dies (`EBADF`), so every client needs reconnect code;
- the new instance resets the controller, which throws away frames waiting in the RX FIFO;
- a frame being sent at the moment of the crash is either lost or sent twice when the
  client retries, and the client can't tell which.

## The split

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
  compatibility test. It keeps a history ring of received frames; each open RX file
  descriptor has its own read cursor, so clients never see the back end die.
- **Back end (`phoenix-be`)**: maps one CTU core, waits on its interrupt, copies RX
  frames into the RX ring and sends frames from the TX ring. It holds no state that is
  not in shared memory or in the controller itself.
- **Supervisor**: anything that restarts the back end. `phoenix-sup` (waitpid + respawn)
  ships with the repo; HAM is the production option. The back end does its own recovery
  at start, so the supervisor needs no special logic.

## Shared memory

One object per unit, created by the front end. All indices are 64-bit, only increase,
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

At start, if `journal.seq == done` (a frame was in flight):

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
duplicated. Frames that arrive while no back end runs wait in the
FIFO (8 KiB: about 100 FD-64 frames or 500 classic-8 frames). If the restart takes longer
than the FIFO lasts, the controller's overrun flag is counted as `hw_receive_overflows`.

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

Phoenix back-end restart to serving: 2.7–3.2 ms in these runs, no core reset, FIFO contents
delivered. Every kill in "restart" costs each client an error and a reconnect, and the core
reset throws away the FIFO. The longest client-visible gap around a kill was about 8–11 ms in
every set-up that recovers (that is the restart time of a process on this VM), except one TX
gap of 108 ms in the phoenix-sup FD run, with no loss; the same run under HAM had 0.7 ms. Not
investigated; it did not repeat in the other runs [?].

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

**Negative control.** `MUTANT=1` builds `phoenix-be` with `-DPH_MUTANT_NO_RECOVERY` (no
tx_recover/rx_recover; staging is just cleared). Same settings:
rx_after_pop:401 lost 687 RX (and 6 TX duplicates), rx_before_commit:211 lost 28 RX,
tx_after_send:211 sent 28 TX frames twice (and lost 123 RX). So the harness does catch the
failures recovery exists to prevent.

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

- Real-silicon timing; QEMU sends instantly and ignores bit timing.
- Survival of a front-end crash (it is small and has no hardware access; HAM can restart it,
  but clients reconnect in that case).
- Bus-level faults (bus-off, error passive) beyond counting them.
