# Baseline strength, 20 runs per setup (2026-12-06)

Question: how much of Phoenix's 0-lost result is just "a better conventional driver would do the same"?
This page puts Phoenix next to the strongest conventional setups we could build, 20 runs each.
Raw logs: `baseline-20/` (20 `compare-*.log`, the loop log `baseline-20-20261206-075519.log`, the per-run list `.runs`, the table `.md`).
Code: `scripts/baseline-20.sh`, `scripts/compare.sh`, `scripts/baseline-summary.py`, `tools/phoenix-harness.c` (`-R`), commit 4b24c43.
Run on the QEMU 8.2.2 VM (KVM, x86_64, CTU CAN FD model), one `compare.sh` per run, about 64 s each.

## Setups

All conventional setups use `ctucan-mono`: one process, driver and resource manager together, private memory, so a kill takes the queues with it.

| setup | supervisor | on restart | client after an error |
|---|---|---|---|
| restart | QPLMS | resets the core, re-initialises | reopens the device after 500 us |
| restart-fast | QPLMS | resets the core | reopens in a tight loop, no pause |
| noreset | QPLMS | `-n`: does not reset an enabled core | reopens after 500 us |
| noreset-fast | QPLMS | `-n` | tight reopen loop |
| ham-fast | HAM (QNX High Availability Manager) | resets the core | tight reopen loop |
| Phoenix | QPLMS | back end recovers without a core reset; front end keeps the queues | the client keeps its file descriptor open, nothing to reopen |

Every run: 10000 frames each way at 2000/s, `kill -9` of the driver process 8 times, 500 ms apart.
"noreset" is the strongest conventional trick we know for a CAN driver: the core keeps its bus state, so only frames that arrive while no process exists can be lost.

## Result (median, min-max over 20 runs)

| setup | RX lost | TX lost | client errors | outage median ms | outage worst ms | on-time RX % | on-time TX % | runs with 0 lost both ways |
|---|---|---|---|---|---|---|---|---|
| restart | 107 (94-533) | 2 (1-8) | 16 (16-16) | 7.01 (5.87-8.42) | 8.19 (6.82-163.03) | 98.925 (93.270-99.060) | 99.975 (91.540-99.990) | 0 of 20 |
| restart-fast | 128 (112-149) | 3 (1-9) | 16 (16-16) | 8.27 (7.00-9.03) | 9.68 (7.99-15.68) | 98.720 (98.510-98.880) | 99.945 (99.720-99.980) | 0 of 20 |
| noreset | 25 (0-426) | 3 (0-6) | 16 (16-16) | 6.92 (6.25-8.30) | 12.64 (7.17-139.22) | 99.745 (93.850-100.000) | 99.960 (87.600-100.000) | 0 of 20 |
| noreset-fast | 28 (0-89) | 2 (0-8) | 16 (16-16) | 8.28 (7.34-10.70) | 14.07 (8.41-123.47) | 99.720 (94.070-100.000) | 99.960 (92.020-99.990) | 0 of 20 |
| ham-fast | 137 (124-156) | 2 (0-6) | 16 (16-16) | 8.82 (8.25-9.92) | 9.99 (8.74-15.24) | 98.630 (98.440-98.760) | 99.940 (99.750-100.000) | 0 of 20 |
| Phoenix | 0 (0-0) | 0 (0-0) | 0 (0-0) | 6.95 (6.09-8.99) | 7.92 (6.40-10.75) | 100.000 (97.380-100.000) | 100.000 (93.210-100.000) | 20 of 20 |

Outage = kill to next delivered frame, larger of RX and TX. Client errors = RX and TX threads together (2 per kill x 8 kills = 16 for every conventional setup, by construction: each thread sees one error per kill).
On-time = share of the 10000 frames that arrived within 10 ms of release.
Duplicated frames over all runs: 0 in every setup. Unknown ("garbage") frames summed over 20 runs: noreset 2305, noreset-fast 1561, all others 0.

## What this says

- [V] No conventional setup reached 0 lost frames in both directions in any of the 20 runs. Phoenix did, in 20 of 20, with 0 client errors.
- [V] The strongest baselines are `noreset` and `noreset-fast`: median RX loss falls from about 110-140 (reset) to about 25-28, and single runs reach 0 RX lost. TX loss is small everywhere (median 2-3); [I] probably because the harness TX thread is paced and the kernel queues the writes while the process restarts.
- [V] Client errors do not go away with a faster reopen: 16 per run in every conventional setup. The application sees every kill.
- [V] Tight reopen does not help; restart-fast and ham-fast lose slightly more RX than restart (about 128-137 against 107). Our reading [I]: the client spins on the device while the driver is still coming up, and the QEMU model has frames arriving into a fresh core with an empty FIFO either way.
- [V] `noreset` pays another price: 1561-2305 frames the harness could not match to anything it had sent. [I] These are most likely frames read from a core whose receive FIFO or pointer state the restarted process did not agree with; we did not trace the cause. A real driver would also have to deal with that.
- [V] HAM (ham-fast) is no better than QPLMS here. It restarts the same single process; the cost is the lost queue, not the supervisor.
- [V] Outage time (kill to next delivered frame) is similar for all setups, 6-9 ms median. Phoenix does not win on outage time; it wins on what happens to frames and clients during it.
- [V] Phoenix is not flawless on time: its worst runs were 97.380 % on-time RX (`compare-20261206-075732.log`, the third run in the list: 262 frames late, none lost) and 93.210 % on-time TX. Late frames were delivered, not lost. We have not found the cause of those two runs; a noisy VM host is the obvious suspect [I] but we did not test that.
- Worst outliers of the conventional setups (163 ms, 139 ms, 123 ms single outages) are one-off; the medians are the figure to read.

## Limits of this comparison

- One VM, one CAN model (QEMU CTU CAN FD, two cores on one virtual bus), one load (2000 frames/s each way). No real bus, no real controller timing.
- The conventional drivers are ours (`ctucan-mono` is our own code with the same hardware layer as Phoenix's back end), so "strongest conventional" means strongest we could build, not every driver on the market.
- The loop was run once, on 2026-12-06, with the code at 4b24c43. The logs have a few lines cut short (tee writes racing the summary grep); `baseline-summary.py` skips incomplete lines and the complete copy of each line is used.
- Medians over 20 runs are quoted with ranges; no significance test was done.
- There is no HAM + no-reset setup; HAM made no difference with reset, so we did not add it.
- The no-reset setups do not flush the RX FIFO at start; a careful driver would, which would trade the garbage frames for more lost ones. Not traced.
- The outage clock starts at the kill command, before the kernel has torn the process down (restart-fast's TX outage median is 0.14 ms). This applies to every setup the same way.
- The `.runs` file lists the log paths in the worktree the loop ran in (`driver-gaps-base/logs`); the committed copies are the same files in `baseline-20/`.
