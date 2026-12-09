#!/usr/bin/env bash
# Many crash-lab runs without the server (M7): what POST /api/crashlab/run
# does, in a loop. Each run: fresh lab database, start the worker, wait until
# it has committed transfers, wait a random 300-1500 ms, kill -9, run
# recovery in a new process, check its verdict (total exactly 20,000, table
# and index consistent).
#
# usage: bench/crashlab_runs.sh <build dir> <scratch dir> [runs] [seed]
set -uo pipefail
build=$1
scratch=$2
runs=${3:-100}
RANDOM=${4:-1}
db="$scratch/crashlab_runs"
ok=0; failed=0; total_committed=0
rec_ms=()
for i in $(seq 1 "$runs"); do
    rm -f "$db.db" "$db.wal" "$db.master" "$db.master.tmp"
    out="$scratch/crashlab_work.out"
    "$build/minidb_crashlab" work "$db" >"$out" 2>&1 &
    pid=$!
    until grep -q "^committed [1-9]" "$out" 2>/dev/null; do sleep 0.01; done
    delay=$(( 300 + RANDOM % 1201 ))
    sleep "$(printf '%d.%03d' $((delay / 1000)) $((delay % 1000)))"
    kill -9 $pid; wait $pid 2>/dev/null
    committed=$(grep "^committed" "$out" | tail -1 | cut -d' ' -f2)
    total_committed=$((total_committed + committed))
    rec=$("$build/minidb_crashlab" recover "$db" 2>&1)
    if echo "$rec" | grep -q "^verdict ok"; then ok=$((ok + 1)); else failed=$((failed + 1)); echo "run $i FAILED:"; echo "$rec" | grep -v "^log"; fi
    rec_ms+=("$(echo "$rec" | grep '^recovery_ms' | cut -d' ' -f2)")
done
sorted=$(printf '%s\n' "${rec_ms[@]}" | sort -n)
n=${#rec_ms[@]}
median=$(echo "$sorted" | sed -n "$(( (n + 1) / 2 ))p")
p99=$(echo "$sorted" | sed -n "$(( (n * 99 + 99) / 100 ))p")
max=$(echo "$sorted" | tail -1)
echo "runs: $runs, verified: $ok, failed: $failed"
echo "transfers committed before the kill (sum of last reports): $total_committed"
echo "recovery ms: median $median, p99 $p99, max $max"
rm -f "$db.db" "$db.wal" "$db.master" "$db.master.tmp" "$scratch/crashlab_work.out"
