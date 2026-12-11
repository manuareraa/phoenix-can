# Model-checked recovery (TLA+)

Phoenix CAN claims that a back end can be killed at any instant and no frame is lost or sent
twice. We wrote that claim down as a small TLA+ model and let the TLC model checker try every
possible order of steps and kills, for small sizes.

**What this is:** model-checked for bounded sizes (up to 4 frames, up to 3 back-end kills and
2 front-end kills, see the table below). TLC looked at every reachable state of those models.
**What this is not:** a proof, or a check of the C code itself. The model is hand-written from
the C code by reading it. It could differ from the code. The table "Action to code" lists
every step so you can check the match yourself.

**The C code side** is tested separately: [STEPKILL.md](STEPKILL.md) kills the compiled back end
after every instruction of the RX, TX and recovery paths this model describes (4,191 kills, 0 lost,
0 duplicated, 0 corrupt; a build with recovery compiled out fails 816 of 2,027). The model covers
every order of steps and kills at small sizes; the sweep covers every instruction boundary of the
real binary, on one path per sweep.

Files:

- `formal/PhoenixCAN.tla`: the model (one file, plain TLA+).
- `formal/*.cfg`: one file per run: sizes, which CPU, which mutant, which properties.
- `scripts/tla.sh`: runs them all and prints PASS/FAIL.
- `docs/results/tla-20261205-165622.log`: the log of the run quoted here.

Words used below:

- **State**: one snapshot of every variable (controller, shared memory, each process).
- **Invariant**: a rule that must hold in every state. TLC stops with a trace (a step-by-step
  example) at the first state that breaks it.
- **Control**: a deliberately broken version that TLC must reject. It shows the check has teeth.
- **Mutant**: a small bug an AI wrote into the C code for our test suite (`ai/`). We re-create
  the same bug in the model and see if TLC catches it.

## What is modelled

- **The controller (CTU CAN FD)**: the RX FIFO, with its read pointer. The FIFO keeps its
  content when the back end dies. One TX buffer with its state (EMPTY, READY, TOK, ERR). The bus
  (frames actually sent). Bus errors (a frame refused, nothing sent).
- **Shared memory**: RX ring (`rx_head`, `rx_tail`, slots), the RX staging area (`st_active`,
  `st_seq`, `st_start_ptr`, `st_nwords`, staged words), `c_rx_lost`, TX ring (`tx_head`,
  `tx_done`, slots), the TX journal, `generation`, the client queue (`q`, `q_head`, `q_tail`),
  and the serving lock `be_lock`.
- **Back end, RX path**: drain loop, reading a frame word by word, publishing it to the ring,
  and the start-up recovery (`rx_recover`) with all its branches, including the FIFO flush
  (`rx_flush`), its record in shared memory (`st_flush`, `st_flush_c1`, `st_flush_n`,
  `st_flush_base`) and the start-up step that finishes a flush cut short (`rx_flush_finish`).
- **The controller's RX frame counter** `RX_FR_CTR`: frames stored in the FIFO since start.
- **Back end, TX thread**: the start-up `tx_recover`, then the normal send loop (`tx_one`).
- **Front end**: the pump (ring to client queue), delivery to one client, the client's writes
  into the TX ring, and the restart fix-up of `rx_tail`.
- **Kills**: `SIGKILL` of the back end between any two steps (then a restart that takes the
  lock again), and `SIGKILL` of the front end between any two steps (then a restart).

Each model step is one shared-memory store or one controller register access in the C code,
so a kill can land between any two of them. Where one step groups a read with the store after
it, the value read can't be changed by anyone else at that moment, so a kill between them is
the same as a kill before the step.

On "other CPUs" (Arm), reading a FIFO word is two steps: a load (pops the FIFO) and a store
(writes staging). On x86 it is one step (one `MOVS`). The model has a switch for each. We do
**not** assume one atomic "pop and store" except where we say x86.

## What is not modelled

