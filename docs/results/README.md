# Test logs

Every log here is raw output from a run on the QEMU 8.2.2 VM, kept as it came out, failures included
(only the user's home folder is shortened to `~`).
Not every log is a pass: some are negative controls that must fail, some show a known limit on
purpose, and some are earlier runs that a later fix superseded. This page says which is which.

## Logs the docs cite as results

| log | what | where cited |
|---|---|---|
| `compare-20261204-160010.log` | baseline vs Phoenix, the README table | README, DESIGN › Results |
| `compare-20261204-101834.log` | latency with no kills (`-k 0`) | DESIGN › Results |
| `crashpoints-20261204-094252.log`, `crashpoints-20261204-094400.log` | 7 exact crash windows (318 kills) and kills during recovery (855): the 1173 crash-window kills, all 0 lost | README, DESIGN, SAFETY |
| `crashpoints-20261204-102715.log` | the 836-kill random campaign | README, DESIGN, SAFETY |
| `trace-20261204-150625.log`, `trace-20261204-152739.log`, `trace-20261205-052206.log` | kernel trace, kill → serving at 500 frames/s, idle and loaded (runs 1–3; with run 5, `trace-20261205-101528.log`, and `trace-20261205-145346.log`, `-150712.log`, `-152505.log` on the final code: 280 kills, median 2.8–6.7 ms per run, worst 22.9 ms) | README, DESIGN, SAFETY |
| `trace-20261205-060141.log` | kernel trace at 100 frames/s with idle CPUs: median 11.5 ms, worst 42.7 ms | README, DESIGN › Kernel trace |
| `hang-20261204-153128.log` | hang caught by the QPLMS heartbeat | DESIGN, SAFETY |
| `wedge-20261204-162931.log` | escalation ladder (cases A, B, C) | README, DESIGN, SAFETY |
| `live-update-20261204-153212.log` (+ `.harness`) | live update under load | DESIGN |
| `secpol-20261204-153517.log`, `secpol-20261204-153605.log` | least privilege | DESIGN |
| `template-20261204-165528.log` | restartable-driver template, 10 of 10 checks | DESIGN, CODELAB |
| `template-20261204-164156.log` | first template run (9 of 9); its outside kills all hit idle, which led to the widened windows | DESIGN › Template |
| `all-tests-20261204-154037.log`, `all-tests-20261204-164708.log` | full battery, 0 failures | DESIGN, this page |

| `fe-crashpoints-20261205-085303.log` | front-end crash points, 19 deaths at each of 2 windows | DESIGN › Front-end restart, ai/README |
| `boot-image-20261205-094147.log` | image built with `mkqnximage` from commit 8b66426, QPLMS starts Phoenix at boot, back end killed with `kill -9`: PASS, back end recovered in 0.203 ms without a reset | RUNNING › Boot image |
| `standby-20261205-094342.log`, `-094520.log`, `-094701.log` | hot standby, three runs on their own on the final code, 0 failures | README, DESIGN › Hot standby |
| `standby-20261205-101656.log` | hot standby, first run under the changed check (standby median lower than plain in the same run): 2.23 against 17.42 ms, 0 failures | DESIGN › Hot standby |
| `secpol-20261205-101441.log` | least privilege with the policy that also grants `priority` and `mem_lock`: 0 failures, set-up still used exactly IO, INTERRUPT, MEM_PHYS, SETTYPEID | DESIGN, SAFETY |
| `trace-20261205-101528.log` | kernel trace run 5 with `FIFO=1`: idle, loaded, and loaded with the back end at SCHED_FIFO 20 with memory locked, all typed, 0 failures | DESIGN › Kernel trace, SAFETY |
| `compare-20261205-101835.log` … `-102310.log` | five compare runs on the final code with the headline settings: Phoenix 0 lost in all, baselines lose frames | README |
| `live-update-20261205-084557.log` … `-084653.log` (+ `.harness`) | 4 runs of live-update on unmutated code, run to check 3 mutation "kills" | ai/README |
| `mutation/` | AI mutation testing: one `mutate-<time>.log` + `.tsv` per run, and a folder per run with every test's output for every mutant (`base/` = the unmutated code). `mutate-20261205-064333` is the full run (30 mutants); `084722` the live-update re-check; `085334` and `085631` the re-check against the new tests. `mutate-gen-*.log`: checking the model's answer (`115025` is the headless CLI call that failed: its login had expired; times in these three are IST, the rest UTC) | ai/README, DESIGN › Mutation testing |
| `all-tests-20261205-152415.log` (with every `-20261205-` log from 15:24 to 15:35, which it ran) | full battery on 00d3174 (shm split, front-end ring checks, SJA1000 TX journal, fields signature): 18 of 18 suites pass, 0 failures | README, DESIGN, this page |
| `standby-20261205-153055.log` | hot standby in that run: 40 of 40 takeovers, median kill → serving 8.45 ms standby against 15.39 ms plain restart, every frame delivered | DESIGN › Hot standby |
| `corrupt-20261205-152937.log` | the front end refuses a corrupt back end (rx_head 2^40 ahead, a slot with the wrong sequence number, len 255 clamped to 64) and keeps running | DESIGN › Shared memory |
| `wedge-20261205-153237.log`, `live-update-20261205-153408.log` | escalation ladder and live update on 00d3174 | DESIGN |
| `sja1000-20261205-151733.log` | SJA1000 back end, fifth run, on the bounded-recovery code that went into 00d3174: every crash window clean, `tx_resent 0` | SJA1000 |
| `secpol-20261205-152305.log`, `secpol-20261205-152415.log` | least privilege on 00d3174 (alone, then in the full battery), after the stale-shm fix to steps 2a/2c | DESIGN › Least privilege |
| `flash-20261209-053957.log` | 1 MiB UDS/ISO-TP ECU flash: Phoenix PASS across 9 kills + 1 live update (0 retries, SHA-256 match); the one-process driver aborts at block 15 of 257, and with a block-retrying tester needs 4 retries and 43.75 s. Its two baseline sessions are the negative control | README, IMPACT |
| `flash-20261209-065825.log` | **no live update in this run**: the update's `mv` failed (`Operation not permitted`, a root-owned `/tmp/phoenix-be` left by an earlier root run) and the log shows `software v2 starts: 0`, so it was 10 kills; its summary line "incl. 1 live update" is wrong. Phoenix 40.60 s, 0 retries; the plain tester aborts at block 31; the retrying tester 49.22 s with 4 retries. Kept as found; `flash.sh` now uses sudo for the swap and fails the run when no v2 back end starts | README |
| `flash-20261209-065729.log` | reference for the run above with no faults (`KILLS=0 MODES=phoenix`): 40.03 s, 16,912 frames sent | (history) |
| `flash-20261209-092315.log`, `-092642.log`, `-092832.log` | the fixed script, three runs: Phoenix PASS in each (9 kills + 1 live update installed, 6 back-end starts on v2, 0 retries, 32.2 s, SHA-256 match); the plain tester on the one-process driver completes once (10 reopens, 32.39 s) and aborts twice (block 15, block 210); the retrying tester 34.30 / 40.57 / 38.60 s with 1 / 4 / 3 retries | README, IMPACT |
| `soak-20261209-055450.log` (+ `.faults.gz`, `.belog.gz`, `.harness`, `.recovery`) | one-hour soak: 15,332 random faults (kill -9, hangs, live updates), 0 lost / duplicated / corrupt / client errors each way. The harness counted 15,199 restarts during its traffic (generation 1 → 15,200; `core_resets 1` is the first start); the last 133 faults came after the traffic ended because the script stopped the injector about 35 s late | README, IMPACT |

## Logs that fail on purpose or show a known limit

| log | why it shows losses or a FAIL |
|---|---|
| `crashpoints-20261204-122634.log` | throughput limit: 250 frames/s with a crash every 2 passes overflows the controller's RX FIFO while no back end runs (RX lost 264 and 354, overruns > 0). The same windows at 50/s lose nothing. DESIGN › Crash windows |
| `wedge-20261204-162607.log` | case C lost 1 of 12000 RX frames over 3 controller resets (a frame sent while the core was in reset). The test then changed to allow at most 1 per reset, flagged by E2E. DESIGN › Escalation ladder |
| `hang-20261204-143311.log` | negative control: under a supervisor that restarts on death only, the hang is never recovered and traffic stops. DESIGN › Hang recovery |
| `secpol-20261204-152655.log`, `all-tests-20261204-152655.log` | check 2c read `secpolmonitor`'s log too early; the script now polls. DESIGN › Least privilege |
| `all-tests-20261205-093107.log`, `standby-20261205-093724.log` | the full battery on the final code (8b66426): 15 of 16 pass. Standby missed one check: its median kill → serving was 5.39 ms against 10.46 ms plain, 1.9 times faster where the check wants 2. Every frame delivered, 40 of 40 takeovers. Three standby runs right after passed. The check was then changed to "standby median lower than plain in the same run" (see `standby-20261205-101656.log`). DESIGN › Hot standby |
| `compare-*.log` | every compare log has losses in its baseline rows: the one-process drivers are the negative control |
| `crashpoints-20261204-094446.log`, `102558`, `121052`, `122316` | MUTANT builds with recovery compiled out (each log says so on its first lines): the negative control, expected to lose frames |
| `all-tests-20261205-143844.log`, `standby-20261205-143851.log`; `all-tests-20261205-144703.log`, `standby-20261205-144703.log` | standby took over 35 and 34 of 40 kills. The captured back-end log (`.be`) shows `serving lock: Invalid argument`: the timed mutex lock returned EINVAL right after its holder died (cause not known), and the back end treated it as fatal. It now retries (1 ms × 50); `standby-20261205-144955.log` and later: 40 of 40. DESIGN › Hot standby |
| `all-tests-20261205-145256.log`, `wedge-20261205-150116.log`, `live-update-20261205-150248.log` | wedge: `phoenix-stat -c` re-armed before the back end had dropped the alarm, so the health went STARTED again; it now waits for the back end. live-update: a build with a 64-byte pad was accepted because the size check is page-rounded; the shared-memory header now carries a fields signature. DESIGN › Live update |
| `all-tests-20261205-150611.log`, `secpol-20261205-150611.log` | 2a/2c ran against a shared memory object left by the previous build, which the new back end (rightly) refused before it asked for I/O privilege, so the IO denial never showed. The script now makes a fresh one first. |
| `all-tests-20261205-143823.log` | aborted at once: VM_IP was not set |

## Earlier runs

The other `canctl-`, `compare-`, `crashpoints-`, `demo-`, `fe-crash-`, `fuzz-` and `poison-` logs are
earlier runs of the same tests on the same day, kept so nothing is cherry-picked. Where a number in
the docs comes from one of them, the doc names the file.

## Edits made to the logs

On 2026-12-05 the build host's local folder names were replaced in every log, and nothing else
was changed: the checkout path became `<repo>`, and the SDP path became `~/qnx800`. `git log -p`
shows each of these edits; no number, check or result line was touched.

## Baseline strength, 20 runs (2026-12-06)

| log | what | where cited |
|---|---|---|
| `baseline-20runs-20261206.md` | summary table: five conventional setups (QPLMS restart, noreset, both with tight reopen, HAM) against Phoenix, 20 runs each; no conventional setup reached 0 lost both ways, Phoenix 20 of 20 | this page |
| `baseline-20/compare-20261206-*.log` (20), `baseline-20/baseline-20-20261206-075519.{log,runs,md}` | raw logs of those 20 runs | the summary above |

## Driver gaps verification (2026-12-06, commit 387edf6)

Directory `driver-gaps-20261206/` holds the logs of the verification after the CTU back end gaps
(layout v10). Build-host folder names were replaced by `~`; nothing else was edited. The raw
kernel trace dumps (`trace-*-idle|loaded.kev|.txt`, 160 MB) were left out; the trace suite log is kept.

| log | what |
|---|---|
| `all-tests-20261206-083608.log` and the per-suite logs from the same window | all-tests.sh, final run: 18 of 18 suites pass |
| `all-tests-20261206-082416.log` | first all-tests run on the same code: the fuzz suite failed (a random MFILTER left set by phoenix-fuzz filtered later clients); fixed in 387edf6, kept so the failure is visible |
| `sja1000-20261206-084719.log` | sja1000.sh: PASS |
| `driver-gaps-20261206-085112.log` | driver-gaps.sh: 37 checks, 0 failed |

The soak log's back-end recovery summary failed with an awk syntax error (fixed in `scripts/soak.sh` afterwards). The recovery numbers in the README (median 1.2 ms, p99 4.5 ms, worst 46.8 ms over 15,333 starts) are recomputed from the committed `.belog.gz`; command and output in `soak-20261209-055450.log.recovery`.
