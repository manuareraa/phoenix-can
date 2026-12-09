# Why this matters, with sources

Tags: [V] read in the linked source; [S] seen only in a search summary (the FTTI items in section 5 come from secondary sources); [I] our inference. We give no CAN-driver failure rate
because we found none. What is claimed and what is not is listed at the end.

## 1. Drivers are where operating systems fail

- [V] Nooks (Swift, Bershad, Levy, SOSP 2003): "In Windows XP, for example, drivers cause 85%
  of recently reported failures" (citing Short 2003).
  <https://pages.cs.wisc.edu/~swift/papers/improving-reliability.pdf>
- [V] Chou et al. (SOSP 2001), as summarised by Herder et al. in ;login:: about 70% of an OS is
  driver code, with error rates 3 to 7 times higher than other code.
  <https://files.usenix.org/s3fs-public/cdn/618-herder.pdf>
- Counterpoint [S, read in a search summary, not the paper]: Palix et al. found the Linux driver fault rate per line has since fallen
  below other kernel areas; drivers still hold the most faults because there is so much driver
  code. <https://arxiv.org/abs/1407.4346>. These are desktop/server studies from 2001–2011:
  motivation, not a 2026 CAN statistic.

## 2. Real CAN drivers do get stuck

- [V] Linux `mcp251xfd` (2023, netdev): after a bus error "sometimes the system got stuck and
  refused to send any more packets"; the interface had to be taken down and up.
  <https://lists.openwall.net/netdev/2023/07/11/295>
