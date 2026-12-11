----------------------------- MODULE RingBuffer -----------------------------
(***************************************************************************)
(* Model of c/rb.c (production build: RB_CACHE=1).                         *)
(* One step = one access to shared state, as in the C code:               *)
(*   producer: [load head if cached head says full] [write slot] [store tail] *)
(*   consumer: [load tail if cached tail says empty] [read slot]... [store head] *)
(* head/tail are unbounded naturals like the C uint64_t counters.          *)
(* The model is sequentially consistent; see README for the                *)
(* acquire/release argument that maps it to C11.                           *)
(*                                                                         *)
(* Bug lets us inject one mistake at a time and watch TLC catch it:        *)
(*   "none"                  the real algorithm                            *)
(*   "no_full_check"         producer never checks for full                *)
(*   "publish_before_write"  producer stores tail before writing the slot  *)
(*   "head_before_read"      consumer stores head before reading the slots *)
(*   "wait_full_batch"       consumer only pops when a full batch of B is  *)
(*                           ready (safe, but violates liveness)           *)
(***************************************************************************)
EXTENDS Naturals, Sequences, TLC

CONSTANTS N,   \* capacity (power of two in C; any N >= 1 here)
          K,   \* number of items the producer sends, then it stops
          B,   \* consumer max batch size (rb_pop_batch max)
          Bug

ASSUME N >= 1 /\ K >= 0 /\ B >= 1
ASSUME Bug \in {"none", "no_full_check", "publish_before_write",
                "head_before_read", "wait_full_batch"}

Slot(i) == i % N
Min(a, b) == IF a < b THEN a ELSE b

(* --algorithm ringbuffer

variables
    buf      = [s \in 0..N-1 |-> 0],     \* slot contents, 0 = never written
    head     = 0,                        \* written by consumer only
    tail     = 0,                        \* written by producer only
    unread   = [s \in 0..N-1 |-> FALSE], \* ghost: slot holds an item not yet read
    out      = <<>>;                     \* ghost: items the consumer received

fair process Producer = "P"
variables t = 0, hc = 0;   \* own tail (relaxed load of own index), cached head
begin
P_loop:
    while t < K do
P_check:  \* refresh cached head only if it says full; a full ring means retry
        if Bug /= "no_full_check" /\ t - hc >= N then
            hc := head;
            if t - head >= N then goto P_loop; end if;
        end if;
P_write:
        if Bug = "publish_before_write" then
            tail := t + 1;
        else
            assert ~unread[Slot(t)];       \* never overwrite an unread slot
            buf[Slot(t)] := t + 1 || unread[Slot(t)] := TRUE;
        end if;
P_publish:
        if Bug = "publish_before_write" then
            assert ~unread[Slot(t)];
            buf[Slot(t)] := t + 1 || unread[Slot(t)] := TRUE;
        else
            tail := t + 1;
        end if;
        t := t + 1;
    end while;
end process;

fair process Consumer = "C"
variables h = 0, tc = 0, n = 0, k = 0;   \* own head, cached tail, batch size, cursor
begin
C_loop:
    while TRUE do
C_check:  \* refresh cached tail only if it says empty (or < B for the bug)
        if tc - h < (IF Bug = "wait_full_batch" THEN B ELSE 1) then
            tc := tail;
            n := IF Bug = "wait_full_batch"
                 THEN (IF tail - h >= B THEN B ELSE 0)
                 ELSE Min(tail - h, B);
        else
            n := IF Bug = "wait_full_batch" THEN B ELSE Min(tc - h, B);
        end if;
        k := 0;
C_early:
        if Bug = "head_before_read" /\ n > 0 then head := h + n; end if;
C_read:
        while k < n do
            assert unread[Slot(h + k)];     \* never read a slot that was not written
            out := Append(out, buf[Slot(h + k)]) || unread[Slot(h + k)] := FALSE;
            k := k + 1;
        end while;
C_release:
        if Bug /= "head_before_read" /\ n > 0 then head := h + n; end if;
        h := h + n;
    end while;
end process;

end algorithm; *)
\* BEGIN TRANSLATION
VARIABLES buf, head, tail, unread, out, pc, t, hc, h, tc, n, k

vars == << buf, head, tail, unread, out, pc, t, hc, h, tc, n, k >>

ProcSet == {"P"} \cup {"C"}

Init == (* Global variables *)
        /\ buf = [s \in 0..N-1 |-> 0]
        /\ head = 0
        /\ tail = 0
        /\ unread = [s \in 0..N-1 |-> FALSE]
        /\ out = <<>>
        (* Process Producer *)
        /\ t = 0
        /\ hc = 0
        (* Process Consumer *)
        /\ h = 0
        /\ tc = 0
        /\ n = 0
        /\ k = 0
        /\ pc = [self \in ProcSet |-> CASE self = "P" -> "P_loop"
                                        [] self = "C" -> "C_loop"]

P_loop == /\ pc["P"] = "P_loop"
          /\ IF t < K
                THEN /\ pc' = [pc EXCEPT !["P"] = "P_check"]
                ELSE /\ pc' = [pc EXCEPT !["P"] = "Done"]
          /\ UNCHANGED << buf, head, tail, unread, out, t, hc, h, tc, n, k >>

