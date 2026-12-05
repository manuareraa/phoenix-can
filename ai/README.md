# AI mutation testing: do the tests catch realistic recovery bugs?

Phoenix's claims rest on its tests (crash windows, hangs, wedges, standby). A test suite only means
something if it fails when the code is wrong. So an AI model plays the bug writer: it reads the
recovery code and writes small, realistic bugs (mutants) of the kind a tired engineer would make,
and every mutant is run through the real test suite on QNX 8.0. A mutant the tests catch is
"killed"; one that passes every test "survived" and is either a gap in the tests or a harmless change.

## Files
| file | what it is |
|---|---|
| `mutate-prompt.md` | the instructions given to the model: which areas to target, the JSON format, no crash-point hooks removed, each edit must apply exactly once |
| `mutate-gen.py` | sends the prompt and the six source files to Claude through the `claude` CLI (headless, tools off), checks every edit applies exactly once, writes `mutants-<time>.json`. `--response FILE --source "..."` validates an answer produced elsewhere |
| `mutants-20261205-115618.json` | the 30 mutants used for the results below (all 30 passed the checks) |
| `mutants-raw-20261205.json` | the model's raw answer, unedited |
| `mutate-apply.py` | applies one mutant to a copy of the repo |
| `../scripts/mutate.sh` | runs the suite on the unmutated code first (all must pass), then each mutant: copy, apply, build, run the tests fastest first; the first failing test kills it |

No API key is read or stored. The mutants file is the input to the test run, so the run can be
repeated with no AI access at all.

**How the mutants were made:** the headless `claude` CLI login had expired on the day, so the same
prompt and the same six files were given to a Claude Sonnet model running as a Claude Code agent,
and its answer was checked with `mutate-gen.py --response`. Nothing in the answer was edited.

## Run it
```
python3 ai/mutate-gen.py -n 30                                   # new mutants (needs `claude` logged in)
VM_IP=<target> scripts/mutate.sh ai/mutants-20261205-115618.json # about 3 hours for 30
VM_IP=<target> IDS="M07 M16" scripts/mutate.sh ai/mutants-....json  # some of them
```
Suite, in order: `canctl-test fe-stall fe-crash fe-crashpoints poison crashpoints hang fuzz wedge
standby compare live-update` (`fe-crashpoints` was added after the run below; the run used the
same list without it). Per-test timeout 400 s; a timeout counts as a kill and is marked. One line per mutant
in `logs/mutate-<time>.tsv`.

## Results (5 December 2026, QNX 8.0 QEMU VM, full suite)
Run: `docs/results/mutation/mutate-20261205-064333.log` (+ `.tsv`, `.progress.out`, and every test's
output per mutant in `docs/results/mutation/20261205-064333/<id>/`). The unmutated code passed the
whole suite first. 30 mutants, 30 compiled, none hit the timeout.

**The suite caught 22 of 30 at first** (the run's own count says 25; 3 of those kills did not hold up,
see below).

| killed by | mutants |
|---|---|
| canctl-test | M02 M08 M25 |
| fe-stall | M01 M14 M16 M30 |
| poison | M04 M19 |
| crashpoints | M03 M05 M06 M09 M11 |
| hang | M15 |
| wedge | M07 M17 M21 M22 |
| standby | M23 M24 |
| live-update | M29 (the layout version check removed: an incompatible update was not refused) |

**Kills that did not hold up: M13, M18, M20.** All three "failed" live-update late in the run with RX
losses. Re-run on their own, each passed live-update 3 times out of 3
(`docs/results/mutation/mutate-20261205-084722.log`), and the unmutated code passed it 4 times out
of 4 just before (`docs/results/live-update-20261205-084557.log` to `-084653.log`). Live-update was the last test after about
7 minutes of crash and wedge tests on the same VM, so the most likely cause is leftover state, not
the mutant. They are counted as survivors, not kills.

### The 8 survivors, one by one
| mutant | the bug | why the tests missed it | what was done |
|---|---|---|---|
| M13 | front end releases the ring slot before queueing the frame for clients | the bug only matters if the front end dies between two adjacent stores; random kills never land there | **gap closed**: front-end crash points (below) |
| M26 | front end commits a frame as delivered before replying | same: a two-store window | **gap closed**: same |
| M27 | restarted front end skips up to the last queued frame, not past it | needs a death with a frame queued but the ring slot not yet released | **gap closed**: same |
| M20 | escalation ladder resets one restart late (at start 3, not 2) | wedge checked "exactly 1 reset", which is still true | **gap closed**: wedge case A now checks the reset comes at start `esc_n` |
| M18 | the crash-loop guard ignores "died stalled on the hardware" | in every wedge case (1 stall, 10 stalled restarts with the ladder off, 3 resets then the alarm) the guard dropped nothing even with the check removed: the frame is never seen as "touched and stuck" by the guard's other conditions [inferred from the counters: `poison_tx=0` throughout] | kept as a defence in depth; no test can show the difference today |
| M10 | escalation reset trusts a stale "TX OK" without checking the journal | only differs when the buffer says TX OK and nothing is in flight; the wedge always leaves the frame READY | open: a narrow case with no test yet |
| M12 | front end publishes a TX slot before writing it | the back end would have to read the slot in the instant between the publish and the write; no test hits that window reliably | open: covered by the store order and review, not by a test |
| M28 | one failed reply stops delivery to all later readers | needs a reply to fail, but a dead client is removed by `io_unblock` first | open: hard to reach from a test |

