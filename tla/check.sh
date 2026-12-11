#!/usr/bin/env bash
# Model-check RingBuffer.tla: the real algorithm must pass, every injected bug must fail.
# Usage: ./check.sh [java]     (WSL with Java only on Windows: ./check.sh java.exe)
# Full TLC output, including counterexample traces, goes to out/<run>.txt
set -u
cd "$(dirname "$0")"
JAVA=${1:-java}
mkdir -p out
status=0

run() { # run <label> <Bug> <N> <K> <B> <expect: pass|fail>
    local label=$1 bug=$2 n=$3 k=$4 b=$5 expect=$6
    cat > "out/$label.cfg" <<EOF
SPECIFICATION Spec
CONSTANTS N = $n
          K = $k
          B = $b
          Bug = "$bug"
INVARIANTS TypeOK Bounded FIFO
PROPERTIES Drains
EOF
    "$JAVA" -XX:+UseParallelGC -cp tools/tla2tools.jar tlc2.TLC -workers 1 \
        -metadir "out/states-$label" -cleanup -config "out/$label.cfg" RingBuffer.tla \
        > "out/$label.txt" 2>&1
    local got=fail
    grep -q "No error has been found" "out/$label.txt" && got=pass
    local why
    why=$(grep -m1 -E "^Error: |violated|Assertion failed" "out/$label.txt" | tr -d '\r')
    local states
    states=$(grep -m1 -oE "[0-9,]+ distinct states found" "out/$label.txt")
    printf '%-22s N=%d K=%d B=%d  expect=%-4s got=%-4s %s %s\n' "$label" "$n" "$k" "$b" "$expect" "$got" "$states" "$why"
    [ "$got" = "$expect" ] || status=1
}

run none_small           none                 2 6 2 pass
run none_large           none                 4 9 3 pass
run no_full_check        no_full_check        2 4 2 fail
run publish_before_write publish_before_write 2 4 2 fail
run head_before_read     head_before_read     2 4 2 fail
run wait_full_batch      wait_full_batch      2 3 2 fail

[ $status = 0 ] && echo "ALL AS EXPECTED" || echo "UNEXPECTED RESULT"
exit $status
