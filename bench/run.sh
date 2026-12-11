#!/usr/bin/env bash
# Run every variant on every CPU placement this machine has. CSV on stdout.
# Usage: bench/run.sh > results.csv      (env vars pass through to bench, see bench.c)
set -eu
cd "$(dirname "$0")/.."

if grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null; then
    cat >&2 <<'EOF'
# WARNING: running under WSL.
#  - Pinning pins to a vCPU, not a physical core, and Hyper-V can move vCPUs:
#    same-core / cross-core / cross-CCX results are NOT trustworthy here.
#    Run the placement comparison from a Linux Live USB.
#  - CPU frequency cannot be set from WSL: use Windows power mode
#    "Best performance" and keep the charger plugged in.
#  - p99.9 includes Windows noise: fine for development, not a final number.
EOF
fi

expand() { # "0-2,8" -> "0 1 2 8"
    local r i out=()
    for r in ${1//,/ }; do
        if [[ $r == *-* ]]; then for ((i = ${r%-*}; i <= ${r#*-}; i++)); do out+=("$i"); done
        else out+=("$r"); fi
    done
    echo "${out[@]}"
}
has() { [[ " $1 " == *" $2 "* ]]; }

topo=/sys/devices/system/cpu/cpu0
sibs=$(expand "$(cat $topo/topology/thread_siblings_list)")
l3=$(expand "$(cat $topo/cache/index3/shared_cpu_list 2>/dev/null || echo 0)")
online=$(expand "$(cat /sys/devices/system/cpu/online)")
smt="" core="" ccx=""
for c in $online; do
    [ "$c" = 0 ] && continue
    if has "$sibs" "$c"; then [ -z "$smt" ] && smt=$c
    elif has "$l3" "$c"; then [ -z "$core" ] && core=$c
    elif [ -z "$ccx" ]; then ccx=$c; fi
done

# name:producer_cpu:consumer_cpu
pairs=("same_cpu:0:0")
[ -n "$smt" ] && pairs+=("smt_sibling:0:$smt")   # same physical core, other hyperthread
[ -n "$core" ] && pairs+=("cross_core:0:$core")  # other core, shared L3 (same CCX)
if [ -n "$ccx" ]; then pairs+=("cross_ccx:0:$ccx")
else echo "# no CPU outside cpu0's L3 domain: skipping cross_ccx (single CCX/socket)" >&2; fi
pairs+=("unpinned:-1:-1")

echo "variant,placement,prod_cpu,cons_cpu,mode,ops_per_sec,p50_ns,p99_ns,p999_ns"
for mode in tput lat; do
    for v in mutex nopad pad nopad_cached cached cached128; do
        for p in "${pairs[@]}"; do
            IFS=: read -r name pc cc <<<"$p"
            echo "$v,$name,$pc,$cc,$(build/bench_$v "$pc" "$cc" "$mode")"
        done
    done
done