- Heartbeats, QPLMS, timing, the watchdog. (A hang is treated like a kill.)
- The crash-loop guard (`st_drop`, snapshots, `drop_rx`, `drop_tx`), the escalation ladder,
  controller resets, the alarm, parking. Controller resets may lose RX frames; DESIGN says so
  and those losses are out of scope here. `drop_rx` flushes with the same `rx_flush` as
  `rx_recover`, so the modelled flush covers its flush; how `drop_rx` gets there is not
  modelled. `esc_reset` writes a flush record of kind `PH_FLUSH_RESET` (pending count and
  `c_rx_lost`) before `ctu_reset` and counts after it; it is not modelled. It can't use the
  counter trick: the reset clears `RX_FR_CTR`, so a frame arriving between its pending read and
  the reset is not counted. That is the same limit DESIGN already gives for any reset (frames
  on the bus during the reset are not seen).
- The hot standby as a separate process. A restart takes the same lock the same way.
- FIFO overrun, and frames arriving word by word (a frame enters the FIFO whole).
  `RX_FR_CTR` in the model never wraps and is never cleared.
- More than one client, a client that goes away, client queue overflow (`PH_FEQ`).
- Counters other than `c_rx_lost`. The layout/version check of shared memory.
- Weak memory ordering. The model is sequentially consistent (every store is seen by everyone
  at once, in program order). The C code uses release/acquire on the commit points; we did not
  check that those are enough.
- Frame contents. A frame is just its sequence number; the decoder accepts a frame only if all
  its words are staged in order.
- The real sizes: rings of 2, frames of 2 or 3 words, read pointer modulo 16. Bigger sizes were
  not checked.

## Hardware assumptions

Each is a fact about the controller or the OS that the model takes as given. [V] checked in
the project's tests or docs, [I] our reading, [?] not checked.

1. [V] On x86, one `MOVS` reads RX_DATA and stores the word to shared memory, and `SIGKILL` can't
   land in the middle of one instruction (DESIGN, "One instruction for read + store").
2. [I] Each read of RX_DATA pops exactly one word and moves the read pointer by one unit. The
   model takes the unit as known (`ptr_unit`, 1 word).
3. [I] Reading an empty FIFO returns garbage and does not move the pointer.
4. [I] `RRB` (release receive buffer) empties the FIFO and sets the read pointer to 0.
5. [?] `RX_STATUS.RXFRC` (`ctu_rx_pending`) counts frames not yet started; a frame whose first
   word was already read is not counted.
6. [I] A frame enters the FIFO whole (all its words at once).
7. [I] TX buffer state is truthful after a kill: READY means the frame may still go, TOK means
   it went out once, ERR means nothing is on the bus.
8. [I] `TXCE` (set empty) is ignored by a READY buffer; it only clears TOK/ERR/EMPTY states.
9. [I] `MsgReply` is one step: the client either got the frame or not.
10. [I] `be_lock` is a robust process-shared mutex: when its holder dies, the next locker gets
    `EOWNERDEAD`. If that locker dies before `pthread_mutex_consistent`, the mutex becomes not
    recoverable (QNX behaviour as seen by `scripts/standby.sh`; POSIX leaves it loose).
11. [V] for QEMU 8.2.2 (`hw/net/can/ctucan_core.c`, read for facts), [?] for real hardware:
    `RX_FR_CTR` goes up by one for each frame stored in the RX FIFO. `RRB` does not reset it;
    `COMMAND.RXFCRST` does, and (our reading, [I]) so does a controller reset; the code never
    uses the counter across a reset, so this does not matter for the count. If real hardware also counts frames it drops
    on overrun (or filters out), the flush only overcounts. If a core has no such counter
    (reads 0), the arrival term is 0 and the count is the old `pending + 1`.

## Properties checked

