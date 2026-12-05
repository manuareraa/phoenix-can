----------------------------- MODULE PhoenixCAN -----------------------------
(***************************************************************************)
(* Phoenix CAN: crash recovery of the RX and TX paths, model-checked with  *)
(* TLC for bounded sizes. Hand-written from src/phoenix_be.c,              *)
(* src/phoenix_fe.c and include/phoenix_shm.h; docs/FORMAL.md maps every   *)
(* action below to the C function and lines it stands for.                 *)
(*                                                                         *)
(* One action = one shared-memory store or one controller register access  *)
(* in the C code, so SIGKILL (BeCrash / FeCrash) can land between any two  *)
(* of them. Where an action groups a read with the store that follows, the *)
(* read is of a value no other process can change at that moment (see the *)
(* comment on the action), so a kill between them is the same as a kill   *)
(* before the action.                                                      *)
(*                                                                         *)
(* Not modelled (see docs/FORMAL.md): heartbeat/QPLMS timing, crash-loop   *)
(* guard (st_drop, snapshots), escalation ladder and controller resets,    *)
(* counters other than c_rx_lost, multiple client readers, reply failure,  *)
(* the hot standby as a second process (the restart path takes the same    *)
(* lock), weak memory ordering (the model is sequentially consistent).     *)
(* RX_FR_CTR is hwn: in the model every frame arrives whole and is stored  *)
(* (no overrun), the counter is never cleared, and it does not wrap.       *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS
    NRX,            \* frames the controller receives from the bus
    NTX,            \* frames the client writes
    W,              \* FIFO words per RX frame (header word + data words)
    RING,           \* RX ring entries (PH_RING, scaled down)
    TXRING,         \* TX ring entries (PH_RING, scaled down)
    STAGE_MAX,      \* staging words (PH_STAGE_MAX, scaled: W means "big enough")
    MaxBeCrash,     \* back-end kills allowed in one behaviour
    MaxFeCrash,     \* front-end kills allowed in one behaviour
    MaxTxErr,       \* TX attempts the bus may refuse (TX_STATUS = ERR)
    ATOMIC_POP,     \* TRUE: FIFO pop + staging store is one step (x86 MOVS)
                    \* FALSE: a load, then a store (any CPU without MOVS)
    CODE_ATOMIC,    \* value of PH_READ_STORE_ATOMIC compiled into rx_recover
    TX_RECOVERY,    \* "journal" (the code) or "naive" (control: always resend)
    ROBUST,         \* be_lock is a robust mutex (the code: TRUE)
    MUTANT,         \* "none" or the id of an AI mutant expressed in the model
    RX_QUIET_IN_FLUSH,\* TRUE: no frame arrives inside the flush's read window (old code:
                      \* between ctu_rx_pending() and RRB; new code: from the first RX_FR_CTR
                      \* read to the second). An extra assumption, used only to separate cases.
    OLD_FLUSH       \* TRUE: the recovery flush as it was (pending, RRB, count: Findings 1, 2)
                    \* FALSE: rx_flush() with RX_FR_CTR and the shared-memory flush record

RPPMOD == 16        \* the controller's RX read pointer wraps (12-bit field, scaled)
NONE   == 0         \* frame id 0 = no frame / garbage

VARIABLES
    \* ---- controller (survives a back-end death) ----
    fifo,           \* RX FIFO: sequence of words <<frame, index>>, index 0 = header
    rpp,            \* RX read pointer (RX_POINTERS.RPP), in words, mod RPPMOD
    hwn,            \* frames received from the bus so far (1..NRX in order)
    txbuf,          \* TX buffer 0: [st |-> "ETY"/"RDY"/"TOK"/"ERR", f |-> frame]
    bus,            \* frames that left on the bus, in order
    txerr,          \* bus refusals used
    \* ---- shared memory /phoenix-canN ----
    generation, lock,
    rx_head, rx_tail, rxslot,
    st_active, st_seq, st_start, st_n, st_words,
    c_rx_lost,
    st_flush, fl_c1, fl_n, fl_base,  \* flush record: st_flush, st_flush_c1, st_flush_n, st_flush_base
    tx_head, tx_done, txslot, journal,
    q, q_head, q_tail,
    \* ---- back end, process-local (lost on a kill) ----
    rx,             \* RX/main thread: pc and locals
    tx,             \* TX thread: pc and locals
    txgo,           \* tx_go semaphore posted (the TX thread may run)
    \* ---- front end, process-local ----
    fe,
    \* ---- client ----
    crx,            \* frames the client read, in order
    cw,             \* next frame id the client writes
    \* ---- ghost (bookkeeping for the properties, not in the code) ----
    becr, fecr,     \* kills used
    replyCr,        \* front-end kills between a reply and its commit
    D,              \* frames that lost a FIFO word (word left the FIFO, not staged)
    txIntended,     \* what the client asked to send, per TX ring seq
    overOk          \* overcount the code is allowed: frames that arrived inside a flush read
                    \* window (c1..p1 or p2..c2), plus kills between the skip count and its clear

hwv    == <<fifo, rpp, hwn, txbuf, bus, txerr>>
shmrx  == <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words, c_rx_lost>>
shmtx  == <<tx_head, tx_done, txslot, journal>>
shmfl  == <<st_flush, fl_c1, fl_n, fl_base>>
shmo   == <<generation, lock, q, q_head, q_tail>>
locv   == <<rx, tx, txgo, fe>>
cliv   == <<crx, cw>>
ghv    == <<becr, fecr, replyCr, D, txIntended>>
vars   == <<hwv, shmrx, shmtx, shmfl, shmo, locv, cliv, ghv, overOk>>

Is(m) == MUTANT = m

(* ---------------- helpers ---------------- *)
Min(a, b) == IF a < b THEN a ELSE b
HdrCount == W - 1                     \* CTU_FF_RWCNT of a header word: words after it
                                      \* (any word read as a header is taken to say W-1)
