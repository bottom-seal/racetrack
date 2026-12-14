# Model of the sleep/wake race

`model/Racetrack.tla` is a TLA+ model of one sleep/wake cycle of `run_cycle()` in
`src/cluster/cluster.c`. A single wake event can arrive between any two steps of the
main thread. The constant `Mode` picks the wake path:

- **naive**: the interrupt thread sets `wake_pending`, reads `state`, then either
  calls `sem_post` (if `SLEEPING`) or draws the splash on the framebuffer.
- **fixed**: `InterruptAttachEvent` makes the kernel queue a pulse on the main
  thread's own channel. Only `MsgReceive` in the wait takes it off the queue.

Two rules are checked:

- **NoCrash**: nobody draws on an unmapped framebuffer.
- **NoLostWake**: if a wake came during the cycle, the cycle does not end by timeout.

Run `model/run.sh` (TLC, one run per rule for naive, one for fixed). It exits 0 only
when naive breaks each rule and fixed keeps both. TLC's full output, with the traces,
goes to `model/out/`.

## The cycle

The main thread runs down the middle. The dashed boxes show what the naive interrupt
thread does when the wake lands in each gap. In fixed mode those two arrows do not
exist: the wake only adds a pulse to the queue, and `Asleep` takes it.

```mermaid
stateDiagram-v2
    direction TB
    [*] --> Drawing
    Drawing --> Checking: gauges drawn, marker goes high
    Checking --> AwakeEarly: a wake was already seen
    Checking --> StoppingRenderer: no wake yet
    StoppingRenderer --> PoweringDown: buffer released (munmap)
    PoweringDown --> Asleep: state = SLEEPING, marker goes low
    Asleep --> WakingUp: wake received
    Asleep --> WakingUp: 20 ms timeout
    WakingUp --> [*]: buffer mapped, gauges drawn, reply sent
    AwakeEarly --> [*]: reply OK

    StoppingRenderer --> SplashNoSignal: naive, wake in gap 1
    SplashNoSignal --> LostWake: main thread sleeps anyway, times out
    PoweringDown --> SplashOnUnmapped: naive, wake in gap 2
    SplashOnUnmapped --> [*]: SIGSEGV, process dies

    state "Drawing (buffer mapped)" as Drawing
    state "Marker high, check wake_pending" as Checking
    state "Woken before the gap (OK)" as AwakeEarly
    state "Gap 1: stopping renderer (buffer mapped, ACTIVE)" as StoppingRenderer
    state "Gap 2: panel powering down (buffer unmapped, ACTIVE)" as PoweringDown
    state "Asleep, waiting for wake" as Asleep
    state "Waking up" as WakingUp
    state "Splash drawn, sleeper not signalled" as SplashNoSignal
    state "Cycle ends LOST (wake seen, then timeout)" as LostWake
    state "Splash drawn on unmapped buffer" as SplashOnUnmapped

    classDef breaks fill:#f8d0d0,stroke:#b00000,stroke-dasharray: 4 3
    class SplashNoSignal,LostWake,SplashOnUnmapped breaks
```

## What TLC finds

| Run | Rule | Result |
|-----|------|--------|
| naive | NoCrash | broken |
| naive | NoLostWake | broken |
| fixed | NoCrash and NoLostWake | both hold, no deadlock |

`run.sh` prints the number of states TLC explored for each run.

### Naive breaks NoLostWake: the LOST zone

1. Main thread draws, raises the marker, sees no wake, goes into gap 1. The buffer is
   still mapped and `state` is still `ACTIVE`.
2. The wake arrives. The interrupt thread sets `wake_pending`, reads `state`, sees
   `ACTIVE`, and draws the splash. The buffer is mapped, so nothing breaks yet. It
   does not call `sem_post`, because nobody is sleeping.
3. Main thread releases the buffer, sets `SLEEPING`, and waits on the semaphore.
   The semaphore is zero and nothing will post it.
4. After 20 ms the wait times out. `wake_pending` is set, so the cycle reports LOST.

This is the measured LOST zone, the early part of the sweep: the wake lands in gap 1
(`-a`), before `munmap`.

### Naive breaks NoCrash: the CRASH zone

1. Main thread draws, raises the marker, sees no wake, and releases the buffer
   (`munmap`). It is now in gap 2: buffer unmapped, `state` still `ACTIVE`.
2. The wake arrives. The interrupt thread sets `wake_pending`, reads `ACTIVE`, and
   draws the splash on the unmapped buffer. The process dies with SIGSEGV.

This is the measured CRASH zone, the later part of the sweep: the wake lands after
`munmap` has started and before `state = SLEEPING` (gap 2, `-b`). The measured
zone is wider than gap 2 alone. Two things in the model can add to it: the time
`munmap` itself takes, and the next finding.

### Naive can also crash on a wake from the LOST zone

The interrupt thread reads `state` and draws the splash in two separate steps. TLC
finds this order (checked with an extra run that only lets the wake arrive while the
buffer is still mapped):

1. The wake arrives in gap 1. The interrupt thread sets `wake_pending`.
2. Main thread releases the buffer before the interrupt thread reads `state`, or
   between the read and the draw.
3. The interrupt thread reads `ACTIVE` and draws on the unmapped buffer: SIGSEGV.

So a wake at the end of gap 1 can crash instead of being lost. The border between
the two zones is not sharp; it depends on which thread wins this race.

### Fixed keeps both rules

Wherever the wake lands, the kernel only adds a pulse to the queue. No other thread
touches the buffer, so NoCrash holds. The wait cannot time out while a pulse is
queued, so NoLostWake holds. TLC explores every state and finds no broken rule and
no deadlock.

## What the model leaves out

- Time. The 20 ms timeout is modeled as "the deadline passes only when no wake is
  available and the interrupt thread is not in the middle of delivering one". The
  gaps are steps, not durations, so the model shows which zones exist, not how wide
  they are. Widths come from the measurements.
- One cycle only. Wakes that arrive between cycles, or after the timeout, are not
  modeled. The code handles them with `naive_forget_old_wakes()` and, in fixed mode,
  with the wake pulse priority (see the comment above `fixed_wait_wake()`).
- Other GPIO bank 0 sources, the edge-latch check, and `InterruptUnmask`.
- The early-return path where both threads touch the buffer at once. The buffer is
  mapped there, so no rule breaks; the splash and the gauges may mix on screen.