- [V] Linux `m_can` on Intel Elkhart Lake (Jan 2025 patch, "Control tx flow to avoid message
  stuck"): at 1 Mbit/s and ~40% load, messages "sometimes never reached the receiver during
  long test runs". <https://lkml.iu.edu/hypermail/linux/kernel/2501.1/11089.html>
- [I] These are bugs reported under stress (with patches proposed), not field crash rates. They show the kind of
  fault a driver process can hit in long runs.

## 3. Lost communication has safety consequences

- [V] NHTSA recall 22V865: 62,909 Jeep Wrangler 4xe, subject "Communication Loss May Cause
  Engine Shutdown". <https://static.nhtsa.gov/odi/rcl/2022/RCLYLY-22V865-4187.pdf>. The
  root cause is not stated in what we read; we do **not** say it was a CAN driver.
- [V] Ford Bronco Sport (~230,000, Dec 2025): an internal network wake-up in a narrow timing
  window triggers a memory protection fault and a blank instrument cluster; fixed by a
  software update. <https://www.wardsauto.com/news/ford-recalls-230k-bronco-sport-suvs-blank-instrument-cluster-nhtsa/806733>
- [I] So: communication-software faults reach safety recalls. Not: driver crashes cause recalls.

## 4. What QNX gives today, and the gap

- [V] QNX 8.0 docs: a faulty driver is stopped by the MMU, the microkernel can alert the High
  Availability Manager, and "A HAM can then restart the driver".
  <https://qnx.com/developers/docs/8.0/com.qnx.doc.ham/topic/intro_SOFTWARE.html>.
  "You can usually stop and restart a driver without rebooting the system."
  <https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.user_guide/topic/os_intro_Unique.html>
- [V] Those pages say nothing about client sessions or data in flight. Our measurement of a
  plain restart (our own one-process driver, `tools/ctucan-mono.c`, that resets the controller at start, CAN FD 64 B at 2500 frames/s
  each way, 20000 each way, 40 kill -9 scheduled 300 ms apart): under QPLMS, 36 kills landed and
  **651 RX and 36 TX frames were lost, with 36 RX / 24 TX client errors**; Phoenix in the same run,
  37 kills: 0 / 0 / 0 (`docs/results/compare-20261204-160010.log`, the run the README uses). An
  earlier set-up that ends the traffic sooner (33–34 kills landed) gives the same picture under HAM
  (644 RX / 32 TX lost) and QPLMS (576 / 42); those are different runs, not the same run counted
  twice ([DESIGN.md](DESIGN.md#results-qemu-822-vm-scriptscomparesh-2026-12-04)).
- [V] QNX 8.0 also ships QPLMS (Process Launch and Monitor Service), which starts processes,
  restarts them on death and kills and restarts them when their heartbeat stops
  (<https://www.qnx.com/developers/docs/8.0/com.qnx.doc.plms/topic/config_plms.html>). Phoenix
  uses it as its default supervisor. [I] Like HAM, it restarts the process; keeping the client
  sessions and the frames in flight is up to the driver, which is what Phoenix adds.
- [I] We are not aware of a stateful driver restart that keeps in-flight frames and client
  sessions in QNX's documented HAM or QPLMS facilities. A quick search is not proof.
- [V] These numbers measure our drivers, not QNX software: HAM and QPLMS only restart the process,
  and the baseline loses about the same frames under either.

## 5. Why a real-time OS, and why milliseconds matter

- [S, secondary sources: the standard is paywalled and we did not read it] ISO 26262 defines
  the fault tolerant time interval (FTTI) as the time from a fault to a
  possible hazard; detection plus reaction must fit inside it. There is no universal value: it
  comes from each item's hazard analysis. Published illustrations use about 0.5 s for steering. <https://www.jtekt.co.jp/e/engineering-journal/assets/1017/1017e_07.pdf>,
  <https://saemobilus.sae.org/content/2019-01-0110>
- [I] Phoenix's back end serves again 2.3–13.7 ms after a kill in the kernel-trace timing (160 kills
  at 500 frames/s, 8 runs × 20, on QEMU; at 100 frames/s with idle CPUs the median is 11.5 ms and the worst 42.7 ms), with no
  frame lost or doubled.
  That leaves room inside sub-second budgets, but each item must be analysed; this is no
  certification and no ASIL claim.
- [I] Process isolation is the memory part of "freedom from interference" between parts of
  different criticality, which is what a microkernel like QNX's provides by design. Phoenix adds
  the privilege part: under its QNX security policy only the back end may touch the controller,
  and only while it sets up; while serving it has no hardware ability at all
  ([DESIGN.md](DESIGN.md#least-privilege-a-qnx-security-policy)).
- [I] A hang is as bad as a crash for a bus that needs a frame every few ms. With the QPLMS
  heartbeat a stuck back end is replaced in a few hundred ms (two missed 100 ms beats, the
  documented minimum interval), still lossless ([DESIGN.md](DESIGN.md#hang-recovery-the-qplms-heartbeat)).
- [V] It holds up over time, not only for one kill: one hour of random faults (15,332: kill -9,
  hangs caught by the heartbeat, live updates, about 4 a second) with 0 frames lost, duplicated or
  corrupt and 0 client errors in either direction ([log](results/soak-20261209-055450.log), `scripts/soak.sh`).

## 6. Who would use it

- [I] High-end ECUs, gateways and robots that run QNX 8.0 on SoCs with an MMU, where a CAN
  driver is a process. Small MCU-based AUTOSAR ECUs have no MMU and no restartable drivers,
  so they are out of scope.
- [I] The same back-end swap is a live-update path: replace the back-end binary while the front
  end and every client session stay up. MINIX 3 describes the same idea for embedded systems
  [V, Herder et al. above]. We found no source showing demand for this in vehicles.
- [I] Diagnostic and flashing sessions are where one lost frame costs the most: UDS over ISO-TP
  moves a firmware image in long multi-frame messages, and a single lost frame aborts the message
  and usually the session. [V, QEMU] `scripts/flash.sh` shows it: a 1 MiB download from a tester to
  an ECU completes with a matching SHA-256 across 9 kills and a live update of Phoenix, with an
  unchanged tester, no retries and about the time of a fault-free run; on our one-process driver
  the same session aborts within the first two kills, and a tester that retries whole blocks needs
  4 retries and 23–32% more time (two runs: [1](results/flash-20261209-053957.log),
  [2](results/flash-20261209-065825.log)). Who benefits: test benches, end-of-line flashing
  stations and gateways on QNX that flash other ECUs. We found no field data on how often a
  driver fault spoils a real flashing session.

## 7. Prior art we build on

Transparent driver restart is not new. [V] MINIX 3's reincarnation server (stateless drivers,
same ;login: article); shadow drivers (Swift et al., OSDI 2004, recovery in seconds,
<https://www.usenix.org/legacy/event/osdi04/tech/swift/swift_html/index.html>); CuriOS [S]
(OSDI 2008, client state kept outside the server,
<https://usenix.org/event/osdi08/tech/full_papers/david/david.pdf>); seL4 Summit 2025
(driver requests in shared memory kept across a driver restart,
<https://sel4.systems/Summit/2025/slides/towards-dependable.pdf>). What Phoenix adds: the
**controller's own state** (RX FIFO, TX buffer) survives the restart instead of being reset,
exactly-once frames with no duplicates, on a QNX 8.0 CAN FD driver, measured frame by frame.

Other QNX 8.0 work seen on 2026-12-09 [V, public pages]: `NikhilGogu/qnx-ctucanfd`, a `libcan`
driver for the same QEMU controller, restarts the driver under a supervisor and clients reopen;
its README says frames queued in the dead driver are lost. `tpm-tis` makes a TPM driver
restartable without resending a command that may have run. Phoenix differs in keeping the CAN
controller's own state across the restart, so frames are neither lost nor repeated.

## Not claimed

No CAN-driver failure rate; no recall caused by a CAN driver; no typical FTTI value; no
ISO 26262 or IEC 61508 compliance; no novelty for driver restart as an idea; no protection
from bus faults, a bad controller state, or a whole-SoC failure; no timing on real silicon.
The technical limits are listed once, in [DESIGN.md › Not claimed](DESIGN.md#not-claimed).
