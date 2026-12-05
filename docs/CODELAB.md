# Make a QNX 8.0 driver survive its own crash: exactly-once restart

| | |
|---|---|
| **Time** | about 65 minutes for steps 0 to 8; the appendix (privilege drop, needs your own target) adds 5 |
| **Level** | intermediate: you write C and know what a process and shared memory are. No CAN or driver experience needed |
| **You build** | a back end that a crash at any instruction cannot make lose or repeat a request, restarted by QPLMS |
| **Tested on** | QNX SDP 8.0, QEMU x86_64 target, Ubuntu 24.04 host (December 2026) |

Phoenix ([README](../README.md)) is a CAN FD driver that can be killed at any instruction and comes
back in a few milliseconds with no frame lost or sent twice. The pattern behind it works for any
driver whose device keeps state when the driver dies: a CAN or UART controller with FIFOs, a DMA
engine, a motor controller with a command register. In this codelab you build that pattern yourself
on a small, hardware-free template, break it on purpose, fix it, and prove the proof can fail.

**What you'll learn**
- keep a driver's state in shared memory so that it outlives the process;
- journal a side effect, and after a crash **ask the device** whether it happened;
- restart the driver with QNX's Process Launch and Monitor Service (QPLMS), with a heartbeat that means progress;
- write a negative control: a test run that must fail, so you know the test can see the bug.