| Name | Plain meaning |
|---|---|
| `RxExactlyOnce` | The client sees accepted RX frames in order, none skipped, none invented. A repeat is allowed only right after a front-end kill between its reply and its commit (the trade DESIGN documents in "Front-end restart"). |
| `RxComplete` | When nothing can move any more, the client has every frame the controller accepted. |
| `NoWordLost` | No FIFO word ever leaves the controller without reaching staging. |
| `RxNoDupNoGarbage` | Delivered frames are good and strictly in order (the weaker Arm promise). |
| `RxCountedLoss` | When nothing can move any more, delivered + `c_rx_lost` = accepted: every lost frame is counted, none twice. Used only where no frame arrives inside the flush (exact count). |
| `RxNoSilentLoss` | When nothing can move any more, `c_rx_lost` >= frames lost ("never a silent loss", the Arm promise). Overcounting is allowed. |
| `RxOvercountExplained` | When nothing can move any more, the overcount is at most the number of known causes the run hit (a ghost counter: a frame arriving in one of the two counter read windows, or a kill right after the skip branch counted). So the model has no unexplained overcount. |
| `TxExactlyOnce` | The bus carries exactly the frames the client wrote, in order, none twice; `tx_done` never runs ahead of the bus. |
| `TxComplete` | When nothing can move any more, every write returned and every frame went out. |
| `X86NeverGuesses` | On x86, recovery never takes the "skip the frame" or "flush the FIFO" branches, and never counts a loss. |
| `EventuallyAllDone` | Liveness: if every process keeps getting turns, everything is eventually delivered and sent. |

Client write retries after a lost write reply (the client cannot know if the frame was queued)
can send a frame twice; DESIGN documents this and it is outside the ring-level property. The
model's client never loses a write reply.

## Results

Run: `scripts/tla.sh`, TLC 2.19 (tla2tools v1.7.4), Java 21, 2 workers, 1.5 GB heap.
Total time: 414 s for all 36 models (the six main models take about 6 minutes; every control,
finding, fixed and mutant model takes 1 to 20 s).

### Main models (must pass)

Sizes: NRX/NTX = frames received/written, W = words per RX frame, kills = back-end/front-end
kills allowed in one run. Rings have 2 slots. "States" = distinct states TLC explored.

| Model | CPU | Bounds | Properties | States (distinct) | Depth | Time |
|---|---|---|---|---|---|---|
| `main` | x86 | NRX 2, NTX 2, W 2, kills 2/1, 1 bus error | all RX + TX + `X86NeverGuesses` | 6,237,309 | 110 | 102 s |
| `main_rx` | x86 | NRX 4, W 3, kills 3/2 | same | 2,040,960 | 117 | 39 s |
| `main_tx` | x86 | NTX 4, kills 3/2, 2 bus errors | same | 883,859 | 123 | 16 s |
| `main_arm` | Arm | NRX 2, NTX 2, W 2, kills 1/1, 1 bus error, frames arrive at any time | `RxNoDupNoGarbage`, `RxNoSilentLoss`, `RxOvercountExplained`, TX | 3,465,497 | 111 | 64 s |
| `main_arm_quiet` | Arm | as `main_arm`, but no frame arrives inside the flush | `RxNoDupNoGarbage`, `RxCountedLoss` (exact), TX | 3,132,387 | 111 | 50 s |
| `main_liveness` | x86 | NRX 2, NTX 1, W 2, kills 1/1, 1 bus error, fair scheduling | `EventuallyAllDone` + RX/TX exactly once | 537,424 | 93 | 46 s |

Fixed flush (Arm, NTX 0, W 2; must pass):

| Model | Bounds | Properties | States (distinct) | Depth | Time |
|---|---|---|---|---|---|
| `fixed_arm_flush_race` | same model as `finding_arm_flush_race`: NRX 2, 1 kill, frames at any time | `RxNoDupNoGarbage`, `RxNoSilentLoss`, `RxOvercountExplained` | 18,665 | 62 | 2 s |
| `fixed_arm_two_kills` | same model as `finding_arm_two_kills`: NRX 2, 2 kills, no arrival inside the flush | same | 53,077 | 65 | 2 s |
| `fixed_arm_kills` | NRX 3, 3 kills, frames at any time | same | 1,131,825 | 90 | 20 s |