P_check == /\ pc["P"] = "P_check"
           /\ IF Bug /= "no_full_check" /\ t - hc >= N
                 THEN /\ hc' = head
                      /\ IF t - head >= N
                            THEN /\ pc' = [pc EXCEPT !["P"] = "P_loop"]
                            ELSE /\ pc' = [pc EXCEPT !["P"] = "P_write"]
                 ELSE /\ pc' = [pc EXCEPT !["P"] = "P_write"]
                      /\ hc' = hc
           /\ UNCHANGED << buf, head, tail, unread, out, t, h, tc, n, k >>

P_write == /\ pc["P"] = "P_write"
           /\ IF Bug = "publish_before_write"
                 THEN /\ tail' = t + 1
                      /\ UNCHANGED << buf, unread >>
                 ELSE /\ Assert(~unread[Slot(t)], 
                                "Failure of assertion at line 56, column 13.")
                      /\ /\ buf' = [buf EXCEPT ![Slot(t)] = t + 1]
                         /\ unread' = [unread EXCEPT ![Slot(t)] = TRUE]
                      /\ tail' = tail
           /\ pc' = [pc EXCEPT !["P"] = "P_publish"]
           /\ UNCHANGED << head, out, t, hc, h, tc, n, k >>

P_publish == /\ pc["P"] = "P_publish"
             /\ IF Bug = "publish_before_write"
                   THEN /\ Assert(~unread[Slot(t)], 
                                  "Failure of assertion at line 61, column 13.")
                        /\ /\ buf' = [buf EXCEPT ![Slot(t)] = t + 1]
                           /\ unread' = [unread EXCEPT ![Slot(t)] = TRUE]
                        /\ tail' = tail
                   ELSE /\ tail' = t + 1
                        /\ UNCHANGED << buf, unread >>
             /\ t' = t + 1
             /\ pc' = [pc EXCEPT !["P"] = "P_loop"]
             /\ UNCHANGED << head, out, hc, h, tc, n, k >>

Producer == P_loop \/ P_check \/ P_write \/ P_publish

C_loop == /\ pc["C"] = "C_loop"
          /\ pc' = [pc EXCEPT !["C"] = "C_check"]
          /\ UNCHANGED << buf, head, tail, unread, out, t, hc, h, tc, n, k >>

C_check == /\ pc["C"] = "C_check"
           /\ IF tc - h < (IF Bug = "wait_full_batch" THEN B ELSE 1)
                 THEN /\ tc' = tail
                      /\ n' = (IF Bug = "wait_full_batch"
                               THEN (IF tail - h >= B THEN B ELSE 0)
                               ELSE Min(tail - h, B))
                 ELSE /\ n' = (IF Bug = "wait_full_batch" THEN B ELSE Min(tc - h, B))
                      /\ tc' = tc
           /\ k' = 0
           /\ pc' = [pc EXCEPT !["C"] = "C_early"]
           /\ UNCHANGED << buf, head, tail, unread, out, t, hc, h >>

C_early == /\ pc["C"] = "C_early"
           /\ IF Bug = "head_before_read" /\ n > 0
                 THEN /\ head' = h + n
                 ELSE /\ TRUE
                      /\ head' = head
           /\ pc' = [pc EXCEPT !["C"] = "C_read"]
           /\ UNCHANGED << buf, tail, unread, out, t, hc, h, tc, n, k >>

C_read == /\ pc["C"] = "C_read"
          /\ IF k < n
                THEN /\ Assert(unread[Slot(h + k)], 
                               "Failure of assertion at line 89, column 13.")
                     /\ /\ out' = Append(out, buf[Slot(h + k)])
                        /\ unread' = [unread EXCEPT ![Slot(h + k)] = FALSE]
                     /\ k' = k + 1
                     /\ pc' = [pc EXCEPT !["C"] = "C_read"]
                ELSE /\ pc' = [pc EXCEPT !["C"] = "C_release"]
                     /\ UNCHANGED << unread, out, k >>
          /\ UNCHANGED << buf, head, tail, t, hc, h, tc, n >>

C_release == /\ pc["C"] = "C_release"
             /\ IF Bug /= "head_before_read" /\ n > 0
                   THEN /\ head' = h + n
                   ELSE /\ TRUE
                        /\ head' = head
             /\ h' = h + n
             /\ pc' = [pc EXCEPT !["C"] = "C_loop"]
             /\ UNCHANGED << buf, tail, unread, out, t, hc, tc, n, k >>

Consumer == C_loop \/ C_check \/ C_early \/ C_read \/ C_release

Next == Producer \/ Consumer

Spec == /\ Init /\ [][Next]_vars
        /\ WF_vars(Producer)
        /\ WF_vars(Consumer)

\* END TRANSLATION

-----------------------------------------------------------------------------
(* Safety *)
Bounded  == head <= tail /\ tail - head <= N          \* 0 <= tail - head <= N
FIFO     == \A j \in 1..Len(out) : out[j] = j         \* items come out 1,2,3,... in order
TypeOK   == /\ head \in Nat /\ tail \in Nat
            /\ Len(out) <= K

(* Liveness: once the producer stops, the consumer eventually reads everything. *)
Drains   == (pc["P"] = "Done") ~> (head = tail /\ Len(out) = K)
=============================================================================