**What you'll need**
- QNX SDP 8.0 on a Linux host. A free non-commercial licence is available; see QNX's codelab
  [Get a Free Non-Commercial QNX 8.0 License](https://qnx.github.io/codelabs/get-non-commercial-qnx-license).
- A QNX 8.0 x86_64 target you can reach with `ssh` without a password, as root or as a user with
  passwordless `sudo`. A QEMU image made with `mkqnximage` works. (The template has no hardware, so
  any x86_64 QNX 8.0 target will do; on aarch64 build with `ARCH=aarch64le` and copy from `build/aarch64le`.)
- This repository, cloned on the host.

You do **not** need to change the target's security policy for steps 0 to 8. The appendix does, and is optional.

## The pieces

| file | what it is | Phoenix's version |
|---|---|---|
| [`template/exercise/rs_be.c`](../template/exercise/rs_be.c) | **your file**: the back end, with two TODO blocks | `src/phoenix_be.c` |
| [`template/rs_be.c`](../template/rs_be.c) | the finished back end (the answer) | |
| [`template/rs_state.h`](../template/rs_state.h), [`rs_state.c`](../template/rs_state.c) | the state that outlives the back end | `include/phoenix_shm.h`, `src/phoenix_shm.c` |
| [`template/rs_fakedev.h`](../template/rs_fakedev.h) | a stand-in device whose state outlives the driver; it also counts how many times each request took effect (the test oracle) | the CTU CAN FD controller |
| [`template/rs_client.c`](../template/rs_client.c) | producer and checker | `src/phoenix_fe.c`, `tools/phoenix-harness.c` |
| [`template/rs.plms`](../template/rs.plms) | QPLMS: restart and hang watchdog | `config/phoenix.plms` |
| [`scripts/codelab.sh`](../scripts/codelab.sh) | builds your back end, runs one step on the target, prints PASS or FAIL | |

`scripts/codelab.sh <step> -s` runs any step with the finished back end, so you can see what PASS
looks like before you write anything. Every run logs to `logs/codelab-<step>-<time>.log`.

---

## Step 0. Set up and run the smoke test (10 min)

**Goal:** the template builds, reaches your target and runs with no faults.

```bash
export QNX_SDP=~/qnx800          # the folder that holds qnxsdp-env.sh
export VM_IP=192.168.122.146     # your target
export VM_USER=root SUDO=        # or VM_USER=<user> with passwordless sudo, and leave SUDO unset
scripts/codelab.sh 0
```

**Expect:**
```
RESULT template sent=1500 done=1500 lost=0 duplicated=0 bad=0 unknown=0 restarts=0 rec_done=0 rec_reissued=0 rec_stale=0
PASS no faults: every request took effect exactly once
```

**If not:** `qnxsdp-env.sh not found`: set `QNX_SDP`. `copy` fails: check `ssh $VM_USER@$VM_IP true`
works with no password prompt. `rs-be: /rs-state0 not there`: the client did not run first; the script
does this for you, so run it again and read the log.

## Step 1. Look at the state that must survive (5 min)

**Goal:** know what a new back end needs in order to carry on where a dead one stopped.

Open [`template/rs_state.h`](../template/rs_state.h). Everything the back end knows lives in one
struct in shared memory, `/rs-state0`, never in its own heap:

- a **fixed header** (magic, layout version, size). A new build checks it and **refuses** an object
  made by an incompatible build. It never wipes it, because wiping the state on restart would throw
  away exactly what a restart must keep;
- the **work**: a ring of requests, `head` (the producer appends) and `done` (the back end completes);
- the **journal**: one word, the request the back end was in the middle of. You will use it in step 4.

Rules that make this work: plain data only (no pointers; each process maps the object at its own
address); process-shared semaphores are fine; and **the back end never creates the object**, it only
opens it. The producer (`rs-client -i`, in Phoenix the front end) creates it. A back end that
created it on start-up would wipe it on every restart.

Two more rules in [`template/exercise/rs_be.c`](../template/exercise/rs_be.c) `main`: it opens the
device with `rs_dev_map(0)`, **without resetting it** (drivers usually reset on start-up, which throws
away the device's state); and in Phoenix, clients only ever talk to a front end that never touches the
hardware, so the back end is the part that is allowed to die.

## Step 2. Read the serve loop (5 min)

**Goal:** see the side effect that a crash can interrupt.

In `main`, step 5, the back end takes each request from the ring, hands it to the device
(`rs_dev_issue`) and then advances `done`. The `cp(...)` calls are crash points: with
`RS_CRASH=after_issue:150` the back end SIGKILLs itself the 150th time it passes `cp(CP_AFTER_ISSUE)`.
No signal handler, no clean-up: as abrupt as a crash gets.

Ask yourself: if the process dies **after** `rs_dev_issue` but **before** `done` moves, what does
the next back end do with that request?

## Step 3. Break it (5 min)

**Goal:** see the bug with your own eyes.

```bash
scripts/codelab.sh 3
```

The script restarts the back end with a plain shell loop (`while ...; do ./rs-be-ex; done`) while
it kills itself after every 150th side effect.

**Expect** about one duplicate per restart:
```
RESULT template sent=1500 done=1500 lost=0 duplicated=10 bad=0 unknown=0 restarts=10 ...
PASS the crashes show the bug: requests done twice
```

The new back end saw `done` not yet advanced and sent the request again. On a CAN bus that is a frame
sent twice; on a motor controller, a command applied twice. A driver that resets its device and
starts clean has the opposite bug: it loses what was in flight.

## Step 4. Journal the side effect (10 min)

**Goal:** make it possible to know which request was in flight.

In `template/exercise/rs_be.c`, fill in the two `TODO (codelab step 4)` lines in the serve loop so
that it reads:

```c
atomic_store(&s->journal, done + 1);      // 1. say what you are about to do
rs_dev_issue(d, &s->ring[done % RS_RING]);// 2. the side effect
atomic_store(&s->done, done + 1);         // 3. count it
atomic_store(&s->journal, 0);             // 4. clear
```

(The `+ 1` keeps 0 free to mean "empty".) Now, at any instant, at most one request is uncertain:
the journaled one. Run `scripts/codelab.sh 3` again: still duplicates. The journal only records;
nothing reads it yet.

## Step 5. Recover by asking the device (15 min)

**Goal:** exactly once through crashes in every window.

Fill in `recover()` (the `TODO (codelab step 5)` block). It runs once at start-up and makes **one
decision** about the journaled request `seq`:

| where the last back end died | what the new one finds | what it must do |
|---|---|---|
| after 1, before 2 | journal set, device says **not** done | resend it |
| after 2, before 3 | journal set, device says **done** | count it (`done = seq + 1`), do **not** resend |
| after 3, before 4 | `seq < done` | nothing: only the clear was missed |

The device answers "did request `seq` take effect?" through `rs_dev_done(d, seq)`. Never assume.
Count each branch in `c_rec_reissued`, `c_rec_done` or `c_rec_stale`, honour the `naive` flag
(step 6 uses it: when it is set, skip the device check), and clear the journal at the end.

```bash
scripts/codelab.sh 5
```

**Expect** three PASS lines, one per crash window, each with a different branch counter:
```
RESULT template sent=1500 done=1500 lost=0 duplicated=0 bad=0 unknown=0 restarts=10 rec_done=0 rec_reissued=10 rec_stale=0
PASS after_journal: exactly once across 10 restarts, recovery took the rec_reissued branch
RESULT template sent=1500 done=1500 lost=0 duplicated=0 bad=0 unknown=0 restarts=10 rec_done=10 rec_reissued=0 rec_stale=0
PASS after_issue: exactly once across 10 restarts, recovery took the rec_done branch
RESULT template sent=1500 done=1500 lost=0 duplicated=0 bad=0 unknown=0 restarts=9 rec_done=0 rec_reissued=0 rec_stale=9
PASS after_done: exactly once across 9 restarts, recovery took the rec_stale branch
```
(Copied from a real run on the QNX 8.0 target. The restart count can differ by one: the last request
can finish before the 150th pass of the window comes round.)

Before you fill in `recover()`, the same step fails in all three windows. This is the real output
from the unsolved exercise:
```
RESULT template sent=1500 done=1500 lost=0 duplicated=10 bad=0 unknown=0 restarts=10 rec_done=0 rec_reissued=0 rec_stale=0
FAIL after_issue: exactly once across 10 restarts, recovery took the rec_done branch
```
(after_journal and after_done also FAIL, with 0 duplicates, because no recovery branch is counted.)

**If not:** `duplicated>0` in after_issue: you resend without asking the device. `lost>0` in
after_journal: you skip the journaled request instead of resending it. Compare with the answer:
`diff template/exercise/rs_be.c template/rs_be.c`.

The device must be able to answer the question. The CTU CAN FD controller answers through its TX
buffer status register ("TX OK" means the frame left). **If your device cannot answer, you cannot get
exactly-once through a crash**: you get at-least-once (resend) or at-most-once (drop), and you should
say which. Phoenix also handles the receive direction, which is harder (a frame read word by word when
the back end dies); see [DESIGN.md › RX](DESIGN.md#rx-exactly-once-on-other-cpus).

## Step 6. Prove the test can fail (5 min)

**Goal:** a negative control. A test that cannot fail proves nothing.

```bash
scripts/codelab.sh 6
```

`RS_NAIVE=1` turns off the device check in your `recover()` and replays the step 3 crashes.

**Expect:**
```
RESULT template sent=1500 done=1500 lost=0 duplicated=10 ...
PASS without the device check, the same crashes duplicate requests
```

If this shows `duplicated=0`, either your `recover()` ignores `naive`, or the test cannot see the bug
your fix prevents, and the PASS lines in step 5 mean nothing. Phoenix runs the same kind of control
for each of its 7 crash points (`scripts/crashpoints.sh`, recovery compiled out).

## Step 7. Let QPLMS restart it, and catch a hang (10 min)

**Goal:** a real supervisor instead of the shell loop, and a heartbeat that catches a back end that
is alive but stuck.

Read [`template/rs.plms`](../template/rs.plms): restart at once, forever (`repair = "RESTART"`,
`wait_time = 0`), and kill and restart when the heartbeat stops (`monitor`: 100 ms interval, 2
misses). Then read `hb_beat` in your back end: it calls `fsp_plms_WatchdogHeartbeat` **only after
progress, or when there is nothing to do**. A beat from a separate timer thread would only prove the
timer thread is alive.

```bash
scripts/codelab.sh 7
```

`RS_HANG=after_issue:400` makes the back end spin forever in that window every 400th request. Only
the watchdog can tell. The script runs `plms` with a copy of `rs.plms` that has no security type.

**Expect:**
```
RESULT template sent=1500 done=1500 lost=0 duplicated=0 bad=0 unknown=0 restarts=3 rec_done=3 ...
PASS every hang caught and recovered, exactly once
```

Each hang costs about 200 ms (two missed 100 ms intervals; 100 ms is QPLMS's documented minimum). A
false trip costs one restart, and after steps 1 to 5 a restart loses nothing, so the watchdog can be
aggressive. A real driver also needs a crash-loop guard for an input that crashes every back end that
touches it (Phoenix: [poison frames](DESIGN.md#poison-frames-the-crash-loop-guard)).

**Try it:** move the `hb_beat()` call into a thread that beats every 20 ms whatever the loop does,
and run step 7 again. The hangs are no longer caught and the client times out. Put it back.

## Step 8. Clean up, and what you covered (2 min)

```bash
ssh $VM_USER@$VM_IP "${SUDO-sudo} slay -f plms rs-be rs-be-ex; ${SUDO-sudo} rm -f /dev/shmem/rs-state0 /dev/shmem/rs-dev0 /tmp/rs-*"
```

You built a back end that:
- keeps all of its state in one versioned shared-memory object that it never creates or wipes;
- opens its device without resetting it;
- journals each side effect and, after a crash, asks the device instead of guessing;
- is restarted by QPLMS, with a heartbeat that means progress;
- has a test that kills it in every window **and** a control showing that test can fail.

**Final challenge.** (a) Let two requests be in flight on the device at once: keep one journal entry
per slot (Phoenix journals `(seq << 4) | (buf + 1)` per TX buffer). (b) Make the device unable to answer
`rs_dev_done`, choose at-least-once or at-most-once, and change the checks to prove the one you chose.

**Where to go next**
- The full driver: Phoenix's `src/phoenix_be.c`, with the resource manager clients open in
  `src/phoenix_fe.c`, interrupts (drain the FIFO before the first wait, since an edge may have fired
  while no back end was running), an [escalation ladder](DESIGN.md#escalation-ladder-when-a-restart-is-not-enough)
  for a device that is genuinely stuck, and live update.
- How the pattern feeds a safety argument, and what it does not claim: [SAFETY.md](SAFETY.md).

---

## Appendix (optional, needs your own target). Drop privilege after set-up (5 min)

Set-up may need hardware abilities (I/O privity, an interrupt, a physical memory range); serving
needs none. Under a QNX security policy a typed process cannot give up abilities its type grants, so
the back end switches to a derived type: `secpol_transition_type(NULL, NULL, 0)` moves `rs_be_t` to
`rs_be_run_t` ([`rs-secpol.txt`](../template/rs-secpol.txt)), then checks that `ThreadCtl(_NTO_TCTL_IO)`
now fails **and** that it worked before the switch. With no policy it denies and locks the io ability
instead; that is what you saw in steps 0 to 7 (`no type change ... io ability denied and locked`).

[`scripts/template.sh`](../scripts/template.sh) runs the full test (8 cases, 6000 requests each,
including random outside kills and a refused incompatible object) under the template's own policy.
**It replaces the target's security policy while it runs** and pushes Phoenix's policy back at the
end, so only run it on a target you own. Expect `PASS 7: all ... back-end starts switched to
rs_be_run_t ... and found I/O privity refused`.