So, within these bounds: on x86 every accepted RX frame reaches the client exactly once and in
order, and every written TX frame goes on the bus exactly once, whatever step the kills land
on. On Arm nothing is duplicated or garbled and no loss is silent: with frames arriving at
any time the count can be high (for the reasons in "Overcount bound"), never low; with no
frame arriving inside the flush it is exact. Note on Arm: if the kill lands after a word is stored but
before `st_nwords` moves, the code can't tell that from "loaded, not stored", so it drops a
frame it actually had. That frame is counted, which is what DESIGN promises.

### Controls (must fail)

| Control | What is broken | Expected | Result | Trace in short |
|---|---|---|---|---|
| `control_naive_tx` (a) | TX recovery always resends, no journal | `TxExactlyOnce` | violated, 31-state trace | client writes frame 1; it goes out (TOK); back end killed before `tx_done` moves; restart resends it; bus = 1, 1 |
| `control_arm_read` (b) | two-step FIFO read (Arm), but we ask for exactly once | `RxExactlyOnce`/`RxComplete` | `RxComplete` violated, 31 states | header word of frame 1 loaded, kill before the store; restart sees the pointer one word ahead of staging; flushes; frame 1 never reaches the client (counted lost) |
| `control_arm_wrong_build` (b2) | Arm CPU, code built with the x86 assumption | `RxNoDupNoGarbage` | violated, 29 states | word 2 loaded, kill before the store; recovery trusts "last word already staged" and publishes a frame with a garbage word |
| `control_liveness_M02` | mutant M02 under the liveness check | `EventuallyAllDone` | violated, 52 states | the last frame stays in the FIFO forever |
| `finding_arm_flush_race` | the old flush code (`OLD_FLUSH`), Finding 1 | `RxNoSilentLoss` | violated, 24 states | see Finding 1 |
| `finding_arm_two_kills` | the old flush code (`OLD_FLUSH`), Finding 2 | `RxNoSilentLoss` | violated, 26 states | see Finding 2 |
| `overcount_arm` | none: fixed code, 2 kills, frames at any time, but we ask for an exact count | `RxCountedLoss` | violated, 31 states | the count is one high: the overcount is real, not a model artefact |

All seven are rejected, so the properties are not empty.

## Mutant table

The AI wrote two batches of mutants for the C test suite (`ai/mutants-20261205-115618.json`,
30 mutants; `ai/mutants-20261205-recheck.json`, 6). For each one: is it a bug in something the
model contains? If yes, we put the same bug in the model (`MUTANT = "Mxx"`) and ran TLC with
all properties. "OUT OF SCOPE" means the model does not contain that code, so TLC can say
nothing about it. Those are **not** counted as caught.

Batch 1 (30 mutants):

| Mutant | What the AI broke | Result | Invariant |
|---|---|---|---|
| M01 | RX ring-full test off by one | caught | `RxExactlyOnce` |
| M02 | drain leaves the last frame in the FIFO | caught | `RxComplete` |
| M03 | "published then died" check needs two frames | caught | `RxExactlyOnce` (duplicate) |
| M04 | `\|\|` for `&&`: every cut read abandoned | caught | `RxExactlyOnce` |
| M05 | resumed read one word short | caught | `RxExactlyOnce` |
| M06 | journal without the +1 | caught | `TxExactlyOnce` (resend after TOK) |
| M07 | TX ring-full check off by one | caught | `TxExactlyOnce` |
| M08 | stale journal counted as in flight | caught | `TxExactlyOnce` (`tx_done` ahead of the bus) |
| M09 | recovery does not advance `tx_done` | caught | `TxExactlyOnce` (resend) |
| M10 | escalation reset trusts buffer state | OUT OF SCOPE | escalation ladder not modelled |
| M11 | `st_active = 0` before the commit | caught | `RxExactlyOnce` |
| M12 | `tx_head` published before the slot is written | caught | `TxExactlyOnce` |
| M13 | ring slot freed before the frame is queued | caught | `RxExactlyOnce` (front-end kill loses it) |
| M14 | no beats while the ring is full | OUT OF SCOPE | heartbeat not modelled |
| M15 | TX progress check never fires | OUT OF SCOPE | heartbeat not modelled |
| M16 | beat interval 2 s | OUT OF SCOPE | timing not modelled |
| M17 | guard TX threshold off by one | OUT OF SCOPE | crash-loop guard not modelled |
| M18 | stall verdict ignored by the guard | OUT OF SCOPE | crash-loop guard not modelled |
| M19 | guard TX drop does not advance `tx_done` | OUT OF SCOPE | crash-loop guard not modelled |
| M20 | reset threshold off by one | OUT OF SCOPE | escalation ladder not modelled |
| M21 | alarm threshold off by one | OUT OF SCOPE | escalation ladder not modelled |
| M22 | stall stamp compared with wrong generation | OUT OF SCOPE | escalation ladder not modelled |
| M23 | takeover without `pthread_mutex_consistent` | caught | `RxComplete` (lock not recoverable, nobody serves; relies on assumption 10) |
| M24 | takeover not reported | OUT OF SCOPE | reporting/counters not modelled |
| M25 | serving lock not robust | caught | `RxComplete` (restart blocks forever) |
| M26 | commit before reply | caught | `RxExactlyOnce` (front-end kill loses the frame) |
| M27 | restart skips up to, not past, the last queued frame | caught | `RxExactlyOnce` (duplicate) |
| M28 | one failed reply stops later waiters | OUT OF SCOPE | one client only, replies never fail |
| M29 | layout version not checked | OUT OF SCOPE | layout check not modelled |
| M30 | staging smaller than the largest frame | caught (scaled: 1 staging word, 2-word frames) | `NoWordLost` |