Pending == Len(SelectSeq(fifo, LAMBDA x : x[2] = 0))   \* RX_STATUS.RXFRC: frames not yet started
RxFrCtr == hwn                                          \* RX_FR_CTR: frames stored in the FIFO so far
\* RX_QUIET_IN_FLUSH: steps inside the flush read window (old: pending..RRB; new: c1..c2)
QuietPcs == {"FlushRRB", "FlP1", "FlRec", "FlFlag", "FlRRB", "FlP2", "FlC2"}
WindowPcs == {"FlP1", "FlC2"}   \* between c1 and p1, between p2 and c2 (one read apart)
FifoHead == IF fifo = <<>> THEN <<NONE, 0>> ELSE Head(fifo)
FifoPop  == IF fifo = <<>> THEN fifo ELSE Tail(fifo)
RppPop   == IF fifo = <<>> THEN rpp ELSE (rpp + 1) % RPPMOD
Frames(s) == {s[i][1] : i \in 1..Len(s)} \ {NONE}
Moved == (rpp - st_start + RPPMOD) % RPPMOD   \* ptr_unit taken as known (1 word)
PopPc == IF ATOMIC_POP THEN "Pop" ELSE "PopLoad"
\* read_words(from): total = 0 if unknown yet, else RWCNT(st_words[0]) + 1
TotalFrom(from) == IF from > 0 THEN (IF Is("M05") THEN HdrCount ELSE HdrCount + 1) ELSE 0
\* decode(): a frame is good only if all W words of one frame are staged in order
Decode(total) ==
    IF total = W /\ \E f \in 1..NRX : \A k \in 0..W-1 : st_words[k] = <<f, k>>
    THEN CHOOSE f \in 1..NRX : \A k \in 0..W-1 : st_words[k] = <<f, k>>
    ELSE NONE
RECURSIVE Dedup(_)
Dedup(s) == IF Len(s) <= 1 THEN s
            ELSE IF s[Len(s)] = s[Len(s) - 1] THEN Dedup(SubSeq(s, 1, Len(s) - 1))
            ELSE Append(Dedup(SubSeq(s, 1, Len(s) - 1)), s[Len(s)])
Repeats(s) == Len(s) - Len(Dedup(s))
IsPrefix(a, b) == Len(a) <= Len(b) /\ SubSeq(b, 1, Len(a)) = a
AllRx == [i \in 1..NRX |-> i]

RxInit == [pc |-> "Acquire", rec |-> TRUE, i |-> 0, total |-> 0, w |-> <<NONE, 0>>,
           head |-> 0, frame |-> NONE, k |-> 0, pend |-> 0, c |-> 0]
TxInit == [pc |-> "TGo", done |-> 0, f |-> NONE, st |-> "ETY"]
FeInit == [pc |-> "FStart", tail |-> 0, head |-> 0, qh |-> 0, t |-> 0, th |-> 0, replied |-> FALSE]

Init ==
    /\ fifo = <<>> /\ rpp = 0 /\ hwn = 0 /\ txbuf = [st |-> "ETY", f |-> NONE]
    /\ bus = <<>> /\ txerr = 0
    /\ generation = 0 /\ lock = "free"
    /\ rx_head = 0 /\ rx_tail = 0 /\ rxslot = [i \in 0..RING-1 |-> NONE]
    /\ st_active = 0 /\ st_seq = 0 /\ st_start = 0 /\ st_n = 0
    /\ st_words = [i \in 0..STAGE_MAX-1 |-> <<NONE, 0>>]
    /\ c_rx_lost = 0
    /\ st_flush = 0 /\ fl_c1 = 0 /\ fl_n = 0 /\ fl_base = 0
    /\ tx_head = 0 /\ tx_done = 0 /\ txslot = [i \in 0..TXRING-1 |-> NONE]
    /\ journal = [seq |-> 0, b |-> 0]
    /\ q = <<>> /\ q_head = 0 /\ q_tail = 0
    /\ rx = RxInit /\ tx = TxInit /\ txgo = FALSE /\ fe = FeInit
    /\ crx = <<>> /\ cw = 1
    /\ becr = 0 /\ fecr = 0 /\ replyCr = 0 /\ D = {} /\ txIntended = <<>> /\ overOk = 0

(* ======================= controller (hardware) ======================= *)
\* A frame arrives from the bus: all its words enter the FIFO at once.
HwRx == /\ hwn < NRX
        /\ ~(RX_QUIET_IN_FLUSH /\ rx.pc \in QuietPcs)
        /\ fifo' = fifo \o [k \in 1..W |-> <<hwn + 1, k - 1>>]
        /\ hwn' = hwn + 1
        /\ overOk' = overOk + (IF rx.pc \in WindowPcs THEN 1 ELSE 0)
        /\ UNCHANGED <<rpp, txbuf, bus, txerr, shmrx, shmtx, shmfl, shmo, locv, cliv, ghv>>
\* The controller sends a READY buffer: the frame leaves, TX_STATUS = TOK.
HwSend == /\ txbuf.st = "RDY"
          /\ txbuf' = [txbuf EXCEPT !.st = "TOK"]
          /\ bus' = Append(bus, txbuf.f)
          /\ UNCHANGED <<fifo, rpp, hwn, txerr, shmrx, shmtx, shmfl, overOk, shmo, locv, cliv, ghv>>
\* The bus refuses it (error / arbitration loss reported as ERR): nothing left.
HwErr == /\ txbuf.st = "RDY" /\ txerr < MaxTxErr
         /\ txbuf' = [txbuf EXCEPT !.st = "ERR"] /\ txerr' = txerr + 1
         /\ UNCHANGED <<fifo, rpp, hwn, bus, shmrx, shmtx, shmfl, overOk, shmo, locv, cliv, ghv>>

(* ======================= back end: start ======================= *)
UnchRxSideNF == UNCHANGED <<hwv, overOk, shmtx, tx, txgo, fe, cliv, becr, fecr, replyCr, txIntended>>
UnchRxSide == UNCHANGED shmfl /\ UnchRxSideNF

