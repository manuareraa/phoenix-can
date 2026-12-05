# Phoenix CAN

A CAN FD driver for **QNX 8.0** whose back end survives its own crashes and hangs with nothing lost
or duplicated for its clients, and recovers from a stuck controller by resetting it.

**Category fit (Low-level, QNX Driver Development Kit):** Phoenix implements the DDK's CAN client
contract (`<sys/can_dcmd.h>` devctls on `/dev/canN/rx0` and `tx0`), so the SDP's stock `canctl`
works unchanged. It replaces only the resource-manager half of the DDK's `libcan`, because that half
runs in the same process as the hardware code and dies with it
([why](docs/RUNNING.md#how-phoenix-fits-the-qnx-driver-development-kit)).

**What's new compared with QPLMS or HAM alone:** they restart a crashed driver. HAM's client
recovery library (`ha_attach`, `ha_ReConnectAttach`) lets each client reconnect and rebuild its own
state, with client code. Phoenix works on the driver side and makes the restart invisible to
unchanged clients: they keep their file descriptors, and every frame in the controller's FIFO or in
flight is delivered exactly once. When a restart can't fix a fault (a wedged controller), it moves up
to a controller reset and then raises an alarm through QPLMS.

| kill -9 under load, QPLMS restarts the driver | RX lost | TX lost | client errors | RX E2E faults | RX on time ≤ 10 ms |
|---|---|---|---|---|---|
| one-process driver, resets the controller at start (what drivers do) | 651 | 36 | 36 RX / 24 TX | 36 | 96.7% |
| one-process driver, **keeps** the controller as it is | 281 | 37 | 36 RX / 24 TX | 513 (499 of them garbage frames that fail the integrity check) | 98.6% |
| **Phoenix** | **0** | **0** | **0** | **0** | **100%** |

One run, `docs/results/compare-20261204-160010.log`: CAN FD 64-byte frames, 20000 each way at
2500/s, 40 kills scheduled (36 landed on each baseline, 37 on Phoenix). Five more runs on the final
code (`compare-20261205-101835.log` to `-102310.log`, 34 or 35 kills landed in each): restart-at-start lost
603–639 RX frames, keep-as-is lost 153–879 with 348–1248 garbage frames, Phoenix 0 every time.
Other runs, HAM and our own supervisor give the same picture: [DESIGN.md › Results](docs/DESIGN.md#results-qemu-822-vm-scriptscomparesh-2026-12-04).

Also measured, each with a negative control that fails:
- **1173 kills at 7 exact crash windows** in the RX and TX paths, plus 836 at random points:
  0 lost, 0 duplicated, 0 corrupt at the tested rates. With recovery compiled out, the same tests lose and
  duplicate frames.
- **Hangs:** a QPLMS heartbeat that only beats while both RX and TX are moving catches a stuck back
  end; serving again in about 220 ms, 0 lost.
- **Wedged controller** (TX stuck until the controller is re-initialised): restart, then controller
  reset, then alarm. With one wedge, TX was out about 2.5 s and 0 frames were lost. Without the ladder,
  2609 of 4000 frames were lost. With a permanent wedge: 3 resets, then the alarm, QPLMS marks the
  health component FAULT, RX keeps flowing, and an operator clear brings TX back.
- **Least privilege** (QNX security policy): the front end has no hardware access at all, and the back
  end drops its own after set-up. **Live update** of the back end under load, 0 lost.
  **Kernel trace:** kill → serving in 2.3–13.7 ms (160 kills at 500 frames/s); the same with the
  back end at SCHED_FIFO 20 and memory locked, under the policy (3.1–4.1 ms). With idle CPUs at
  100 frames/s it is slower (median 11.5 ms, worst 42.7 ms), and the trace shows why: the kernel
  takes longer to tear down the dead process.
- **Hot standby** (optional, `config/phoenix-standby.plms`): because the state lives outside the
  process, a second back end waits, already set up, on a robust mutex in the shared memory and takes
  over when the serving one dies, without a new process. Median kill → serving 0.9 to 5.4 ms
  against 10.5 to 17.4 ms for a plain restart in the same run (seven runs, 0 lost; 1.9 to 16 times
  faster); a better worst case is not claimed.
- **A second controller:** `phoenix-be-sja` drives an SJA1000 (classic CAN, port I/O, QEMU
  `kvaser_pci`) behind the same front end, clients and harness. Its exactly-once uses no device
  query: a 2-instruction section with interrupts off. In three runs (240 crash-point
  deaths, 90 random kills) no frame was lost or duplicated by a kill; one run lost one frame to a
  counted FIFO overrun during an emulator stall. The same kills without interrupts-off went wrong
  22 times ([docs/SJA1000.md](docs/SJA1000.md)). QEMU only.
- **Do the tests catch real bugs?** An AI model read the recovery code and wrote 30 realistic bugs;
  the suite caught 22. Two of the misses showed real gaps in our tests, now closed: **26 of 30**
  caught. A second round by a stronger model, 30 new bugs: 24 caught, two more real gaps found and
  closed, **26 of 30**; the other 4 make no difference on x86 or in any reachable case, each argued
  ([ai/README.md](ai/README.md)). The AI tests the tests; it is not in the driver.
- **Boot image:** `scripts/boot-image.sh` builds a fresh QNX 8.0 image with `mkqnximage` in which
  QPLMS starts Phoenix at boot. Nothing is copied or started by hand.

![Phoenix CAN architecture: clients, phoenix-fe resource manager, shared memory, phoenix-be restarted by QPLMS, CTU CAN FD controller not reset](docs/architecture.svg)

**How:** `phoenix-fe` is the resource manager at `/dev/canN/rx0` and `tx0`, with the stock
`<sys/can_dcmd.h>` devctls, so the SDP's own `canctl` works. It never touches hardware. `phoenix-be`
owns the controller and keeps all its state in shared memory. A new back end does **not** reset an
enabled controller. It reads what the hardware kept: frames waiting in the RX FIFO, and the TX buffer
state that says whether the in-flight frame left. Exactly-once RX relies on one x86 `MOVS` per FIFO
word, so **it is x86 only** ([why](docs/DESIGN.md#rx-exactly-once-on-other-cpus)).

**Run it:** `VM_IP=<target> scripts/phoenix-demo.sh` kills the back end 4 times while stock `canctl`
reads 30 frames in order, once each. `scripts/all-tests.sh` runs every test into one log.
Set-up and test list: [docs/RUNNING.md](docs/RUNNING.md).

**Use the pattern in your own driver:** [`template/`](template) is a small restartable back end
(versioned shared-memory state, journal plus "ask the device", QPLMS restart and heartbeat, privilege
drop) that runs without hardware. [docs/CODELAB.md](docs/CODELAB.md) walks through it step by step,
with Phoenix as the worked example. `scripts/template.sh` kills it at every crash window on QNX 8.0.

**Not claimed:** anything on real silicon (every number here is from QEMU 8.2.2's CTU CAN FD model); real-bus timing; bus-off; a front-end crash being invisible (clients see it);
exactly-once RX off x86; RX frames sent while the controller is being reset (the reset rung accepts
that loss, and E2E flags it); any safety certification ([what that would need](docs/SAFETY.md)). Restartable drivers are an old idea (MINIX 3,
Nooks). What Phoenix adds is keeping the controller's own state across the restart on QNX, measured
frame by frame. Full list: [DESIGN.md › Not claimed](docs/DESIGN.md#not-claimed).

Docs: [DESIGN.md](docs/DESIGN.md) (design and every result) · [RUNNING.md](docs/RUNNING.md) (set-up,
tests, QNX evidence) · [CODELAB.md](docs/CODELAB.md) (make your own driver restartable) ·
[SAFETY.md](docs/SAFETY.md) (fault model, measured recovery times, freedom from interference; no certification) ·
[IMPACT.md](docs/IMPACT.md) (why it matters, sources) ·
[MCP2518FD.md](docs/MCP2518FD.md) (planned Raspberry Pi 5 back end, untested).

Licence: Apache-2.0. Written from register facts read from QEMU's CTU CAN FD model; no code copied
from its GPL headers.
