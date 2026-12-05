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
| `crashpoints-20261204-102715.log` | 7 exact crash windows + the 836-kill random campaign | README, DESIGN, SAFETY |
| `trace-20261204-150625.log`, `trace-20261204-152739.log` | kernel trace, kill → serving | DESIGN, SAFETY |
| `hang-20261204-153128.log` | hang caught by the QPLMS heartbeat | DESIGN, SAFETY |
| `wedge-20261204-162931.log` | escalation ladder (cases A, B, C) | README, DESIGN, SAFETY |
| `live-update-20261204-153212.log` (+ `.harness`) | live update under load | DESIGN |
| `secpol-20261204-153517.log`, `secpol-20261204-153605.log` | least privilege | DESIGN |
| `template-20261204-165528.log` | restartable-driver template, 10 of 10 checks | DESIGN, CODELAB |
| `template-20261204-164156.log` | first template run (9 of 9); its outside kills all hit idle, which led to the widened windows | DESIGN › Template |
| `all-tests-20261204-154037.log`, `all-tests-20261204-164708.log` | full battery, 0 failures | DESIGN, this page |

| `fe-crashpoints-20261205-085303.log` | front-end crash points, 19 deaths at each of 2 windows | DESIGN › Front-end restart, ai/README |
| `boot-image-20261205-064218.log` | image built with `mkqnximage`, QPLMS starts Phoenix at boot, back end killed and recovered | RUNNING › Boot image |
| `boot-image-20261205-094147.log` | the same, rebuilt from the final code (8b66426): PASS, back end recovered in 0.203 ms without a reset | RUNNING › Boot image |
| `standby-20261205-094342.log`, `-094520.log`, `-094701.log` | hot standby, three runs on their own on the final code, 0 failures | README, DESIGN › Hot standby |
| `live-update-20261205-084557.log` … `-084653.log` (+ `.harness`) | 4 runs of live-update on unmutated code, run to check 3 mutation "kills" | ai/README |
| `mutation/` | AI mutation testing: one `mutate-<time>.log` + `.tsv` per run, and a folder per run with every test's output for every mutant (`base/` = the unmutated code). `mutate-20261205-064333` is the full run (30 mutants); `084722` the live-update re-check; `085334` and `085631` the re-check against the new tests. `mutate-gen-*.log`: checking the model's answer (`115025` is the headless CLI call that failed: its login had expired; times in these three are IST, the rest UTC) | ai/README, DESIGN › Mutation testing |

## Logs that fail on purpose or show a known limit

| log | why it shows losses or a FAIL |
|---|---|
| `crashpoints-20261204-122634.log` | throughput limit: 250 frames/s with a crash every 2 passes overflows the controller's RX FIFO while no back end runs (RX lost 264 and 354, overruns > 0). The same windows at 50/s lose nothing. DESIGN › Crash windows |
| `wedge-20261204-162607.log` | case C lost 1 of 12000 RX frames over 3 controller resets (a frame sent while the core was in reset). The test then changed to allow at most 1 per reset, flagged by E2E. DESIGN › Escalation ladder |
| `hang-20261204-143311.log` | negative control: under a supervisor that restarts on death only, the hang is never recovered and traffic stops. DESIGN › Hang recovery |
| `secpol-20261204-152655.log`, `all-tests-20261204-152655.log` | check 2c read `secpolmonitor`'s log too early; the script now polls. DESIGN › Least privilege |
| `all-tests-20261205-093107.log`, `standby-20261205-093724.log` | the full battery on the final code (8b66426): 15 of 16 pass. Standby missed one check: its median kill → serving was 5.39 ms against 10.46 ms plain, 1.9 times faster where the check wants 2. Every frame delivered, 40 of 40 takeovers. Three standby runs right after passed. DESIGN › Hot standby |
| `compare-*.log` | every compare log has losses in its baseline rows: the one-process drivers are the negative control |
| `crashpoints-20261204-094446.log`, `102558`, `121052`, `122316` | MUTANT builds with recovery compiled out (each log says so on its first lines): the negative control, expected to lose frames |

## Earlier runs

The other `canctl-`, `compare-`, `crashpoints-`, `demo-`, `fe-crash-`, `fuzz-` and `poison-` logs are
earlier runs of the same tests on the same day, kept so nothing is cherry-picked. Where a number in
the docs comes from one of them, the doc names the file.
