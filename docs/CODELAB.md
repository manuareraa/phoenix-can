# Codelab: make your own QNX driver restartable

Phoenix is one driver. The pattern behind it works for any driver whose device keeps state when the
driver dies: a CAN or UART controller with FIFOs, a DMA engine, a motor controller with a command
register. This codelab walks through the pattern using the small, hardware-free template in
[`template/`](../template). The template builds with the rest of the repository and is tested on QNX
8.0 by [`scripts/template.sh`](../scripts/template.sh). Each step names the matching code in Phoenix,
the full worked example.

| file | what it is | Phoenix's version |
|---|---|---|
| [`template/rs_state.h`](../template/rs_state.h), [`rs_state.c`](../template/rs_state.c) | the state that outlives the back end | `include/phoenix_shm.h`, `src/phoenix_shm.c` |
| [`template/rs_be.c`](../template/rs_be.c) | the restartable back end (under 200 lines) | `src/phoenix_be.c` |
| [`template/rs_fakedev.h`](../template/rs_fakedev.h) | a stand-in device whose state outlives the driver; also the test oracle | the CTU CAN FD controller |
| [`template/rs_client.c`](../template/rs_client.c) | producer and checker | `src/phoenix_fe.c` (resource manager), `tools/phoenix-harness.c` |
| [`template/rs.plms`](../template/rs.plms) | QPLMS: restart and hang watchdog | `config/phoenix.plms` |
| [`template/rs-secpol.txt`](../template/rs-secpol.txt) | least-privilege policy | `config/phoenix-secpol.txt` |

Build: `source ~/qnx800/qnxsdp-env.sh && make build/x86_64/rs-be build/x86_64/rs-client`.
Run the tests: `VM_IP=<target> scripts/template.sh`.

## Step 1. Split what clients see from what can crash

Clients must never hold a connection to the process that dies. In Phoenix, `phoenix-fe` is the
resource manager clients open (`/dev/can0/rx0`). It never touches hardware, so it has little reason to
crash. `phoenix-be` owns the controller and is the part that is allowed to die. The two share one
memory object.

In the template, `rs-client` stands in for the front end: it writes requests into shared memory and
never talks to `rs-be` directly. When you build a real driver, start from `src/phoenix_fe.c`. It shows
the resource-manager side, including private devctls and a front-end restart that clients notice
(Phoenix does not claim that one is invisible).

## Step 2. Put every piece of state in one versioned shared-memory object

Ask yourself what a brand-new process needs to carry on exactly where the dead one stopped. All of
that goes into one struct in shared memory (`struct rs_state`). Nothing stays only in the back end's
heap. Rules:

- **Fixed header first:** magic, layout version, layout size. A new build reads the header before it
  trusts anything else, and `rs_state_open` **refuses** an object made by an incompatible build. It
  never wipes it, because wiping the state on restart would throw away exactly what a restart must
  keep. Phoenix uses the same check before a live update (`ph_shm_check`). Test case 8 checks the
  refusal. A refusing back end waits 1 s before it exits, so QPLMS doesn't restart it in a tight loop.
- **Plain data only:** no pointers (each process maps the object at its own address) and no
  per-process handles. Process-shared semaphores (`sem_init(..., 1, 0)`) are fine and survive the
  restart.
- **The back end never creates the object.** The producer, or the front end in Phoenix, creates it.
  The back end only opens it (`rs_state_open`), and waits up to 5 s for it to appear and for its
  creator to finish it (the magic is written last).

## Step 3. Don't reset the device on start-up

Drivers usually reset their controller when they start. That throws away every frame in its FIFO and
the answer to "did the last command take effect?" A restartable back end opens the device **as it
is**. The template's `rs_dev_map(0)` maps the device without clearing it. Phoenix's `ctu_open_flags`
leaves an enabled CTU core alone; only a first start, or the escalation ladder, resets it.

