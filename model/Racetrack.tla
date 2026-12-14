---------------------------- MODULE Racetrack ----------------------------
(* One sleep/wake cycle of src/cluster/cluster.c run_cycle(), with one wake  *)
(* event that may arrive between any two steps of the main thread.           *)
(*                                                                            *)
(*   Mode = "naive": an interrupt thread sets wake_pending, then reads state: *)
(*                   SLEEPING -> sem_post, otherwise draws the splash.        *)
(*   Mode = "fixed": the kernel queues a pulse on the main thread's channel;  *)
(*                   only MsgReceive in the wait consumes it.                 *)
EXTENDS Naturals

CONSTANT Mode
ASSUME Mode \in {"naive", "fixed"}

VARIABLES
    pc,       \* main thread: where it is in run_cycle()
    mapped,   \* framebuffer is mapped (display_map / display_release)
    state,    \* the shared `state` variable: "ACTIVE" or "SLEEPING"
    pending,  \* wake_pending
    sem,      \* naive: wake_sem count
    queue,    \* fixed: wake pulses queued on the channel
    wpc,      \* wake path: "idle" -> ... -> "done"
    woke,     \* ghost: the wake event happened in this cycle
    result,   \* "none", "ok" (woken or early return), "timeout"
    crashed   \* something wrote to the unmapped framebuffer (SIGSEGV)

vars == <<pc, mapped, state, pending, sem, queue, wpc, woke, result, crashed>>

Init ==
    /\ pc = "draw"  /\ mapped = TRUE  /\ state = "ACTIVE"
    /\ pending = FALSE  /\ sem = 0  /\ queue = 0
    /\ wpc = "idle"  /\ woke = FALSE  /\ result = "none"  /\ crashed = FALSE

Alive == ~crashed   \* a SIGSEGV kills every thread of the process

\* ---- main thread (run_cycle) ----

\* display_draw(); a draw on an unmapped buffer is a crash
Draw ==
    /\ Alive /\ pc = "draw"
    /\ crashed' = ~mapped
    /\ pc' = "check"
    /\ UNCHANGED <<mapped, state, pending, sem, queue, wpc, woke, result>>

\* rp1_marker_set(1); if (wake_pending) return OK
Check ==
    /\ Alive /\ pc = "check"
    /\ IF pending THEN pc' = "done" /\ result' = "ok"
                  ELSE pc' = "release" /\ result' = result
    /\ UNCHANGED <<mapped, state, pending, sem, queue, wpc, woke, crashed>>

\* gap1, then display_release() (munmap)
Release ==
    /\ Alive /\ pc = "release"
    /\ mapped' = FALSE /\ pc' = "sleep"
    /\ UNCHANGED <<state, pending, sem, queue, wpc, woke, result, crashed>>

\* gap2, then state = SLEEPING
Sleep ==
    /\ Alive /\ pc = "sleep"
    /\ state' = "SLEEPING" /\ pc' = "wait"
    /\ UNCHANGED <<mapped, pending, sem, queue, wpc, woke, result, crashed>>

\* naive_wait_wake: sem_timedwait returns
SemWake ==
    /\ Mode = "naive" /\ Alive /\ pc = "wait" /\ sem > 0
    /\ sem' = sem - 1 /\ pc' = "remap" /\ result' = "ok"
    /\ UNCHANGED <<mapped, state, pending, queue, wpc, woke, crashed>>

\* fixed_wait_wake: MsgReceive returns the wake pulse
PulseWake ==
    /\ Mode = "fixed" /\ Alive /\ pc = "wait" /\ queue > 0
    /\ queue' = queue - 1 /\ pending' = TRUE /\ pc' = "remap" /\ result' = "ok"
    /\ UNCHANGED <<mapped, state, sem, wpc, woke, crashed>>

\* The 20 ms deadline passes. sem_timedwait / MsgReceive never time out while a
\* wake is available, and the wake path takes microseconds, so the deadline
\* only passes when nothing is available and the wake path is not mid-flight.
Timeout ==
    /\ Alive /\ pc = "wait"
    /\ sem = 0 /\ queue = 0
    /\ wpc \in {"idle", "done"}
    /\ pc' = "remap" /\ result' = "timeout"
    /\ UNCHANGED <<mapped, state, pending, sem, queue, wpc, woke, crashed>>

\* wake_up(): display_map, state = ACTIVE, display_draw
Remap ==
    /\ Alive /\ pc = "remap"
    /\ mapped' = TRUE /\ state' = "ACTIVE" /\ pc' = "done"
    /\ UNCHANGED <<pending, sem, queue, wpc, woke, result, crashed>>

\* ---- the wake event and its delivery ----

\* The GPIO edge fires, once per cycle, before the cycle has an answer.
WakeArrives ==
    /\ Alive /\ wpc = "idle" /\ result = "none"
    /\ woke' = TRUE
    /\ IF Mode = "naive"
         THEN /\ pending' = TRUE /\ wpc' = "check"     \* wake_pending = 1
              /\ queue' = queue
         ELSE /\ queue' = queue + 1 /\ wpc' = "done"   \* kernel queues the pulse
              /\ pending' = pending
    /\ UNCHANGED <<pc, mapped, state, sem, result, crashed>>

\* naive: if (state == SLEEPING) ... else ...
NaiveReadState ==
    /\ Alive /\ wpc = "check"
    /\ wpc' = IF state = "SLEEPING" THEN "post" ELSE "splash"
    /\ UNCHANGED <<pc, mapped, state, pending, sem, queue, woke, result, crashed>>

\* naive: sem_post(&wake_sem)
NaivePost ==
    /\ Alive /\ wpc = "post"
    /\ sem' = sem + 1 /\ wpc' = "done"
    /\ UNCHANGED <<pc, mapped, state, pending, queue, woke, result, crashed>>

\* naive: display_wake_splash() from the interrupt thread
NaiveSplash ==
    /\ Alive /\ wpc = "splash"
    /\ crashed' = ~mapped /\ wpc' = "done"
    /\ UNCHANGED <<pc, mapped, state, pending, sem, queue, woke, result>>

\* End states: the cycle replied, or the process died.
Done ==
    /\ (pc = "done" /\ wpc \in {"idle", "done"}) \/ crashed
    /\ UNCHANGED vars

Next ==
    \/ Draw \/ Check \/ Release \/ Sleep \/ SemWake \/ PulseWake \/ Timeout \/ Remap
    \/ WakeArrives \/ NaiveReadState \/ NaivePost \/ NaiveSplash
    \/ Done

Spec == Init /\ [][Next]_vars

\* ---- rules ----

TypeOK ==
    /\ pc \in {"draw", "check", "release", "sleep", "wait", "remap", "done"}
    /\ mapped \in BOOLEAN /\ state \in {"ACTIVE", "SLEEPING"}
    /\ pending \in BOOLEAN /\ sem \in 0..1 /\ queue \in 0..1
    /\ wpc \in {"idle", "check", "post", "splash", "done"}
    /\ woke \in BOOLEAN /\ result \in {"none", "ok", "timeout"} /\ crashed \in BOOLEAN

\* Nobody ever draws on an unmapped framebuffer.
NoCrash == ~crashed

\* If a wake came during the cycle, the cycle does not end by timeout.
NoLostWake == result = "timeout" => ~woke
==========================================================================