Batch 1: **17 caught, 0 not caught, 13 out of scope.** Of the 17 the model can express, TLC
catches all 17.

Batch 2 (re-check, 6 mutants):

| Mutant | Same bug as | Result | Invariant |
|---|---|---|---|
| M13r | M13 (re-expressed around a crash point) | caught | `RxExactlyOnce` |
| M26r | M26 (re-expressed around a crash point) | caught | `RxExactlyOnce` |
| M27 | M27 | caught | `RxExactlyOnce` |
| M28 | M28 | OUT OF SCOPE | one client only |
| M12 | M12 | caught | `TxExactlyOnce` |
| M10 | M10 | OUT OF SCOPE | escalation ladder |

Batch 2: **4 caught, 0 not caught, 2 out of scope.** M13r and M26r are the same model change
as M13 and M26 (the crash-point hook in the C code has no model meaning), so they reuse
`mutant_M13.cfg` and `mutant_M26.cfg`.

Mutants of the flush fix (ours, written while fixing; not from the AI):

| Mutant | What it breaks | Result | Invariant |
|---|---|---|---|
| M31 | reads `RX_FR_CTR` after the pending count | caught, 31 states | `RxNoSilentLoss` (a frame arriving between the two reads is missed) |
| M32 | `c_rx_lost += lost` instead of `base + lost` | caught, 39 states | `RxOvercountExplained` (a kill before the record is cleared counts the flush twice) |
| M33 | no `st_flush` flag before the `RRB` | caught, 29 states | `RxNoSilentLoss` (Finding 2 comes back) |

Each mutant's trace is in the log. Some readings of them: M03 republishes a frame that was
already in the ring; M08 marks the next frame done after a kill though it was never sent; M13 and M26
lose a frame when the front end is killed between the two swapped stores; M25 leaves the
dead holder's lock held forever.

## Findings

These come from modelling the code. Both are now **fixed in the C code** (see "The fix"
below); the old code is kept in the model behind `OLD_FLUSH = TRUE`, and the two `finding_*`
models run it to show that the findings still reproduce there. Both are on the Arm
path (`PH_READ_STORE_ATOMIC = 0`), which the build does not target today (x86_64 only). They
break DESIGN's Arm promise "counted, never silently dropped" in "RX exactly once on other
CPUs". On x86 the model never reaches this code (`X86NeverGuesses` holds), but see the note.

**Finding 1 (fixed): a frame that arrives during the recovery flush was lost without being counted.**
`finding_arm_flush_race` (old code), one kill, 24-state trace. In the old `rx_recover`
(phoenix_be.c 323-326 before the fix):