\* be_acquire: pthread_mutex_timedlock(be_lock); EOWNERDEAD -> pthread_mutex_consistent.
BeAcquire == /\ rx.pc = "Acquire" /\ lock \in {"free", "dead"}
             /\ lock' = IF lock = "dead" /\ Is("M23") THEN "heldInc" ELSE "held"
             /\ rx' = [rx EXCEPT !.pc = "Gen"]
             /\ UNCHANGED <<hwv, shmrx, shmtx, shmfl, overOk, generation, q, q_head, q_tail, tx, txgo, fe, cliv, ghv>>
\* be_run: atomic_fetch_add(&s->generation, 1)
BeGen == /\ rx.pc = "Gen" /\ generation' = generation + 1
         /\ rx' = [rx EXCEPT !.pc = "R0"]
         /\ UNCHANGED <<hwv, shmrx, shmtx, shmfl, overOk, lock, q, q_head, q_tail, tx, txgo, fe, cliv, ghv>>

(* ======================= back end: RX recovery (rx_recover) ======================= *)
\* Reads st_active, rx_head, st_seq, st_nwords, st_start_ptr, RX_POINTERS: all written
\* only by this (single) back end, so stable; then at most one store.
Published == IF Is("M03") THEN rx_head > st_seq + 1 ELSE rx_head # st_seq
BeRecDecide ==
    /\ rx.pc = "R0"
    /\ LET n == st_n
           cons == Moved
       IN  IF st_flush = 1 THEN                        \* rx_flush_finish(b, 0): repeat RRB, count
              /\ rx' = [rx EXCEPT !.pc = "FlRRB"] /\ UNCHANGED st_active
           ELSE IF st_active = 0 THEN
              /\ rx' = [rx EXCEPT !.pc = "Serve"] /\ UNCHANGED st_active
           ELSE IF Published THEN
              /\ st_active' = 0 /\ rx' = [rx EXCEPT !.pc = "Serve"]
           ELSE IF cons = n /\ (IF Is("M04") THEN TRUE ELSE n = 0) THEN
              /\ st_active' = 0 /\ rx' = [rx EXCEPT !.pc = "Serve"]
           ELSE IF cons = n THEN                       \* staging is the whole truth: resume
              /\ rx' = [rx EXCEPT !.i = n, !.total = TotalFrom(n),
                                  !.pc = IF n < TotalFrom(n) THEN PopPc ELSE "Publish"]
              /\ UNCHANGED st_active
           ELSE IF cons = n + 1 /\ CODE_ATOMIC THEN    \* x86: last word already staged
              /\ rx' = [rx EXCEPT !.pc = "RFix"] /\ UNCHANGED st_active
           ELSE IF cons = n + 1 /\ n >= 1 THEN         \* one word read, not stored: skip frame
              /\ rx' = [rx EXCEPT !.k = cons, !.total = HdrCount + 1,
                                  !.pc = IF cons < HdrCount + 1 THEN "Skip" ELSE "SkipCount"]
              /\ UNCHANGED st_active
           ELSE                                        \* state unclear: flush the FIFO
              /\ rx' = [rx EXCEPT !.pc = IF OLD_FLUSH THEN "Flush" ELSE "FlC1"] /\ UNCHANGED st_active
    /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                   shmo, D>> /\ UnchRxSide
\* atomic_store(&s->st_nwords, consumed); then read_words(b, consumed)
BeRecFix == /\ rx.pc = "RFix"
            /\ st_n' = Moved
            /\ rx' = [rx EXCEPT !.i = Moved, !.total = TotalFrom(Moved),
                                !.pc = IF Moved < TotalFrom(Moved) THEN PopPc ELSE "Publish"]
            /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_words,
                           c_rx_lost, shmo, D>> /\ UnchRxSide
\* (void)ctu_rd(RX_DATA): discard the rest of the cut frame, one word per read
BeSkip == /\ rx.pc = "Skip"
          /\ D' = D \cup ({FifoHead[1]} \ {NONE})
          /\ fifo' = FifoPop /\ rpp' = RppPop
          /\ rx' = [rx EXCEPT !.k = rx.k + 1, !.pc = IF rx.k + 1 < rx.total THEN "Skip" ELSE "SkipCount"]
          /\ UNCHANGED <<hwn, txbuf, bus, txerr, shmrx, shmo, shmtx, shmfl, overOk, tx, txgo, fe, cliv,
                         becr, fecr, replyCr, txIntended>>
BeSkipCount == /\ rx.pc = "SkipCount" /\ c_rx_lost' = c_rx_lost + 1
               /\ rx' = [rx EXCEPT !.pc = "SkipClr"]
               /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words,
                              shmo, D>> /\ UnchRxSide
BeSkipClr == /\ rx.pc = "SkipClr" /\ st_active' = 0
             /\ rx' = [rx EXCEPT !.pc = "Serve"]
             /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                            shmo, D>> /\ UnchRxSide
\* pending = ctu_rx_pending()   (a register read: frames can still arrive after it)
BeFlushPend == /\ rx.pc = "Flush"
               /\ rx' = [rx EXCEPT !.pend = Pending, !.pc = "FlushRRB"]
               /\ UNCHANGED <<shmrx, shmo, D>> /\ UnchRxSide
\* ctu_wr(COMMAND, RRB): FIFO emptied, read pointer back to 0
BeFlush == /\ rx.pc = "FlushRRB"
           /\ D' = D \cup Frames(fifo)
           /\ fifo' = <<>> /\ rpp' = 0
           /\ rx' = [rx EXCEPT !.pc = "FlushCount"]
           /\ UNCHANGED <<hwn, txbuf, bus, txerr, shmrx, shmo, shmtx, shmfl, overOk, tx, txgo, fe, cliv,
                          becr, fecr, replyCr, txIntended>>
BeFlushCount == /\ rx.pc = "FlushCount" /\ c_rx_lost' = c_rx_lost + rx.pend + 1
                /\ rx' = [rx EXCEPT !.pc = "FlushClr"]
                /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words,
                               shmo, D>> /\ UnchRxSide
