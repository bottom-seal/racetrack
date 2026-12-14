#!/bin/sh
# Run TLC on the Racetrack model in both modes.
# Expected: naive breaks NoCrash and NoLostWake (one TLC run each, since TLC stops
# at the first broken rule); fixed keeps both.
# Override the tools with JAVA=... and TLA2TOOLS=...; output goes to $OUT (default out/).
set -u
cd "$(dirname "$0")"
JAVA=${JAVA:-$HOME/tools/jdk/bin/java}
TLA2TOOLS=${TLA2TOOLS:-$HOME/tools/tla2tools.jar}
OUT=${OUT:-out}
mkdir -p "$OUT"

check() {  # check CFG EXPECT: "pass", or the name of the rule that must break
    "$JAVA" -XX:+UseParallelGC -cp "$TLA2TOOLS" tlc2.TLC -workers 1 -noGenerateSpecTE \
        -metadir "$OUT/states-$1" -config "$1.cfg" Racetrack.tla > "$OUT/$1.out" 2>&1
    if grep -q "No error has been found" "$OUT/$1.out"; then
        got=pass
    else
        got=$(sed -n 's/.*Invariant \([A-Za-z]*\) is violated.*/\1/p' "$OUT/$1.out" | head -1)
        got=${got:-error}
    fi
    stats=$(grep "distinct states found" "$OUT/$1.out" | tail -1)
    printf '%-12s expected %-10s got %-10s %s\n' "$1" "$2" "$got" "$stats"
    [ "$got" = "$2" ]
}

rc=0
check naive_crash NoCrash    || rc=1
check naive_lost  NoLostWake || rc=1
check fixed       pass       || rc=1
echo "full TLC output, with the traces: $OUT/*.out"
exit $rc
