# Transcript: AI mutant generation (2026-12-05)

The agent run that wrote `mutants-raw-20261205.json`. A Claude Sonnet model running as a Claude Code
subagent (general-purpose, background, no source edits allowed), given `ai/mutate-prompt.md` and
the same six source files `mutate-gen.py` sends. Exported from the session log: the task, every
tool call the agent made, and its final report. Tool outputs that only printed the repo's own
source files are shown by size, not repeated. Harness boilerplate (tool lists, environment
reminders) is left out. Paths are shortened: `<repo-copy>` is a copy of this repo.
Model id(s) recorded in the log: claude-sonnet-5-5.


## Task given to the agent

```
Task: write mutation-testing mutants for a C driver, as one JSON file. Do NOT edit any source file; only create the one output file.

Repo copy (read-only for you): <repo-copy>

1. Read the instructions in ai/mutate-prompt.md in that folder. Use N = 30 (ids M01..M30).
2. Read these source files fully: src/phoenix_be.c, src/phoenix_fe.c, src/phoenix_shm.c, include/phoenix_shm.h, include/phoenix_be.h, include/phoenix_devctl.h. File paths in your answer must be written exactly like that (relative).
3. Follow the rules strictly. Most important: each `old` must be copied byte for byte (exact whitespace, tabs vs spaces) from the file and occur exactly once in it; before writing the file, check each one with grep -c -F or a short python check (python3 -c reading the file and counting) and fix any that are not unique. Each mutant must still compile (C11, gcc -Wall -Wextra; use only names that exist in scope). No edits in comments/log strings, no fault-hook/crash-point/PH_MUTANT_NO_RECOVERY code, no equivalent mutants.
4. Aim for subtle, realistic bugs in the recovery logic (ordering of journal/commit/publish, atomics/barriers, ring wrap-around, off-by-one counts, generation checks, heartbeat while waiting, guard thresholds, ladder conditions, standby takeover with EOWNERDEAD/pthread_mutex_consistent, front-end restart handling), spread across areas as the instructions say.
5. Write the result to <scratch>/ai-raw.json as {"mutants":[{"id","file","old","new","area","bug","expect"}...]} (valid JSON; check it parses with python3 -m json.tool).

Reply with only: how many mutants were written, a count per area, and any you were unsure would compile. Keep memory light: no builds, no big tool runs.
```

**Tool call (Bash):**

```
cd <repo-copy>; cat ai/mutate-prompt.md; wc -l src/phoenix_be.c src/phoenix_fe.c src/phoenix_shm.c include/*.h
```