```c
unsigned pending = ctu_rx_pending(b->core);
ctu_wr(b->core, CTU_COMMAND, CTU_CMD_RRB);
...
atomic_fetch_add(&s->c_rx_lost, pending + 1);
```

The trace: frame 1 arrives. The back end loads its header word and is killed before the store.
The restart sees the pointer one word ahead of staging with nothing staged, so it takes the
flush branch. It reads `pending` = 0 (frame 1 is already started). Now frame 2 arrives. `RRB`
throws away frames 1 and 2. `c_rx_lost` goes up by 1. Two frames lost, one counted. The window
is two register accesses wide, but a bus does not wait for the back end. One way out: discard
frames by reading them (one header, skip its words, count one) instead of `RRB`, so every
discarded frame is counted.

**Finding 2 (fixed): a second kill inside the flush lost frames uncounted.**
`finding_arm_two_kills` (old code), two kills, no frame arriving in the window, 26-state trace. The kill
lands after `RRB` (line 324) and before the `c_rx_lost` update (line 326); a `logf_` call
(a file write) sits between them, so the window is not tiny. The next start finds
`st_active` still 1 and the read pointer back at 0. In the model `st_start_ptr` was 0, so
"pointer moved by 0 = nwords 0" looks like "nothing staged", and recovery clears staging: two
frames gone, zero counted. On real hardware `st_start_ptr` is arbitrary, so the second
recovery may instead flush an empty FIFO and count 1: still an undercount. One way out: add
`pending + 1` to `c_rx_lost` (or note "flushing" in shared memory) before `RRB`.

Note: DESIGN ("[?] One 'RX state unclear, flushed FIFO' event", stress results) reports the
flush branch running once on x86, during FIFO overflow. Overflow is outside this model, so
the model can't explain that event, but it means the flush code can run on x86 too, and then
both windows applied. The same "read pending, then reset" pattern was in `drop_rx` and
`esc_reset`; both now use the fix below (not modelled; see "What is not modelled").

**The fix** (phoenix_be.c `rx_flush`, `rx_flush_count`, `rx_flush_finish`, 287-344; shared
memory layout version 8 with four new fields). The flush now reads, in this order: `c1 =
RX_FR_CTR`, `p1 = pending`, then writes a record to shared memory (`st_flush_c1 = c1`,
`st_flush_n = p1 + 1`, `st_flush_base = c_rx_lost`, then `st_flush = PH_FLUSH_RRB`), then `RRB`,
`p2 = pending`, `c2 = RX_FR_CTR`, and stores `c_rx_lost = base + n + max(0, (c2 - c1) - p2)`
before clearing the record. Frames that arrived during the flush are `c2 - c1`; the `p2` still
in the FIFO were not lost. That closes Finding 1. A start that finds `st_flush` set (Finding 2)
repeats `RRB` (harmless) and finishes the count from the record and the current counter, before
anything else reads the FIFO. If the controller was reset meanwhile it counts `n` from the
record. The count is *stored* as base + lost, not added, so finishing a flush twice can't count
it twice; this is safe because only the RX/main thread writes `c_rx_lost`. The flush count is
in `c_rx_lost` before the `logf_`, so no file write sits inside the window any more.

The read order matters. With `c1` before `p1` and `p2` before `c2`, a frame arriving between
the two reads of a pair is seen by both and counted twice (an overcount). The other order
undercounts; mutant `M31` (`c1` read after `p1`) shows TLC catches that.

**Overcount bound.** The count is never low (`RxNoSilentLoss`) and, in the model, is high only
for these reasons (`RxOvercountExplained`):

- A frame arriving between `c1` and `p1`, or between `p2` and `c2`: +1 each. Each window is two
  register reads, so without preemption at most 1 frame per window; if the process is
  preempted there, every frame arriving meanwhile counts once extra.
- A kill right after the skip branch's `c_rx_lost++` and before `st_active = 0` (this was
  already so before the fix): the restart counts that frame again.

Not in the model, from reading the code:

- Real hardware, if `RX_FR_CTR` also counts frames the FIFO did not keep (overrun, maybe
  filtered frames): those count as lost too. Not checked against the datasheet.
