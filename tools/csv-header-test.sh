#!/bin/sh
# csv-header-test.sh: the CSV readers in tools/ give the same output for a racetrack CSV (and -J
# summary) with and without the run header ("# racetrack ..." and "# optimizations ..." lines)
# that racetrack writes at the top since -O/-Z/--fast. Runs on the host (make test-host).
# SPDX-License-Identifier: MIT
set -e
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/plain" "$T/head"
header() {
    printf '# racetrack test-version racetrack -m naive -I pio -o x.csv\n'
    printf '# optimizations on: none | off: -X -W pincheck poll nocore overlap threads hot-standby\n'
    cat "$1"
}
for f in results/*.csv results/v2-stretch/dense2.csv results/v2/2026-12-15-adaptive-naive.csv; do
    cp "$f" "$T/plain/"
    header "$f" > "$T/head/$(basename "$f")"
done
for f in results/*.meta; do
    cp "$f" "$T/plain/"
    cp "$f" "$T/head/"
done
header results/v2-stretch/vq4.txt > "$T/head/vq4.txt"
cp results/v2-stretch/vq4.txt "$T/plain/vq4.txt"

fail=0
same() {  # same <what> <cmd with DIR>
    what=$1
    shift
    a=$(cd "$T/plain" && eval "$@" 2>&1 || true)
    b=$(cd "$T/head" && eval "$@" 2>&1 || true)
    if [ "$a" = "$b" ] && [ -n "$a" ]; then
        echo "  csv header: $what: same output"
    else
        echo "  csv header: $what: DIFFERS (or empty)"
        fail=1
    fi
}
R=$(pwd)/tools
same "make-results.py" "python3 $R/make-results.py --results . >/dev/null && cat summary.md crash-map.svg"
same "latency.py" "python3 $R/latency.py 2026-12-15-adaptive-naive.csv"
same "edge-vs-pidelay.py" "python3 $R/edge-vs-pidelay.py 2026-12-15-adaptive-naive.csv"
same "compare-borders.py" "python3 $R/compare-borders.py vq4.txt dense2.csv"
[ $fail = 0 ] && echo "csv header test: PASS" || { echo "csv header test: FAIL"; exit 1; }
