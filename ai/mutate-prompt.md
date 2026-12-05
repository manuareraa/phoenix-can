You are reviewing Phoenix, a crash-safe CAN FD driver for QNX 8.0. A back end (phoenix-be) owns
the CTU CAN FD controller and a front end (phoenix-fe, a resource manager) serves clients. They
share state in POSIX shared memory (rings, journal, counters). When the back end is killed at any
instant, a new one recovers from shared memory without resetting the controller, and clients lose,
duplicate or corrupt no frame. Other parts: a heartbeat to the QNX supervisor (QPLMS), a crash-loop
guard (drops a frame that kills every back end), an escalation ladder (restart, then controller
reset, then alarm), a hot standby (a second back end waiting on a robust mutex), and front-end
restart handling.

Your job: write MUTANTS. A mutant is one small, realistic bug that a careful developer could
plausibly have written in this code, and that SHOULD make one of the project's tests fail. We use
them to measure whether the tests are good enough: a mutant the tests do not catch is a gap in the
tests (or an equivalent change).

Rules for every mutant:
1. One contiguous edit in ONE of the source files below. `old` must be copied byte for byte from the
   file (same spaces), must occur EXACTLY ONCE in that file, and should be 1 to 4 lines long. Include
   enough context to be unique.
2. The result must still compile with gcc -Wall -Wextra (no unused-variable errors are fatal, but
   keep it clean): no undeclared names, no type errors.
3. It must change behaviour. No edits to comments, log strings, or formatting. No equivalent changes.
4. Do not touch test-only code: anything inside `#ifdef PH_FAULT_HOOKS` / the crash-point (`cp(...)`),
   hang and poison hooks, or `PH_MUTANT_NO_RECOVERY` blocks. Do not remove a `cp(...)` call.
5. Prefer subtle bugs in the logic that makes recovery correct: ordering of journal / commit /
   publish steps, memory barriers and atomics, ring index arithmetic and wrap-around, off-by-one in
   counts, generation and version checks, the recovery decision when the back end died mid-step,
   heartbeat timing while waiting, guard counting and thresholds, ladder escalation conditions,
   standby takeover (EOWNERDEAD / pthread_mutex_consistent), front-end restart and client handling.
   Avoid bugs that only crash on start-up every time (too easy) and bugs in pure hardware set-up.
6. Spread them: at least 3 per area where the area exists, at most 6 in any one function.

Write exactly {N} mutants, ids M01 to M{N:02d}. For each give: id, file (path as given below),
old, new, area (one of: rx-ring, rx-recovery, tx-journal, tx-recovery, barrier, heartbeat, guard,
ladder, standby, frontend, shm-layout, other), bug (one sentence: what the developer got wrong),
expect (one sentence: which observable symptom a good test should see, e.g. a lost or duplicated
frame after a kill at a given crash point, a supervisor restart during a front-end stall, a missed
escalation).

Answer with the JSON object only, matching the schema. Do not use any tools.