The one exception is a device that is genuinely stuck. Restarting won't fix it, because the new back
end inherits the stuck state. Phoenix handles this with an
[escalation ladder](DESIGN.md#escalation-ladder-when-a-restart-is-not-enough): restart, then reset,
then raise an alarm.

## Step 4. Bracket every side effect with a journal, and ask the device after a crash

The hard part is a request that was in flight when the back end died. Was it done or not? Guessing
"no" and resending gives a duplicate. Guessing "yes" loses it. The pattern (`rs_be.c`, step 5 in
`main`) is:

```
journal = seq + 1      // 1. say what you are about to do, before doing it
device(seq)            // 2. the side effect (not idempotent)
done = seq + 1         // 3. count it
journal = 0            // 4. clear
```

At any instant at most one request is uncertain: the journaled one. On start-up, `recover()` makes one
decision about it:

| where the last back end died | what the new one finds | what it does |
|---|---|---|
| after 1, before 2 | journal set, device says **not** done | resend |
| after 2, before 3 | journal set, device says **done** | count it, don't resend |
| after 3, before 4 | journal seq < done | nothing (only the clear was missed) |

The device must be able to answer "did seq take effect?" The CTU CAN FD controller answers through
its TX buffer status register: "TX OK" means the frame left. The template's fake device keeps a
record per request (`rs_dev_done`). If your device cannot answer this, you can't get exactly-once
through a crash. You get at-least-once (resend) or at-most-once (drop), and you should say which.

Phoenix also handles the receive direction, which is harder: a frame being read word by word from the
FIFO when the back end dies. It uses a staging area plus the FIFO's own read pointer. One x86 `MOVS`
per word makes each word's read and store atomic with respect to a kill, so this part is x86 only
([why](DESIGN.md#rx-exactly-once-on-other-cpus)).

## Step 5. Let QPLMS restart it, and make the heartbeat mean progress

[`rs.plms`](../template/rs.plms) tells QPLMS (`plms`) to restart the back end at once, forever
(`repair = "RESTART"`, `max_tries = 2147483647`, `wait_time = 0`). It also kills and restarts the back
end when its heartbeat stops (`monitor`: 100 ms interval, 2 misses). The back end calls
`fsp_plms_WatchdogHeartbeat` **only when it has made progress or has nothing to do**. A beat from a
separate timer thread would only prove that the timer thread is alive. Phoenix's `hb_beat` beats only
while both its RX loop and its TX thread are moving.

A false watchdog trip costs one restart, and with steps 2 to 4 a restart loses nothing. So the
watchdog can be aggressive. A real driver also needs a crash-loop guard for an input that crashes it
on every start (Phoenix: [poison frames](DESIGN.md#poison-frames-the-crash-loop-guard)).

## Step 6. Drop privilege after set-up

Set-up may need hardware abilities: I/O privity, an interrupt, a physical memory range. Serving needs
none. Under a QNX security policy, a typed process cannot give up abilities its type grants
(`procmgr_ability` can't remove them), so the back end switches to its derived type:
`secpol_transition_type(NULL, NULL, 0)` moves `rs_be_t` to `rs_be_run_t`
([`rs-secpol.txt`](../template/rs-secpol.txt): `derive_type rs_be_t run rs_be_run_t`). After the
switch it proves the drop worked: `ThreadCtl(_NTO_TCTL_IO)` must now fail, and it checks that the
same call succeeded before the switch, so the test can't pass just because the ability was never
granted. I/O privity is per thread, so `rs_be.c` asks from a short-lived probe thread. With no policy, it denies
and locks the io ability instead. Every restart starts again as `rs_be_t`, sets up, and drops again.
In Phoenix the front end gets no hardware ability at all (`phx_fe_t`), so a bug in client-message
parsing can't reach the device.

## Step 7. Test it with crashes at every window, and prove the test can fail

[`scripts/template.sh`](../scripts/template.sh) runs 6000 requests per case under QPLMS and the
template policy, then counts how many times each request took effect on the device:

1. no faults;
2. `RS_CRASH=<window>:150`: every back end SIGKILLs itself at its 150th pass of one window, for each
   of the three windows above. Each case must show 0 lost and 0 duplicated, **and** must show that the
   recovery branch for that window was actually taken;
3. random `kill -9` from outside, with the windows widened (`RS_SLOW_US`) so most kills land inside
   them, not in the idle wait;
4. `RS_HANG=after_issue:400`: hangs that only the heartbeat can catch;
5. **negative control:** `RS_NAIVE=1`, a recovery that resends without asking the device, with the
   same crashes. It **must** show duplicates. If it doesn't, the test can't see the bug the pattern
   prevents;
6. every back-end start held I/O privity during set-up, switched type, and then found it refused;
7. an object made by another build is refused once and left untouched; a half-made one is waited
   for, then refused.

Results: [DESIGN.md › Template](DESIGN.md#the-restartable-driver-template). Phoenix's own tests
follow the same shape at a larger scale:

- `scripts/crashpoints.sh`: 7 exact crash windows, with recovery compiled out as the negative control;
- `scripts/fuzz.sh`: random kill points;
- `scripts/hang.sh`;
- `scripts/secpol.sh`;
- `scripts/live-update.sh`.

## What the template does not cover

- **A front end that clients talk to.** Use `src/phoenix_fe.c` as the starting point.
- **Interrupts.** Phoenix's `be_run` attaches the interrupt after recovery. A new back end must not
  miss an edge that fired while no back end was running, so it drains the FIFO before its first wait,
  and each wait has a 2 ms timeout as a safety net for lost edges.
- **More than one request in flight on the device.** The journal holds one request. With several
  hardware buffers, keep one journal entry per buffer (Phoenix uses one TX buffer and journals
  `(seq << 4) | (buf + 1)`).
- **Safety certification.** See [SAFETY.md](SAFETY.md) for how the pattern relates to a safety
  argument, and what is not claimed.