BeFlushClr == /\ rx.pc = "FlushClr" /\ st_active' = 0
              /\ rx' = [rx EXCEPT !.pc = "Serve"]
              /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                             shmo, D>> /\ UnchRxSide

(* ---- the fix: rx_flush(), rx_flush_count(), rx_flush_finish(b, 0) (OLD_FLUSH = FALSE) ---- *)
UnchFl == UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words, c_rx_lost,
                      shmo, D>>
\* c1 = ctu_rd(RX_FR_CTR)
BeFlC1 == /\ rx.pc = "FlC1" /\ rx' = [rx EXCEPT !.c = RxFrCtr, !.pc = "FlP1"]
          /\ UNCHANGED shmfl /\ UnchFl /\ UnchRxSide
\* p1 = ctu_rx_pending()
BeFlP1 == /\ rx.pc = "FlP1" /\ rx' = [rx EXCEPT !.pend = Pending, !.pc = "FlRec"]
          /\ UNCHANGED shmfl /\ UnchFl /\ UnchRxSide
\* st_flush_c1 = c1; st_flush_n = p1 + 1; st_flush_base = c_rx_lost
\* (three stores, one step: none is read while st_flush = 0)
\* M31: RX_FR_CTR read after the pending count (the wrong order), here at the store
BeFlRec == /\ rx.pc = "FlRec" /\ fl_c1' = (IF Is("M31") THEN RxFrCtr ELSE rx.c)
           /\ fl_n' = rx.pend + 1 /\ fl_base' = c_rx_lost
           /\ rx' = [rx EXCEPT !.pc = "FlFlag"]
           /\ UNCHANGED st_flush /\ UnchFl /\ UnchRxSideNF
\* st_flush = PH_FLUSH_RRB; fence
\* M33: no flag before the RRB (the record is never seen by the next start)
BeFlFlag == /\ rx.pc = "FlFlag" /\ st_flush' = (IF Is("M33") THEN 0 ELSE 1) /\ rx' = [rx EXCEPT !.pc = "FlRRB"]
            /\ UNCHANGED <<fl_c1, fl_n, fl_base>> /\ UnchFl /\ UnchRxSideNF
\* rx_flush_count: ctu_wr(COMMAND, RRB)
BeFlRRB == /\ rx.pc = "FlRRB"
           /\ D' = D \cup Frames(fifo)
           /\ fifo' = <<>> /\ rpp' = 0
           /\ rx' = [rx EXCEPT !.pc = "FlP2"]
           /\ UNCHANGED <<hwn, txbuf, bus, txerr, shmrx, shmo, shmtx, shmfl, overOk, tx, txgo, fe, cliv,
                          becr, fecr, replyCr, txIntended>>
\* p2 = ctu_rx_pending()
BeFlP2 == /\ rx.pc = "FlP2" /\ rx' = [rx EXCEPT !.pend = Pending, !.pc = "FlC2"]
          /\ UNCHANGED shmfl /\ UnchFl /\ UnchRxSide
\* arrived = ctu_rd(RX_FR_CTR) - st_flush_c1   (the store into a local: no shared effect)
BeFlC2 == /\ rx.pc = "FlC2" /\ rx' = [rx EXCEPT !.c = RxFrCtr - fl_c1, !.pc = "FlCount"]
          /\ UNCHANGED shmfl /\ UnchFl /\ UnchRxSide
\* c_rx_lost = st_flush_base + st_flush_n + (arrived > p2 ? arrived - p2 : 0)
\* M32: c_rx_lost += ... instead (a flush finished twice is counted twice)
BeFlCount == /\ rx.pc = "FlCount"
             /\ c_rx_lost' = (IF Is("M32") THEN c_rx_lost ELSE fl_base) + fl_n
                             + (IF rx.c > rx.pend THEN rx.c - rx.pend ELSE 0)
             /\ rx' = [rx EXCEPT !.pc = "FlClrA"]
             /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words,
                            shmfl, overOk, shmo, D>> /\ UnchRxSide
\* st_active = 0 (st_drop = 0 too: not modelled)
BeFlClrA == /\ rx.pc = "FlClrA" /\ st_active' = 0 /\ rx' = [rx EXCEPT !.pc = "FlClrF"]
            /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                           shmfl, overOk, shmo, D>> /\ UnchRxSide
\* st_flush = PH_FLUSH_NONE; back to rx_recover, which now finds st_active = 0
BeFlClrF == /\ rx.pc = "FlClrF" /\ st_flush' = 0 /\ rx' = [rx EXCEPT !.pc = "R0"]
            /\ UNCHANGED <<fl_c1, fl_n, fl_base>> /\ UnchFl /\ UnchRxSideNF

\* be_run: recovery done; sem_post(&b.tx_go): the TX thread may run (it does tx_recover)
BeServe == /\ rx.pc = "Serve" /\ txgo' = TRUE
           /\ rx' = [rx EXCEPT !.pc = "Check", !.rec = FALSE]
           /\ UNCHANGED <<hwv, shmrx, shmtx, shmfl, overOk, shmo, tx, fe, cliv, ghv>>

