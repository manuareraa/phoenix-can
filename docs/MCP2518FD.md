# MCP2518FD back end: design (not built)

Status 2026-12-04: **blocked on hardware** (Raspberry Pi 5 + an MCP2518FD CAN FD HAT, on the
shopping list). Nothing here is tested. Facts are tagged: [V] checked in a primary source,
[I] our inference, [?] to check against the Microchip datasheet (DS20005688) and errata
before any code is written.

## Why it is different from CTU CAN FD

The CTU core sits on PCI: one MMIO read pops one RX word. The MCP2518FD sits on SPI: every
register or RAM access is an SPI transaction from the back end, and the controller keeps
its FIFOs in its own RAM [V, general MCP251xFD architecture]. Three things change for
recovery:

1. **Reading an RX object does not pop it** [I/?]. The host reads the object at the FIFO's
   user address, then sets UINC in the FIFO control register to advance the tail. So a
   crash between "read" and "UINC" leaves the frame in the FIFO, and a naive restart reads
   it again: a **duplicate**, not a loss. (CTU's risk was the opposite: a loss.)
2. **TX has a transmit event FIFO (TEF)** [?]: each sent frame can log an event carrying the
   sequence number the host put in the TX object. That is a better "did it leave?" signal
   than CTU's single TX_STATUS, because it survives several frames in flight.
3. **SPI transfers can be cut by a kill.** A kill mid-transfer leaves the controller with a
   partial SPI command. CS going high ends the command [?]; a write cut before CS rises
   must be assumed not done, a read cut has no side effect on the controller [I].

## RX: exactly once with UINC

Shared-memory staging gets one more field, `fifo_ci`: the FIFO index (FIFOCI in the FIFO
status register [?]) of the frame being handled.

1. read FIFO status; if not empty, `fifo_ci = FIFOCI`, `st_active = 1`;
2. read the object at the user address into staging;
3. copy to the RX ring slot, publish `rx_head` (release), set `st_published = 1`;
4. write UINC;
5. `st_active = 0`.

At start, if `st_active`:

| controller FIFOCI | st_published | meaning | action |
|---|---|---|---|
| == fifo_ci | 0 | died before publishing | re-read and publish (frame still there) |
| == fifo_ci | 1 | died between publish and UINC | write UINC only, **do not publish** |
| != fifo_ci | any | UINC already done | clear staging |

This is the analogue of CTU's `rx_after_commit` case, with the duplicate risk handled by
`st_published` instead of a pointer delta. No single-instruction trick is needed, because
the read is not destructive.

## TX: exactly once with the TEF

Put the TX ring seq (low bits) into each TX object's SEQ field [?: SEQ width differs between
MCP2517FD and MCP2518FD; check]. Keep up to N frames in flight. At start, drain the TEF: every
event's seq marks that frame done (`tx_done` moves past it). Frames in the TX FIFO without a
TEF event are still queued in the controller: leave them, do not resend. Frames in the ring
that never reached the TX FIFO (journal shows not written, or the FIFO's head did not move)
are sent normally. This keeps order and allows more than one frame in flight, which the CTU
back end does not.

## Things to check first on the board

- [?] The exact UINC / FIFOCI / user-address semantics and whether reading FIFO status has
  side effects.
- [?] TEF SEQ width and whether TEF can overflow while no back end runs (size it for the
  restart time).
- [?] SPI read CRC mode and the known MCP251xFD SPI errata (the Linux mcp251xfd driver carries
  workarounds; read the errata sheet, do not copy code: the Linux driver is GPL).
- [?] Behaviour of a cut SPI write (kill with CS low): does the host's SPI controller release CS
  when the process dies? On QNX this depends on the SPI driver (it is another process [I]),
  which is good: the SPI server finishes or aborts the transfer, not our dead process.
- Interrupt: the INT pin goes to a GPIO; a restarted back end must re-arm it and read the
  interrupt flags it missed.

## Test plan (same harness)

The crash points map one-to-one: `rx_after_read` (step 2→3), `rx_after_commit` (3→4),
`rx_after_uinc` (4→5), `tx_after_load`, `tx_after_request`, `tx_after_tef_read`. Same
negative control (recovery compiled out must show duplicates and losses), and the same
`compare.sh` against a one-process driver restarted by HAM.