- A `PH_FLUSH_RESET` record whose reset never happened (killed before `ctu_reset`), or an
  escalation reset that failed: its `n` frames are counted though they may still be in the FIFO.
- `c_esc_rx_lost` (a statistic, not the loss count) can be bumped twice on a kill.

The `overcount_arm` model (two kills, frames arriving at any time) confirms that the exact
count `RxCountedLoss` does not hold with arrivals; `main_arm_quiet` confirms it does when no
frame arrives in the windows.

**Still open (found while fixing, not fixed):**

- `read_words`'s drop branch (phoenix_be.c 250-253) clears `st_active` and `st_drop` before
  `c_rx_lost++`. A kill between them loses one count (an undercount; the code comment says so).
  Counting first would turn it into an overcount: a restart with all words read only re-runs
  the drop branch. Not modelled (the crash-loop guard is out of scope).
- A kill inside `esc_reset` after the reset leaves its TX in-flight handling and the snapshot
  undone (already so before the fix).

**Minor (from reading the code, not modelled):** if the controller counts the read pointer in
words and the very first frame's read is cut before `ptr_unit` is learned, `rx_recover` uses
the default unit 4, and takes the flush branch where it could have resumed. That is a counted
loss, not a silent one.

**What was fine.** Everything else we expected to hold did hold: the x86 RX and TX paths with
up to 3 back-end kills and 2 front-end kills, the front-end restart fix-up, the TX journal.

## Action to code

Line numbers are for the files in this repo at the time of writing
(`src/phoenix_be.c`, `src/phoenix_fe.c`).