(* ======================= back end: RX service (rx_drain, read_words, publish) ======================= *)
\* while (ctu_rx_pending() > 0) { st_seq = rx_head; ...  (blocks on the interrupt when 0)
BeCheck == /\ rx.pc = "Check"
           /\ Pending > (IF Is("M02") THEN 1 ELSE 0)
           /\ st_seq' = rx_head
           /\ rx' = [rx EXCEPT !.pc = "S2"]
           /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_start, st_n, st_words, c_rx_lost,
                          shmo, D>> /\ UnchRxSide
BeS2 == /\ rx.pc = "S2" /\ st_start' = rpp /\ rx' = [rx EXCEPT !.pc = "S3"]
        /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_n, st_words, c_rx_lost,
                       shmo, D>> /\ UnchRxSide
BeS3 == /\ rx.pc = "S3" /\ st_n' = 0 /\ rx' = [rx EXCEPT !.pc = "S4"]
        /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_words, c_rx_lost,
                       shmo, D>> /\ UnchRxSide
BeS4 == /\ rx.pc = "S4" /\ st_active' = 1
        /\ rx' = [rx EXCEPT !.i = 0, !.total = 0, !.pc = PopPc]
        /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                       shmo, D>> /\ UnchRxSide
\* pop_word, x86: one MOVS reads RX_DATA (pops the FIFO) and stores the staging word.
\* i >= PH_STAGE_MAX: w = ctu_rd(RX_DATA), not stored.
BePop == /\ rx.pc = "Pop"
         /\ IF rx.i < STAGE_MAX
            THEN st_words' = [st_words EXCEPT ![rx.i] = FifoHead] /\ UNCHANGED D
            ELSE UNCHANGED st_words /\ D' = D \cup ({FifoHead[1]} \ {NONE})
         /\ fifo' = FifoPop /\ rpp' = RppPop
         /\ rx' = [rx EXCEPT !.w = FifoHead, !.pc = "Count"]
         /\ UNCHANGED <<hwn, txbuf, bus, txerr, rx_head, rx_tail, rxslot, st_active, st_seq,
                        st_start, st_n, c_rx_lost, shmo, shmtx, shmfl, overOk, tx, txgo, fe, cliv,
                        becr, fecr, replyCr, txIntended>>
\* pop_word, other CPUs: *dst = ctu_rd(RX_DATA) is a load (pops) ...
BePopLoad == /\ rx.pc = "PopLoad"
             /\ IF rx.i < STAGE_MAX THEN UNCHANGED D ELSE D' = D \cup ({FifoHead[1]} \ {NONE})
             /\ fifo' = FifoPop /\ rpp' = RppPop
             /\ rx' = [rx EXCEPT !.w = FifoHead, !.pc = IF rx.i < STAGE_MAX THEN "PopStore" ELSE "Count"]
             /\ UNCHANGED <<hwn, txbuf, bus, txerr, shmrx, shmo, shmtx, shmfl, overOk, tx, txgo, fe, cliv,
                            becr, fecr, replyCr, txIntended>>
\* ... then a store. A kill between the two loses the word (BeCrash adds it to D).
BePopStore == /\ rx.pc = "PopStore"
              /\ st_words' = [st_words EXCEPT ![rx.i] = rx.w]
              /\ rx' = [rx EXCEPT !.pc = "Count"]
              /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_n, c_rx_lost,
                             shmo, D>> /\ UnchRxSide
\* atomic_store(&s->st_nwords, i + 1); if (i == 0) total = RWCNT(w) + 1; loop test
BeCount == /\ rx.pc = "Count"
           /\ st_n' = rx.i + 1
           /\ LET tot == IF rx.i = 0 THEN HdrCount + 1 ELSE rx.total
              IN rx' = [rx EXCEPT !.i = rx.i + 1, !.total = tot,
                                  !.pc = IF rx.i + 1 < tot THEN PopPc ELSE "Publish"]
           /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_active, st_seq, st_start, st_words, c_rx_lost,
                          shmo, D>> /\ UnchRxSide
\* decode(); publish(): wait while the ring is full (reads rx_tail), take head = rx_head
RingRoom == IF Is("M01") THEN rx_head - rx_tail <= RING ELSE rx_head - rx_tail < RING
BePublish == /\ rx.pc = "Publish" /\ RingRoom
             /\ rx' = [rx EXCEPT !.head = rx_head, !.frame = Decode(Min(rx.total, STAGE_MAX)),
                                 !.pc = IF Is("M11") THEN "P11" ELSE "P1"]
             /\ UNCHANGED <<shmrx, shmo, D>> /\ UnchRxSide
\* M11 only: st_active = 0 moved before the slot write
BeP11 == /\ rx.pc = "P11" /\ st_active' = 0 /\ rx' = [rx EXCEPT !.pc = "P1"]
         /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                        shmo, D>> /\ UnchRxSide
\* slot->seq = head; slot->f = *f;  (invisible to the front end until rx_head moves)
BeSlot == /\ rx.pc = "P1" /\ rxslot' = [rxslot EXCEPT ![rx.head % RING] = rx.frame]
          /\ rx' = [rx EXCEPT !.pc = "P2"]
          /\ UNCHANGED <<rx_head, rx_tail, st_active, st_seq, st_start, st_n, st_words, c_rx_lost,
                         shmo, D>> /\ UnchRxSide
AfterPub == IF rx.rec THEN "Serve" ELSE "Check"
\* atomic_store(&s->rx_head, head + 1): the commit point
BeCommit == /\ rx.pc = "P2" /\ rx_head' = rx.head + 1
            /\ rx' = [rx EXCEPT !.pc = IF Is("M11") THEN AfterPub ELSE "P3"]
            /\ UNCHANGED <<rx_tail, rxslot, st_active, st_seq, st_start, st_n, st_words, c_rx_lost,
                           shmo, D>> /\ UnchRxSide
\* atomic_store(&s->st_active, 0)
BeClear == /\ rx.pc = "P3" /\ st_active' = 0 /\ rx' = [rx EXCEPT !.pc = AfterPub]
           /\ UNCHANGED <<rx_head, rx_tail, rxslot, st_seq, st_start, st_n, st_words, c_rx_lost,
                          shmo, D>> /\ UnchRxSide

(* ======================= back end: TX thread (tx_thread, tx_recover, tx_one) ======================= *)
UnchTx == UNCHANGED <<shmrx, shmfl, overOk, shmo, rx, txgo, fe, cliv, ghv>>
TxGo == /\ tx.pc = "TGo" /\ txgo
        /\ tx' = [tx EXCEPT !.pc = IF TX_RECOVERY = "journal" THEN "TR0" ELSE "T0"]
        /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* tx_recover: j = tx_journal; done = tx_done; in flight iff buf+1 != 0 and seq == done
