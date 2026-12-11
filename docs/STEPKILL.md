# Instruction-boundary kill sweep (`scripts/stepkill.sh`)

The crash-point tests ([DESIGN › Crash-point tests](DESIGN.md#crash-point-tests-scriptscrashpointssh))
kill the back end at 7 hand-picked windows. This sweep asks the stronger question: **is there any
single instruction in the back end's RX, TX or recovery path where a `SIGKILL` loses, duplicates or
corrupts a frame?** It kills the real, shipped `phoenix-be` (C, x86_64, QNX 8.0 on QEMU) once after
every instruction of each path and checks the frame every time.

## Result

Log: [`results/stepkill-20261211-103511.log`](results/stepkill-20261211-103511.log) (every kill, its PC, its source line, the verdict).

| Sweep | What is killed | K (instructions) | Kills | Lost | Duplicated | Corrupt | Trials on one path |
|---|---|---|---|---|---|---|---|
| `rx` | one RX frame, from `rx_drain` | 877 | 878 | 0 | 0 | 0 | 877/877 pairs |
| `tx` | one TX frame, from `tx_one` | 1175 | 1176 | 0 | 0 | 0 | 1175/1175 pairs |
| `rxrec-pop` | RX recovery, first kill just after the first FIFO word was popped, before it was counted | 937 | 938 | 0 | 0 | 0 | 937/937 pairs |
| `rxrec-mid` | RX recovery, first kill half way through the copy (8 words copied) | 729 | 730 | 0 | 0 | 0 | 729/729 pairs |
| `rxrec-commit` | RX recovery, first kill after the frame was published (`rx_head` moved), before the in-progress flag was cleared | 27 | 28 | 0 | 0 | 0 | 27/27 pairs |
| `txrec-journal` | TX recovery, first kill after the journal write, before the frame was sent | 202 | 203 | 0 | 0 | 0 | 202/202 pairs |
| `txrec-wire` | TX recovery, first kill with the frame seen on the bus, before `tx_done` | 205 | 206 | 0 | 0 | 0 | 205/205 pairs |
| `txrec-done` | TX recovery, first kill after `tx_done` moved | 31 | 32 | 0 | 0 | 0 | 31/31 pairs |

**4,191 kills, 0 lost, 0 duplicated, 0 corrupt.**

**Negative control** ([`results/stepkill-mutant-20261211-112916.log`](results/stepkill-mutant-20261211-112916.log)): the same sweep against a back end built
with recovery compiled out (`-DPH_MUTANT_NO_RECOVERY`) fails at **816 of 2,027** boundaries: on RX, 754 of 878 kills
lose the frame silently (`delivered=0`, lost counter unchanged); on TX, 62 of 1,149 kills send the frame
twice (`late_dups=62`). So the sweep can see the failures that recovery exists to prevent.

Every sweep ran at stride 1 (N = 0, 1, 2 … K, no gaps), with 0 drift (see the method below). In
`rxrec-pop` one frame was taken before its breakpoint could arm (`missed_arms=1`); the tool let it
finish and retried that N with the next frame, so no boundary was skipped.

## Method

`tools/phoenix-step.c` is a small debugger built on QNX's process filesystem (`/proc/<pid>/as`,
`devctl`). For one frame at a time:

1. Start `phoenix-be` held (`POSIX_SPAWN_HOLD`), attach, and set a breakpoint at the entry of the
   path: `rx_drain` (one 64-byte RX frame from the peer controller), `tx_one` (one 64-byte TX frame
   from a client through the front end), or, for the recovery sweeps, `rx_recover` / `tx_recover`.
2. Send the frame. When the back end hits the breakpoint, single-step the thread that hit it
   (`_DEBUG_RUN_STEP | _DEBUG_RUN_CURTID`) exactly **N** instructions.
3. Snapshot the shared memory and the controller's RX read pointer, then send `SIGKILL` **to that
   thread** (`SignalKill(…, tid, SIGKILL, …)`), wait for the process to die, and snapshot again.
   Any change between the two snapshots means the back end did work after the instant we meant to
   kill it at: the trial fails as `DRIFT`.
4. Start a fresh back end, let it recover, and check: the client got the frame exactly once, the
   lost counter did not move, no other frame IDs appeared, nothing was poisoned.

N runs 0, 1, 2 … K, where K is the instruction count of the whole path, measured first in a run that
is not killed. The recovery sweeps first kill the back end at a named point of the normal path
(see the table: the tool watches the shared memory and the read pointer while it steps and kills at
the first instruction where the state is reached) and then sweep every instruction of the *recovery* that the next back
end runs.

**Same path in every trial.** Each trial hashes the PC of every step it took (`path=`, and `prev=`
for the first N−1). The script checks that trial N+1's first N steps hash the same as trial N's N
steps (`PATH-CHAIN`). When that holds for every pair, the kills sit on every consecutive
instruction boundary of one execution, not on a scatter of PCs from different runs.

## What it covers, and what it does not

- **Phoenix's own instructions only.** When a step enters libc (or any shared library), the tool
  sets a breakpoint at the return address, freezes the other threads, runs the call to completion
  and counts it as one step (`libcalls_stepped_over`). A kill *inside* a libc call is not tested
  here. Calls into the PLT stubs of the executable itself are stepped and killed at.
- **User-mode boundaries only.** A kill can't land between instructions inside the kernel. A kernel
  call (`MsgReply`, `MsgReceive`, `InterruptWait`) is one step: before or after.
- **One path per sweep.** Each sweep follows one frame shape on one path (a 64-byte CAN FD frame with
  bit-rate switch; other lengths and classic frames take other branches). Branches the trials do not take are not covered. Known ones:
  the RX path learns the read-pointer unit once per shared-memory lifetime (`phoenix_be.c:294`,
  17 instructions at `0x3a20–0x3a6b` in `rpp_now`/`read_words`); the sweep runs after that, so it
  never kills there. On TX the trials always find the buffer in `TOK` from the previous frame, so
  the `TXCE` write at `phoenix_be.c:504` is always taken.
- **The process is stopped while it is stepped.** Real time does not pass inside the back end
  between steps; the peer controller, the front end and the client keep running. Timing-dependent
  branches (stall timers, retries) take the path that the stepping speed produces.
- **One VM, one controller model (QEMU's CTU CAN FD).** Real silicon may differ; see the hardware
  assumptions in [FORMAL.md](FORMAL.md#hardware-assumptions).

## A bug in the test tool, found by the tool

The first full run (`results/stepkill-20261211-082917.log`) used `kill(pid, SIGKILL)`. 14 of 4,191
kills (12 TX, 2 TX-recovery) failed the drift check: between the "before" snapshot and the process
dying, the back end had finished one whole TX frame (journal written, frame sent, `tx_done` +1).
No frame was lost or duplicated (every trial delivered exactly once), but the kill had not happened
at the logged instruction. The reason: a process-directed signal is acted on by a thread the kernel
picks. When that was not the stepped TX thread, the TX thread (real-time priority, same core) ran on
after the debugger let go, until it blocked. The tool now sends `SIGKILL` to the stepped thread
itself, checks the first kill of the recovery sweeps too, and the TX sweep went from 12 drifts to 0
(`results/stepkill-20261211-092635.log`). The earlier logs are kept.

## Run it

```bash
VM_IP=<guest ip> scripts/stepkill.sh                 # all 8 sweeps, stride 1 (about 55 min)
MUTANT=1 VM_IP=<guest ip> scripts/stepkill.sh        # negative control: expected to FAIL
SCENS=txrec TXREC_M=done VM_IP=<guest ip> scripts/stepkill.sh   # one short sweep (~35 s)
```

QNX SDP 8.0, `x86_64-pc-nto-qnx8.0.0` toolchain (qcc), QEMU x86_64 guest with two CTU CAN FD cores
on one PCI device (see [RUNNING.md](RUNNING.md)). The script copies `phoenix-step` and
`phoenix-be` to the guest and needs `sudo` there (procfs debugging of a root process).