| Model action | What it stands for | File: function (lines) |
|---|---|---|
| `HwRx` | a frame arrives in the RX FIFO | controller |
| `HwSend`, `HwErr` | a READY TX buffer goes out (TOK) or is refused (ERR) | controller |
| `BeAcquire` | take `be_lock`; `EOWNERDEAD` then `pthread_mutex_consistent` | be: `be_acquire` (778-793, 786-788) |
| `BeGen` | `generation++` | be: `be_run` (816) |
| `BeRecDecide` | read staging and read pointer, pick a branch | be: `rx_recover` (346-366) |
| `BeRecFix` | x86: `st_nwords = consumed`, resume | be: `rx_recover` (367-372) |
| `BeSkip`, `BeSkipCount`, `BeSkipClr` | Arm: skip the rest of the cut frame, `c_rx_lost++`, `st_active = 0` | be: `rx_recover` (374-380) |
| `BeFlushPend`, `BeFlush`, `BeFlushCount`, `BeFlushClr` | old code only (`OLD_FLUSH = TRUE`): `pending`, `RRB`, `c_rx_lost += pending + 1`, `st_active = 0` | old `rx_recover` (323-327 before the fix) |
| `BeFlC1`, `BeFlP1` | `c1 = RX_FR_CTR`, `p1 = ctu_rx_pending()` | be: `rx_flush` (313, 314), from `rx_recover` (383) |
| `BeFlRec` | `st_flush_c1 = c1`, `st_flush_n = p1 + 1`, `st_flush_base = c_rx_lost` (one step: no one else writes these) | be: `rx_flush` (315-317) |
| `BeFlFlag` | `st_flush = PH_FLUSH_RRB`, fence | be: `rx_flush` (318-319) |
| `BeFlRRB` | `RRB` | be: `rx_flush_count` (298) |
| `BeFlP2`, `BeFlC2` | `p2 = ctu_rx_pending()`, `c2 = RX_FR_CTR`, arrivals = `c2 - c1` | be: `rx_flush_count` (299, 300) |
| `BeFlCount` | `c_rx_lost = base + n + max(0, arrivals - p2)` | be: `rx_flush_count` (301-302) |
| `BeFlClrA`, `BeFlClrF` | `st_active = 0` (and `st_drop = 0`), `st_flush = PH_FLUSH_NONE` | be: `rx_flush_count` (303-305) |
| `BeRecDecide` with `st_flush = 1` | a start finds a flush cut short: finish it (repeat `RRB`, count) | be: `rx_flush_finish` (325-332), from `be_run` (861) |
| `BeServe` | recovery done, start the TX thread | be: `be_run` (866, 894) |
| `BeCheck` | `while (ctu_rx_pending() > 0)`, `st_seq = rx_head` | be: `rx_drain` (273-274) |
| `BeS2`, `BeS3`, `BeS4` | `st_start_ptr = rpp`, `st_nwords = 0`, `st_active = 1` | be: `rx_drain` (275-278) |
| `BePop` | x86: one `MOVS` pops a word into staging | be: `pop_word` (200-207), `read_words` (232) |
| `BePopLoad`, `BePopStore` | Arm: load from RX_DATA, then store to staging | be: `pop_word` (208-210), `read_words` (232) |
| `BeCount` | `st_nwords = i + 1`; on word 0, total from the header | be: `read_words` (235, 239-245) |
| `BePublish` | decode; wait while the ring is full; take `head` | be: `read_words` (258-261), `publish` (173-182) |
| `BeSlot` | write the ring slot | be: `publish` (183-185) |
| `BeCommit` | `rx_head = head + 1` (the commit point) | be: `publish` (187) |
| `BeClear` | `st_active = 0` | be: `publish` (189) |
| `BeP11` | only for mutant M11 | - |
| `TxGo` | TX thread wakes on `tx_go` | be: `tx_thread` (495) |
| `TxRec0`, `TxRecWait`, `TxRecDone` | read journal and `tx_done`; wait for the buffer; TOK means mark done | be: `tx_recover` (453-469) |
| `TxPick`, `TxRead` | `done = tx_done`, wait for work, read the slot | be: `tx_thread` (503-512) |
| `TxState`, `TxClear` | read TX state; `TXCE` if not EMPTY | be: `tx_one` (436-437) |
| `TxFill` | `ctu_fill` (fails unless EMPTY) | be: `tx_one` (438) |
| `TxJournal` | `tx_journal = (seq << 4) \| (buf + 1)` | be: `tx_one` (440) |
| `TxCommand` | `TXCR`: buffer becomes READY | be: `tx_one` (442) |
| `TxWait` | wait until not READY; ERR means try again | be: `tx_one` (443-447), `tx_wait` (417-426) |
| `TxDone` | `tx_done = seq + 1` | be: `tx_one` (448) |
| `FeStart` | restart fix-up: `rx_tail = max(rx_tail, q[q_head-1].seq + 1)` | fe: `fe_run` (366-372) |
| `FePump` | read `rx_tail`, `rx_head` | fe: `pump_once` (177-178) |
| `FeQueue` | write the client-queue slot | fe: `pump_once` (185-187) |
| `FeQHead` | `q_head++` | fe: `pump_once` (188) |
| `FeRxTail` | `rx_tail++` (frees the ring slot) | fe: `pump_once` (190) |
| `FeDeliver`, `FeReply`, `FeCommit` | read `q_tail`; `MsgReply`; `q_tail++` | fe: `deliver` (161-172) |
| `FeWrite`, `FeTxSlot`, `FeTxHead`, `FeTxReply` | ring-full check; write slot; `tx_head++`; return to client | fe: `enqueue_tx` (217-226) |
| `BeCrash`, `FeCrash` | `SIGKILL` (any step), then restart | - |

## How to run it

1. Get Java 11 or newer.
2. Get `tla2tools.jar` v1.7.4 from the official release:
   <https://github.com/tlaplus/tlaplus/releases/tag/v1.7.4>.
3. Put it at `formal/tla2tools.jar`, or set `TLA2TOOLS=/path/to/tla2tools.jar`.
4. Run `scripts/tla.sh` (everything, a few minutes) or `scripts/tla.sh mutant_M03 main_tx`
   (only models whose name contains one of the words).

The script caps memory (2 GB with `systemd-run` when it is there, 1.5 GB Java heap, 2 workers).
It prints PASS/FAIL per model and writes the full TLC output, with traces, to
`logs/tla-<time>.log`. It exits non-zero if anything fails.