TxRec0 == /\ tx.pc = "TR0"
          /\ LET skip == journal.b = 0 \/ (IF Is("M08") THEN journal.seq > tx_done ELSE journal.seq # tx_done)
             IN tx' = [tx EXCEPT !.done = tx_done, !.pc = IF skip THEN "T0" ELSE "TR1"]
          /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* tx_wait: read TX_STATUS until not READY; TOK -> mark done, else resend
TxRecWait == /\ tx.pc = "TR1" /\ txbuf.st # "RDY"
             /\ tx' = [tx EXCEPT !.pc = IF txbuf.st = "TOK" THEN "TR2" ELSE "T0"]
             /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
TxRecDone == /\ tx.pc = "TR2"
             /\ tx_done' = IF Is("M09") THEN tx.done ELSE tx.done + 1
             /\ tx' = [tx EXCEPT !.pc = "T0"]
             /\ UNCHANGED <<hwv, tx_head, txslot, journal>> /\ UnchTx
\* tx_thread loop: done = tx_done; wait until done != tx_head
TxPick == /\ tx.pc = "T0" /\ tx_done # tx_head
          /\ tx' = [tx EXCEPT !.done = tx_done, !.pc = "T1"]
          /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* f = s->tx[done % PH_RING].f
TxRead == /\ tx.pc = "T1" /\ tx' = [tx EXCEPT !.f = txslot[tx.done % TXRING], !.pc = "T2"]
          /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* tx_one: st = tx_state()
TxState == /\ tx.pc = "T2"
           /\ tx' = [tx EXCEPT !.st = txbuf.st, !.pc = IF txbuf.st # "ETY" THEN "T3" ELSE "T4"]
           /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* ctu_wr(TX_COMMAND, TXCE): set empty (a READY buffer is assumed to ignore it)
TxClear == /\ tx.pc = "T3"
           /\ txbuf' = [txbuf EXCEPT !.st = IF txbuf.st \in {"TOK", "ERR"} THEN "ETY" ELSE txbuf.st]
           /\ tx' = [tx EXCEPT !.pc = "T4"]
           /\ UNCHANGED <<fifo, rpp, hwn, bus, txerr, shmtx>> /\ UnchTx
\* ctu_fill: -1 unless EMPTY; writes the frame words (not sent until TXCR)
TxFill == /\ tx.pc = "T4"
          /\ IF txbuf.st # "ETY"
             THEN tx' = [tx EXCEPT !.pc = "T2"] /\ UNCHANGED txbuf
             ELSE txbuf' = [txbuf EXCEPT !.f = tx.f] /\ tx' = [tx EXCEPT !.pc = "T5"]
          /\ UNCHANGED <<fifo, rpp, hwn, bus, txerr, shmtx>> /\ UnchTx
\* atomic_store(&s->tx_journal, (seq << 4) | (TXBUF + 1))
TxJournal == /\ tx.pc = "T5"
             /\ journal' = [seq |-> tx.done, b |-> IF Is("M06") THEN 0 ELSE 1]
             /\ tx' = [tx EXCEPT !.pc = "T6"]
             /\ UNCHANGED <<hwv, tx_head, tx_done, txslot>> /\ UnchTx
\* ctu_wr(TX_COMMAND, TXCR): EMPTY -> READY
TxCommand == /\ tx.pc = "T6"
             /\ txbuf' = [txbuf EXCEPT !.st = IF txbuf.st = "ETY" THEN "RDY" ELSE txbuf.st]
             /\ tx' = [tx EXCEPT !.pc = "T7"]
             /\ UNCHANGED <<fifo, rpp, hwn, bus, txerr, shmtx>> /\ UnchTx
\* st = tx_wait(); TOK -> done, else (ERR) try again
TxWait == /\ tx.pc = "T7" /\ txbuf.st # "RDY"
          /\ tx' = [tx EXCEPT !.pc = IF txbuf.st = "TOK" THEN "T8" ELSE "T2"]
          /\ UNCHANGED <<hwv, shmtx>> /\ UnchTx
\* atomic_store(&s->tx_done, seq + 1)
TxDone == /\ tx.pc = "T8" /\ tx_done' = tx.done + 1
          /\ tx' = [tx EXCEPT !.pc = "T0"]
          /\ UNCHANGED <<hwv, tx_head, txslot, journal>> /\ UnchTx

(* ======================= front end (phoenix_fe.c) ======================= *)
UnchFe == UNCHANGED <<hwv, shmfl, overOk, rx, tx, txgo, becr, fecr, replyCr, D>>
\* fe_run: if q_head, next = q[q_head-1].seq + 1; if next > rx_tail, rx_tail = next
FeStart == /\ fe.pc = "FStart"
           /\ IF q_head > 0
              THEN LET next == q[q_head].seq + (IF Is("M27") THEN 0 ELSE 1)
                   IN rx_tail' = IF next > rx_tail THEN next ELSE rx_tail
              ELSE UNCHANGED rx_tail
           /\ fe' = [fe EXCEPT !.pc = "FIdle"]
           /\ UNCHANGED <<rx_head, rxslot, st_active, st_seq, st_start, st_n, st_words, c_rx_lost,
                          shmtx, shmo, cliv, txIntended>> /\ UnchFe
\* pump_once (pump thread or a client read; fe.lock makes the front end sequential):
\* tail = rx_tail; head = rx_head. Enabled when there is something to move or deliver.
FePump == /\ fe.pc = "FIdle" /\ (rx_tail # rx_head \/ q_tail # q_head)
          /\ fe' = [fe EXCEPT !.tail = rx_tail, !.head = rx_head,
                              !.pc = IF rx_tail # rx_head THEN "PU1" ELSE "DL0"]
          /\ UNCHANGED <<shmrx, shmtx, shmo, cliv, txIntended>> /\ UnchFe
\* q->seq = tail; q->f = s->rx[tail % PH_RING].f   (published by q_head)
FeQueue == /\ fe.pc = "PU1"
           /\ LET e == [seq |-> fe.tail, f |-> rxslot[fe.tail % RING]]
              IN q' = IF q_head + 1 <= Len(q) THEN [q EXCEPT ![q_head + 1] = e] ELSE Append(q, e)
           /\ fe' = [fe EXCEPT !.qh = q_head, !.pc = IF Is("M13") THEN "PU4" ELSE "PU3"]
           /\ UNCHANGED <<shmrx, shmtx, generation, lock, q_head, q_tail, cliv, txIntended>> /\ UnchFe
NextPump == IF fe.tail + 1 # fe.head THEN "PU1" ELSE "DL0"
\* atomic_store(&s->q_head, qh + 1)   /* queued */
FeQHead == /\ fe.pc = "PU3" /\ q_head' = fe.qh + 1
           /\ fe' = IF Is("M13") THEN [fe EXCEPT !.tail = fe.tail + 1, !.pc = NextPump]
                    ELSE [fe EXCEPT !.pc = "PU4"]
           /\ UNCHANGED <<shmrx, shmtx, generation, lock, q, q_tail, cliv, txIntended>> /\ UnchFe
\* atomic_store(&s->rx_tail, tail + 1)   (releases the ring slot)
FeRxTail == /\ fe.pc = "PU4" /\ rx_tail' = fe.tail + 1
            /\ fe' = IF Is("M13") THEN [fe EXCEPT !.pc = "PU3"]
                     ELSE [fe EXCEPT !.tail = fe.tail + 1, !.pc = NextPump]
            /\ UNCHANGED <<rx_head, rxslot, st_active, st_seq, st_start, st_n, st_words, c_rx_lost,
                           shmtx, shmo, cliv, txIntended>> /\ UnchFe
\* deliver(): t = q_tail; empty -> done. One client, always blocked in a read.
FeDeliver == /\ fe.pc = "DL0"
             /\ IF q_tail = q_head THEN fe' = [fe EXCEPT !.pc = "FIdle"]
                ELSE fe' = [fe EXCEPT !.t = q_tail, !.pc = IF Is("M26") THEN "DLC" ELSE "DLR"]
             /\ UNCHANGED <<shmrx, shmtx, shmo, cliv, txIntended>> /\ UnchFe
\* reply_msg(rcvid, q[t]): MsgReply copies the frame to the client
FeReply == /\ fe.pc = "DLR"
           /\ crx' = Append(crx, q[fe.t + 1].f)
           /\ fe' = [fe EXCEPT !.replied = ~Is("M26"), !.pc = IF Is("M26") THEN "FIdle" ELSE "DLC"]
           /\ UNCHANGED <<shmrx, shmtx, shmo, cw, txIntended>> /\ UnchFe
\* atomic_store(&s->q_tail, t + 1)
FeCommit == /\ fe.pc = "DLC" /\ q_tail' = fe.t + 1
            /\ fe' = [fe EXCEPT !.replied = FALSE, !.pc = IF Is("M26") THEN "DLR" ELSE "FIdle"]
            /\ UNCHANGED <<shmrx, shmtx, generation, lock, q, q_head, cliv, txIntended>> /\ UnchFe
\* enqueue_tx: head = tx_head; ring full (head - tx_done >= PH_RING) -> EAGAIN (the client
\* retries later: modelled as waiting). The check reads tx_done, which only grows.
TxFull == IF Is("M07") THEN tx_head - tx_done > TXRING ELSE tx_head - tx_done >= TXRING
FeWrite == /\ fe.pc = "FIdle" /\ cw <= NTX /\ ~TxFull
           /\ fe' = [fe EXCEPT !.th = tx_head, !.pc = IF Is("M12") THEN "TW2" ELSE "TW1"]
           /\ UNCHANGED <<shmrx, shmtx, shmo, cliv, txIntended>> /\ UnchFe
\* slot->seq = head; msg_to_frame(m, &slot->f)
FeTxSlot == /\ fe.pc = "TW1" /\ txslot' = [txslot EXCEPT ![fe.th % TXRING] = cw]
            /\ fe' = [fe EXCEPT !.pc = IF Is("M12") THEN "TW3" ELSE "TW2"]
            /\ UNCHANGED <<shmrx, tx_head, tx_done, journal, shmo, cliv, txIntended>> /\ UnchFe
\* atomic_store(&s->tx_head, head + 1)  (ghost: remember what the client asked for)
FeTxHead == /\ fe.pc = "TW2" /\ tx_head' = fe.th + 1
            /\ txIntended' = Append(txIntended, cw)
            /\ fe' = [fe EXCEPT !.pc = IF Is("M12") THEN "TW1" ELSE "TW3"]
            /\ UNCHANGED <<shmrx, tx_done, txslot, journal, shmo, cliv>> /\ UnchFe
\* return EOK: the client's write returned; it moves to its next frame
FeTxReply == /\ fe.pc = "TW3" /\ cw' = cw + 1
             /\ fe' = [fe EXCEPT !.pc = "FIdle"]
             /\ UNCHANGED <<shmrx, shmtx, shmo, crx, txIntended>> /\ UnchFe

(* ======================= kills ======================= *)
\* SIGKILL of the back end at any step, then a restart (QPLMS): every local is lost,
\* shared memory and the controller keep their state. be_lock: a robust mutex whose
\* holder dies becomes "owner dead"; a holder that never made it consistent (M23)
\* leaves it not recoverable [QNX behaviour as seen by scripts/standby.sh].
BeCrash == /\ becr < MaxBeCrash
           /\ becr' = becr + 1
           /\ lock' = IF rx.pc = "Acquire" THEN lock
                      ELSE IF lock = "held" THEN (IF ROBUST THEN "dead" ELSE "heldDead")
                      ELSE IF lock = "heldInc" THEN "notrec"
                      ELSE lock
           /\ D' = IF rx.pc = "PopStore" THEN D \cup ({rx.w[1]} \ {NONE}) ELSE D
           /\ overOk' = overOk + (IF rx.pc = "SkipClr" THEN 1 ELSE 0)   \* the next start counts that frame again
           /\ rx' = RxInit /\ tx' = TxInit /\ txgo' = FALSE
           /\ UNCHANGED <<hwv, shmrx, shmtx, shmfl, generation, q, q_head, q_tail, fe, cliv,
                          fecr, replyCr, txIntended>>
\* SIGKILL of the front end at any step, then a restart. The client's open fd breaks; a
\* blocked read is re-issued, an unanswered write is retried (cw did not move).
FeCrash == /\ fecr < MaxFeCrash
           /\ fecr' = fecr + 1
           /\ replyCr' = IF fe.replied THEN replyCr + 1 ELSE replyCr
           /\ fe' = FeInit
           /\ UNCHANGED <<hwv, shmrx, shmtx, shmfl, overOk, shmo, rx, tx, txgo, cliv, becr, D, txIntended>>

BeRxStep == BeAcquire \/ BeGen \/ BeRecDecide \/ BeRecFix \/ BeSkip \/ BeSkipCount \/ BeSkipClr
            \/ BeFlushPend \/ BeFlush \/ BeFlushCount \/ BeFlushClr
            \/ BeFlC1 \/ BeFlP1 \/ BeFlRec \/ BeFlFlag \/ BeFlRRB \/ BeFlP2 \/ BeFlC2 \/ BeFlCount
            \/ BeFlClrA \/ BeFlClrF \/ BeServe \/ BeCheck \/ BeS2 \/ BeS3 \/ BeS4
            \/ BePop \/ BePopLoad \/ BePopStore \/ BeCount \/ BePublish \/ BeP11 \/ BeSlot
            \/ BeCommit \/ BeClear
BeTxStep == TxGo \/ TxRec0 \/ TxRecWait \/ TxRecDone \/ TxPick \/ TxRead \/ TxState \/ TxClear
            \/ TxFill \/ TxJournal \/ TxCommand \/ TxWait \/ TxDone
FeStep   == FeStart \/ FePump \/ FeQueue \/ FeQHead \/ FeRxTail \/ FeDeliver \/ FeReply
            \/ FeCommit \/ FeWrite \/ FeTxSlot \/ FeTxHead \/ FeTxReply
Progress == HwRx \/ HwSend \/ BeRxStep \/ BeTxStep \/ FeStep

Next == Progress \/ HwErr \/ BeCrash \/ FeCrash

Spec == Init /\ [][Next]_vars
\* For the liveness check: every process keeps running; kills and bus errors are not forced.
FairSpec == Spec /\ WF_vars(HwRx) /\ WF_vars(HwSend) /\ WF_vars(BeRxStep)
                 /\ WF_vars(BeTxStep) /\ WF_vars(FeStep)

(* ======================= properties ======================= *)
\* Nothing can move any more without a kill or a bus error: the run has settled.
Quiet == ~ENABLED Progress

\* RX, exactly once (x86): the client sees accepted frames in order, no gap, no garbage;
\* a frame may repeat only right after a front-end kill between reply and commit
\* (the documented trade, docs/DESIGN.md "Front-end restart").
RxExactlyOnce == IsPrefix(Dedup(crx), AllRx) /\ Repeats(crx) <= replyCr
\* RX, nothing left behind: once settled, the client has every frame the controller accepted.
RxComplete == Quiet => Dedup(crx) = AllRx
\* Internal: no FIFO word ever leaves the controller without reaching staging.
NoWordLost == D = {}
\* TX, exactly once: the bus carries exactly the frames published in the TX ring, in ring
\* order, none twice, none invented; tx_done never runs ahead of the bus.
TxExactlyOnce == IsPrefix(bus, txIntended) /\ tx_done <= Len(bus)
\* TX, nothing left behind: once settled, every write returned and every queued frame left.
TxComplete == Quiet => (bus = txIntended /\ cw = NTX + 1)

\* Weaker RX contract claimed for CPUs without MOVS (docs/DESIGN.md): never a silent loss
\* and never a duplicate: delivered frames are in order and good, and once settled every
\* frame is delivered or counted in c_rx_lost.
StrictInc(s) == \A i \in 1..Len(s) - 1 : s[i] < s[i + 1]
RxNoDupNoGarbage == StrictInc(Dedup(crx)) /\ (\A i \in 1..Len(crx) : crx[i] # NONE)
                    /\ Repeats(crx) <= replyCr
\* Arm promise: when all is quiet, every accepted frame was either delivered or counted lost,
\* and the counter is exact (no silent loss, no phantom count). A frame that was fully stored but
\* dropped anyway (the code cannot tell "loaded" from "stored") is fine as long as it is counted.
RxCountedLoss == Quiet => Len(Dedup(crx)) + c_rx_lost = NRX
\* The fixed code's promise (Arm): never a silent loss. Once settled, every frame the client did
\* not get is counted in c_rx_lost; the count may be high (see RxOvercount), never low.
RxOvercount == c_rx_lost - (NRX - Len(Dedup(crx)))
RxNoSilentLoss == Quiet => RxOvercount >= 0
\* The overcount has only two sources: a frame that arrived inside one of the flush's two read
\* windows (at most one each), and a kill between the skip branch's count and its st_active = 0
\* (that frame is counted again; this was already so before the fix). On real hardware, frames
\* RX_FR_CTR counts but the FIFO did not keep add more (docs/FORMAL.md).
RxOvercountExplained == Quiet => RxOvercount <= overOk

\* With the one-instruction read (x86), recovery never has to guess: it never takes the
\* "skip the frame" or "flush the FIFO" branches, so it never counts a loss.
X86NeverGuesses == ATOMIC_POP => (rx.pc \notin {"Skip", "SkipCount", "Flush", "FlushRRB", "FlushCount", "FlC1", "FlRRB", "FlCount"}
                                  /\ st_flush = 0 /\ c_rx_lost = 0)

\* Liveness (with FairSpec): everything is eventually delivered and sent.
AllDone == Dedup(crx) = AllRx /\ bus = txIntended /\ cw = NTX + 1
EventuallyAllDone == <>[]AllDone
=============================================================================