*Output: 3542 characters (the repo's own source/prompt text, not repeated).*

**Tool call (Bash):**

```
cd <repo-copy>; cat -A include/phoenix_shm.h | head -0; cat include/phoenix_shm.h include/phoenix_be.h include/phoenix_devctl.h src/phoenix_shm.c
```

**Tool call (Bash):**

```
cd <repo-copy>; cat src/phoenix_be.c
```

*Output: 2256 characters (the repo's own source/prompt text, not repeated).*

*Output: 15240 characters (the repo's own source/prompt text, not repeated).*

**Tool call (Bash):**

```
cd <repo-copy>; sed -n 45,460p src/phoenix_be.c
```

*Output: 20814 characters (the repo's own source/prompt text, not repeated).*

**Tool call (Bash):**

```
cd <repo-copy>; sed -n 460,862p src/phoenix_be.c
```

*Output: 23676 characters (the repo's own source/prompt text, not repeated).*

**Tool call (Bash):**

```
cd <repo-copy>; sed -n 9,368p src/phoenix_fe.c
```

*Output: 14751 characters (the repo's own source/prompt text, not repeated).*

**Tool call (Bash):**

```
mkdir -p <scratch>/gen && cat > <scratch>/gen/mk.py <<'EOF'
import json
R="<scratch>/"
BE="src/phoenix_be.c"; FE="src/phoenix_fe.c"; SH="src/phoenix_shm.c"; HD="include/phoenix_shm.h"
M=[]
def a(f,old,new,area,bug,exp): M.append(dict(file=f,old=old,new=new,area=area,bug=bug,expect=exp))
a(BE,"while (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) >= PH_RING) {","while (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) > PH_RING) {","rx-ring","Ring-full test is off by one, so the producer overwrites the oldest unconsumed slot.","With a stalled front end and a full RX ring, an unread frame is overwritten: lost frame and sequence gap.")
a(BE,"while (ctu_rx_pending(b->core) > 0) {","while (ctu_rx_pending(b->core) > 1) {","rx-ring","Drain loop leaves the last pending frame in the FIFO.","The last frame of a burst is not delivered until another frame arrives; a final frame is never received.")
a(BE,"if (atomic_load(&s->rx_head) != atomic_load(&s->st_seq)) {","if (atomic_load(&s->rx_head) > atomic_load(&s->st_seq) + 1) {","rx-recovery","Published-then-died check requires two published frames, so a frame already in the ring is resumed as unfinished.","After a kill at rx_after_commit the recovery re-reads the next FIFO words as a continuation: corrupted or duplicated frame.")
a(BE,"if (n == 0 && !atomic_load(&s->st_drop))","if (n == 0 || !atomic_load(&s->st_drop))","rx-recovery","'||' instead of '&&': any non-drop cut read is abandoned as if nothing was read.","A kill at rx_after_pop/rx_after_count mid-frame leaves the rest of the frame in the FIFO and the next frame is corrupted or lost.")
a(BE,"CTU_FF_RWCNT(s->st_words[0]) + 1u : 0;","CTU_FF_RWCNT(s->st_words[0]) : 0;","rx-recovery","Resumed read computes the frame word count one short.","A resumed frame is published without its last word (wrong data) and a stray word is left in the FIFO.")
a(BE,"(seq << 4) | (TXBUF + 1)","(seq << 4) | TXBUF","tx-journal","Journal omits the +1, so buffer 0 encodes as 'none'.","A kill at tx_after_send or tx_after_journal makes recovery see no frame in flight and resend a frame already sent: duplicate TX frame.")
a(FE,"if (head - atomic_load_explicit(&s->tx_done, memory_order_acquire) >= PH_RING) return EAGAIN;","if (head - atomic_load_explicit(&s->tx_done, memory_order_acquire) > PH_RING) return EAGAIN;","tx-journal","TX ring full check is off by one: the slot of the unsent frame is overwritten.","Writing more than PH_RING frames while TX is blocked loses or replaces the oldest queued TX frame.")
a(BE,"(j & 0xF) == 0 || (j >> 4) != done) return;","(j & 0xF) == 0 || (j >> 4) > done) return;","tx-recovery","Stale-journal check uses '>' so an old journal entry (seq < done) counts as in flight.","After a restart with a stale journal and a TX buffer still in TOK state, an unsent frame is marked done: lost TX frame.")
a(BE,"    if (st == CTU_TXS_TOK) {\n        atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);","    if (st == CTU_TXS_TOK) {\n        atomic_store_explicit(&s->tx_done, done, memory_order_release);","tx-recovery","Recovery counts the frame as sent but does not advance tx_done.","A kill at tx_after_send makes the TX thread send the same frame again: duplicate on the bus.")
a(BE,"if (inflight && st == CTU_TXS_TOK) {","if (st == CTU_TXS_TOK) {","tx-recovery","Escalation reset trusts the buffer state without checking that the journal says a frame is in flight.","After a wedge reset a stale TOK state marks an unsent frame as done: lost TX frame.")
a(BE,"    slot->seq = head;\n    slot->f = *f;\n    cp(CP_RX_BEFORE_COMMIT);","    atomic_store_explicit(&s->st_active, 0, memory_order_release);\n    slot->seq = head;\n    slot->f = *f;\n    cp(CP_RX_BEFORE_COMMIT);","barrier","Staging is marked finished before the frame is committed to the ring.","A kill at rx_before_commit loses the frame silently (not counted as lost, not resumed).")
a(FE,"    msg_to_frame(m, &slot->f);\n    atomic_store_explicit(&s->tx_head, head + 1, memory_order_release);","    atomic_store_explicit(&s->tx_head, head + 1, memory_order_release);\n    msg_to_frame(m, &slot->f);","barrier","TX slot is published to the back end before its content is written.","Under TX load the back end can send a stale or half-written frame: corrupted TX data.")
a(FE,"        atomic_store_explicit(&s->q_head, qh + 1, memory_order_release);   /* queued */\n        atomic_store_explicit(&s->rx_tail, tail + 1, memory_order_release);","        atomic_store_explicit(&s->rx_tail, tail + 1, memory_order_release);\n        atomic_store_explicit(&s->q_head, qh + 1, memory_order_release);   /* queued */","barrier","The ring slot is released before the frame is queued for clients.","A front-end kill between the two stores loses one RX frame on restart.")
a(BE,"        hb_beat(b);\n        usleep(200);","        usleep(200);","heartbeat","The back end stops beating while it waits on a full RX ring.","A stalled front end makes QPLMS kill a healthy back end (supervisor restart during an FE stall).")
a(BE,"if (tx == hb_last_tx) return;","if (tx < hb_last_tx) return;","heartbeat","TX-progress check never fires, so beats continue while the TX thread is stuck.","A TX thread hang (or hardware stall) is not detected: no watchdog restart.")
a(BE,"if (now - hb_last_ns < 20000000ull) return;","if (now - hb_last_ns < 2000000000ull) return;","heartbeat","Beat interval slips from 20 ms to 2 s.","The watchdog sees missing heartbeats and restarts a healthy back end.")
a(BE,"int rx_due = s->rx_streak >= n, tx_due = s->tx_streak >= n;","int rx_due = s->rx_streak >= n, tx_due = s->tx_streak > n;","guard","TX threshold is off by one compared with RX.","A poison TX frame needs one extra back-end crash before it is dropped.")
a(BE,"int tx_work = !hw_stalled && ","int tx_work = (hw_stalled || 1) && ","guard","Hardware-stall verdict is ignored, so a frame stuck behind a wedged controller counts as poison.","A TX frame is dropped by the guard when the real cause was a controller stall: lost frame, wrong rung.")
a(BE,"    atomic_store_explicit(&s->tx_done, done + 1, memory_order_release);\n    atomic_fetch_add(&s->c_poison_tx, 1);","    atomic_store_explicit(&s->tx_done, done, memory_order_release);\n    atomic_fetch_add(&s->c_poison_tx, 1);","guard","The TX drop is counted but tx_done is not advanced.","A poison TX frame is not dropped: the crash loop continues.")
a(BE,"s->stall_starts < (uint32_t)o->esc_n) return;","s->stall_starts <= (uint32_t)o->esc_n) return;","ladder","Reset threshold is off by one.","The controller reset happens one start later than configured.")
a(BE,"s->esc_win_count >= (uint32_t)o->alarm_m) { esc_alarm(b); return; }","s->esc_win_count > (uint32_t)o->alarm_m) { esc_alarm(b); return; }","ladder","Alarm threshold is off by one: one more reset than configured before the alarm.","The alarm is raised one reset late.")
a(BE,"atomic_load(&s->hw_stall_gen) == s->snap_gen;","atomic_load(&s->hw_stall_gen) == atomic_load(&s->generation);","ladder","Stall stamp is compared with the current generation instead of the predecessor's.","A wedged controller never escalates to a reset or alarm.")
a(BE,"{ pthread_mutex_consistent(&s->be_lock); return waited; }","{ return waited; }","standby","Standby takes over a dead holder's lock without marking the mutex consistent.","The second takeover fails with ENOTRECOVERABLE: no back end serves after two kills.")
a(BE,"pthread_mutex_consistent(&s->be_lock); return waited; }","pthread_mutex_consistent(&s->be_lock); return 0; }","standby","Takeover returns 0, so a standby that took over is not reported as a takeover.","c_takeovers does not increase and no takeover is reported after killing the serving back end.")
a(HD,"pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);","(void)0;","standby","The serving lock is not robust.","Killing the serving back end leaves the lock held forever: the standby never takes over.")
a(FE,"    if (reply_msg(rcvid, &m) == -1) return -1;\n    atomic_store_explicit(&s->q_tail, t + 1, memory_order_release);","    atomic_store_explicit(&s->q_tail, t + 1, memory_order_release);\n    if (reply_msg(rcvid, &m) == -1) return -1;","frontend","Frame is committed as delivered before the reply is sent.","A reply that fails, or a front-end kill, loses the queued frame instead of keeping it.")
a(FE,"uint64_t next = s->q[(qh - 1) % PH_FEQ].seq + 1;","uint64_t next = s->q[(qh - 1) % PH_FEQ].seq;","frontend","Restart skips only up to the last queued frame, not past it.","After a front-end restart the last queued frame is queued again: duplicate RX frame.")
a(FE,"if (r == 0) break;","if (r <= 0) break;","frontend","A failed reply (client gone) stops delivery to all later waiters.","A dead blocked client stalls readers behind it and its frame keeps being retried.")
a(SH,"|| h.version != PH_VERSION || h.layout_size","|| h.layout_size","shm-layout","Layout version is no longer checked.","A shared memory of another layout version is accepted instead of refused.")
a(HD,"#define PH_STAGE_MAX 20u","#define PH_STAGE_MAX 16u","shm-layout","Staging area too small for the largest frame (4 header + 16 data words).","64-byte CAN FD frames are truncated or corrupted, and recovery of a cut read is wrong.")
for i,m in enumerate(M,1): m["id"]="M%02d"%i
out=[]
for m in M:
    t=open(R+"panel/"+m["file"]).read()
    c=t.count(m["old"])
    if c!=1: print("BAD",m["id"],c)
    out.append({k:m[k] for k in ["id","file","old","new","area","bug","expect"]})
print(len(M))
json.dump({"mutants":out},open(R+"ai-raw.json","w"),indent=1)
from collections import Counter; print(Counter(m["area"] for m in M))
EOF
python3 <scratch>/gen/mk.py; python3 -m json.tool <scratch>/ai-raw.json >/dev/null && echo ok
```

Output:

```
30
Counter({'rx-recovery': 3, 'tx-recovery': 3, 'barrier': 3, 'heartbeat': 3, 'guard': 3, 'ladder': 3, 'standby': 3, 'frontend': 3, 'rx-ring': 2, 'tx-journal': 2, 'shm-layout': 2})
ok
```

**Tool call (SubagentHandback):**

```
30 mutants written (M01..M30) to <scratch>/ai-raw.json. It parses with python3 -m json.tool. A python check confirmed every `old` occurs exactly once in its file.

Count per area:
- rx-ring 2
- rx-recovery 3
- tx-journal 2
- tx-recovery 3
- barrier 3
- heartbeat 3
- guard 3
- ladder 3
- standby 3
- frontend 3
- shm-layout 2
- tx-recovery and the other areas are covered. I wrote none in "other".

Files touched by mutants: src/phoenix_be.c, src/phoenix_fe.c, src/phoenix_shm.c, include/phoenix_shm.h.

I did not compile anything, as asked. Doubts about compiling and about being a real change:
- The guard mutant that changes `int tx_work = !hw_stalled && ` to `(hw_stalled || 1) && ` should compile cleanly. I used that form so the `hw_stalled` parameter stays used and -Wextra gives no unused-parameter warning.
- The standby mutant that removes `pthread_mutex_consistent` leaves its return value unused. It should be fine, since the call is just removed.
- The STAGE_MAX 16u mutant and the setrobust-to-`(void)0;` mutant are in include/phoenix_shm.h. They should compile.
- Possible equivalence under QEMU: none of the mutants rely on the TX hardware wait, so I expect each to change behaviour. M12 (st_active cleared before the frame is written) and M13/M14 (store reorders) depend on timing. Tests may only catch M13 and M14 with a kill at an exact moment or under heavy load.
```

Output:

```
{"success":true,"message":"Report delivered to your caller."}
```