### Gaps closed because of this
1. **Front-end crash points** (`PHOENIX_FE_CRASH=point:n`, compiled in only with the fault hooks, like
   the back end's) and `scripts/fe-crashpoints.sh`. The front end kills itself with SIGKILL at the exact
   window, over and over, while traffic flows both ways; phoenix-sup restarts it, and the back end is
   never touched. On the unmutated code (`docs/results/fe-crashpoints-20261205-085303.log`):
   - `fe_rx_after_queue`: 19 front-end deaths, 6000 of 6000 RX frames, 0 lost, 0 repeated; TX 0 lost.
   - `fe_rx_after_reply`: 19 deaths, 0 lost, 19 repeated (one per death, by design: reply first,
     commit second, so a frame is never lost); TX 0 lost.
2. **Wedge reset timing**: case A checks that the controller reset came at start 2 in a row.

### Re-run against the new tests
The swap mutants M13 and M26 were re-expressed as M13r and M26r (`mutants-20261205-recheck.json`): the
same swap of the same two statements, with the new crash-point line kept between them. M27, M12, M28
and M10 are copied unchanged. Unmutated code first, every time.

| mutant | test | result |
|---|---|---|
| M13r | fe-crashpoints | **killed**: `fe_rx_after_queue` lost 19 of 6000 RX frames (1 per death) |
| M26r | fe-crashpoints | **killed**: `fe_rx_after_reply` lost 19 of 6000 RX frames |
| M27 | fe-crashpoints | **killed**: `fe_rx_after_queue` delivered 19 frames twice |
| M20 | wedge | **killed**: "the reset came at start 3 in a row (esc_n = 2)"; the unmutated code: start 2 |
| M12, M28 | fe-crashpoints | survived, as expected: their windows are not crash windows |

Logs: `docs/results/mutation/mutate-20261205-085334.log` and `mutate-20261205-085631.log`, per-test
output in the matching folders.

**Score now: 26 of 30** caught by the suite as it stands. Left: M10 and M28 (narrow cases with no test
yet), M12 (a timing window no test hits reliably), M18 (no difference in any tested case).

## Round 2 (5 December 2026): a stronger model, a fresh set of 30
Same prompt and files, given this time to a Claude Opus model through `mutate-gen.py`
(`mutate-gen-20261205-101452.log`, answer in `mutants-20261205-101452.json`, every edit checked to apply
exactly once). Run against the full suite, unmutated code first:
`docs/results/mutation/mutate-20261205-102501.log` (+ `.tsv`).

**First pass: 24 of 30 killed, 6 survived** (none by timeout, none failed to compile).

| mutant | the bug | verdict | what was done |
|---|---|---|---|
| M05 | fallback read-pointer step 1 instead of 4 when a back end dies inside the very first frame, before the step is learned | **real gap**: crash points fire every 211 or 401 passes, so the step is always learned first | **closed**: `scripts/first-frame.sh` kills every back end at its first word pop on fresh shared memory |
| M17 | the parked TX thread (alarm latched) stops reporting progress, so heartbeats stop | **real gap**: wedge case C checked "be STARTED", which a watchdog restart loop also shows | **closed**: case C now checks the back-end generation does not move for 4 s while parked |
| M07 | RX commit (`rx_head`) stored relaxed instead of release | equivalent on x86 [I]: x86 keeps stores in order (TSO) and the compiler did not move them; it would matter on ARM | no test on x86 can show it; covered by review only (the TLA+ model assumes stores are seen in order, [FORMAL.md](../docs/FORMAL.md)) |
| M08 | front end publishes `tx_head` relaxed instead of release | equivalent on x86, same reason | same |
| M19 | guard alternation inverted (drops RX twice before TX when both directions are stuck) | no observable difference [I]: the branch is reached only when both stuck counts hit `loop_n` on the same start just after an RX drop; both versions then drop every poison frame, only the order differs, and which direction a dying back end touches first is timing-dependent | no test: one would be flaky |
| M20 | the guard ignores "died stalled on the controller" | equivalent today [V, from the code]: after the first stalled back end, each new one waits for the stuck frame inside `tx_recover` and never starts a frame, so the guard's "touched" test already leaves TX out. Same bug as round 1's M18 | kept as defence in depth; wedge case B now also checks the guard dropped nothing over 10 stalled back ends (a regression check, which M20 passes) |

**Re-run against the new tests** (`docs/results/mutation/mutate-20261205-122259.log`, unmutated code
first): M05 **killed** by `first-frame` (12 s), M17 **killed** by `wedge` (case C: generation kept
moving while parked), M20 survived as expected. On the unmutated code the same day: `first-frame`,
`wedge`, `crashpoints`, `poison`, `canctl-test` and `live-update` all pass
(`docs/results/*-20261205-12*.log`).

**Score now: 26 of 30** for round 2. The 4 left are 2 that only differ on weakly ordered CPUs (M07,
M08), 1 with no observable effect (M19) and 1 equivalent by construction (M20). None of the 4 is a
missing test we know how to write reliably.

### What this does and does not show
- The tests fail when the recovery code is wrong in most of the ways an engineer might get it wrong:
  on first contact 22 of 30 (round 1) and 24 of 30 (round 2), written by two models that had read the code and were asked to
  slip them past the tests; 26 of 30 in each round after closing the gaps the mutants showed (so 26 is not an out-of-sample score).
- The models found four real gaps in our tests (round 1: front-end crash windows, ladder timing;
  round 2: a kill inside the very first frame, heartbeats while parked). All are closed, and the new
  checks pass on the real code.
- 30 mutants is a sample, not a proof. They were written by two models in one pass each; they are realistic
  but not exhaustive, and a survivor list is a to-do list, not a guarantee the rest is covered.
- The AI is used to test the tests. It is not part of the driver and nothing it wrote ships.
