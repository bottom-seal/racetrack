#!/bin/sh
# trace-one-shot.sh: record one short Racetrack run with the QNX kernel tracer. Runs ON the Pi (ksh),
# as root, with procnto-smp-instr; uses only tools from the image (tracelogger, traceprinter, toybox).
#
#   trace-one-shot.sh naive|fixed <delay_ns>
#
# Runs `racetrack -m <mode> -s <delay> -e <delay> -t 1 -r $REPEATS` with RT_TRACE=1 (the cluster then
# emits its user events, src/common/rt_trace.h) while tracelogger logs for $LOG_SECONDS seconds, and
# keeps only the lines that matter: our user events, the wake interrupt's entry/exit, and the cluster's
# thread and process events. Stop slm and any running cluster or racetrack first.
#
# Environment overrides [default]:
#   RACETRACK [/tmp/racetrack]  CLUSTER [/tmp/cluster]  INJ_TTY [/dev/serusb1]  REPEATS [3]
#   GAP1 GAP2 [10 10] (us)      LOG_SECONDS [6]         OUT_DIR [/tmp]          WAKE_IRQ [160]
#   TP_FMT [traceprinter -p format; empty = traceprinter's default]
#
# Output: $OUT_DIR/rt-trace-<mode>-<delay>.txt (filtered, readable), .csv (racetrack's shots),
#         $OUT_DIR/rt.kev (raw trace, opens in the Momentics System Profiler).
#
# Sources (QNX 8.0 docs): Utilities Reference "tracelogger" (-s, -n, -F, -f, -A) and "traceprinter"
# (-n, -p, -f); System Analysis Toolkit User's Guide "tracelogger's modes of operation",
# "Filtering events" (tracelogger), "User class: _NTO_TRACE_USER", "Interrupt class".
#
# SPDX-License-Identifier: MIT

usage() {
    echo "usage: $0 naive|fixed <delay_ns>" >&2
    exit 2
}

[ $# -eq 2 ] || usage
MODE=$1
DELAY=$2
case "$MODE" in naive|fixed) ;; *) usage ;; esac
case "$DELAY" in ''|*[!0-9]*) usage ;; esac

RACETRACK=${RACETRACK:-/tmp/racetrack}
CLUSTER=${CLUSTER:-/tmp/cluster}
INJ_TTY=${INJ_TTY:-/dev/serusb1}
REPEATS=${REPEATS:-3}
GAP1=${GAP1:-10}
GAP2=${GAP2:-10}
LOG_SECONDS=${LOG_SECONDS:-6}
OUT_DIR=${OUT_DIR:-/tmp}
WAKE_IRQ=${WAKE_IRQ:-160}
TP_FMT=${TP_FMT-"t:%014t c:0x%010c CPU:%02C %-16Z:%-18z"}

KEV=$OUT_DIR/rt.kev
BASE=$OUT_DIR/rt-trace-$MODE-$DELAY
FULL=$BASE.full.txt
OUT=$BASE.txt
CSV=$BASE.csv

for f in "$RACETRACK" "$CLUSTER"; do
    [ -x "$f" ] || { echo "trace-one-shot: $f is missing or not executable" >&2; exit 1; }
done

rm -f "$KEV" "$FULL" "$OUT" "$CSV"

# Bounded: time-based (-s), capped at 256 buffers of ~16 KB (-n) in case something floods the trace.
# -F1 drops the Kernel call class, by far the largest; Interrupt, Thread, Process, Communication stay.
tracelogger -s "$LOG_SECONDS" -n 256 -F1 -f "$KEV" -A RT_MODE="$MODE" -A RT_DELAY_NS="$DELAY" \
    > "$BASE.tracelogger.log" 2>&1 &
TL=$!
sleep 1
kill -0 $TL 2>/dev/null || { echo "trace-one-shot: tracelogger exited:" >&2; cat "$BASE.tracelogger.log" >&2; exit 1; }

echo "trace-one-shot: racetrack $MODE, delay $DELAY ns x $REPEATS, logging $LOG_SECONDS s"
RT_TRACE=1 "$RACETRACK" -m "$MODE" -i "$INJ_TTY" -s "$DELAY" -e "$DELAY" -t 1 -r "$REPEATS" \
    -a "$GAP1" -b "$GAP2" -c "$CLUSTER" -o "$CSV" > "$BASE.racetrack.log" 2>&1
RT_RC=$?

LATE=0
kill -0 $TL 2>/dev/null || LATE=1
wait $TL

if [ -n "$TP_FMT" ]; then
    traceprinter -n -f "$KEV" -p "$TP_FMT" > "$FULL" 2>&1
else
    traceprinter -n -f "$KEV" > "$FULL" 2>&1
fi

# Every cluster process in the run (racetrack respawns it after a crash); -n keeps PROCCREATE_NAME on
# one line: "PROCESS :PROCCREATE_NAME ppid:<racetrack> pid:<cluster> name:<path>".
PIDS=$(grep 'PROCCREATE_NAME' "$FULL" | grep "name:.*cluster" | sed 's/.* pid:\([0-9][0-9]*\).*/\1/')
PIDRE=$(echo $PIDS | sed 's/ /|/g')

{
    echo "# trace-one-shot $MODE delay_ns=$DELAY repeats=$REPEATS gap1=$GAP1 gap2=$GAP2 us"
    grep -E 'TRACE_CYCLES_PER_SEC|TRACE_CPU_NUM' "$FULL"
    echo "# cluster pid(s): ${PIDS:-none found}   racetrack exit status: $RT_RC"
    [ $LATE -eq 1 ] && echo "# WARNING: tracelogger stopped before racetrack finished; raise LOG_SECONDS"
    echo "# user events: 101 marker_high, 102 released, 103 sleeping, 104 wake_seen (d1=1: was SLEEPING),"
    echo "#              105 splash, 106 result (d1: 0 OK, 1 LOST, 2 NOWAKE); d0 = cycle number"
    echo "# --- racetrack output"
    sed 's/^/# /' "$BASE.racetrack.log"
    echo "# --- racetrack CSV"
    sed 's/^/# /' "$CSV" 2>/dev/null
    echo "# --- trace"
    if [ -n "$PIDRE" ]; then
        grep -E "USREVENT|INT_[A-Z_]*:0x[0-9a-fA-F]* \($WAKE_IRQ\)| pid:($PIDRE)( |\$)" "$FULL"
    else
        grep -E "USREVENT|INT_[A-Z_]*:0x[0-9a-fA-F]* \($WAKE_IRQ\)" "$FULL"
    fi | grep -v 'EVENT:100,' | sed \
        -e 's/EVENT:101,/EVENT:101 marker_high,/' \
        -e 's/EVENT:102,/EVENT:102 released,/' \
        -e 's/EVENT:103,/EVENT:103 sleeping,/' \
        -e 's/EVENT:104,/EVENT:104 wake_seen,/' \
        -e 's/EVENT:105,/EVENT:105 splash,/' \
        -e 's/EVENT:106,/EVENT:106 result,/'
} > "$OUT"

if ! grep -q "($WAKE_IRQ)" "$OUT"; then
    echo "trace-one-shot: no interrupt $WAKE_IRQ in the trace; busiest vectors (set WAKE_IRQ):" >&2
    grep -o 'INT_ENTR:0x[0-9a-fA-F]* ([0-9]*)' "$FULL" | sort | uniq -c | sort -rn | head -5 >&2
fi

[ -n "$KEEP_FULL" ] || rm -f "$FULL"
echo "trace-one-shot: $(grep -c . "$OUT") lines in $OUT (raw trace: $KEV)"
