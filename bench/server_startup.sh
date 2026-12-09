#!/usr/bin/env bash
# Server startup cost (M7): time from launching minidb_server on an empty data
# directory until /api/health answers (this includes creating and indexing the
# shared tables), the sizes of the files that leaves, and the time of a second
# start on the same data (nothing to seed, nothing to recover).
#
# usage: bench/server_startup.sh <build dir> <scratch dir> [runs]
set -euo pipefail
build=$1
scratch=$2
runs=${3:-3}
port=18090
now() { date +%s.%N; }
wait_healthy() { until curl -s "localhost:$port/api/health" >/dev/null; do sleep 0.05; done; }
for i in $(seq 1 "$runs"); do
    dir="$scratch/startup_$i"
    rm -rf "$dir" && mkdir -p "$dir"
    s=$(now); "$build/minidb_server" --data "$dir" --port $port >"$dir.log" 2>&1 & pid=$!
    # Sample the log's size every 50 ms during the first start (its peak is
    # what a small disk must hold; M9 truncates it at checkpoints).
    ( peak=0; while kill -0 $pid 2>/dev/null && [ ! -f "$dir.healthy" ]; do
          sz=$(stat -c %s "$dir/minidb.wal" 2>/dev/null || echo 0); [ "$sz" -gt "$peak" ] && peak=$sz
          echo $peak > "$dir.peak"; sleep 0.05; done ) &
    sampler=$!
    wait_healthy; e=$(now)
    touch "$dir.healthy"; wait $sampler
    peak=$(cat "$dir.peak")
    first=$(echo "$e - $s" | bc)
    kill -TERM $pid; wait $pid || true
    db=$(stat -c %s "$dir/minidb.db"); wal=$(stat -c %s "$dir/minidb.wal")
    s=$(now); "$build/minidb_server" --data "$dir" --port $port >>"$dir.log" 2>&1 & pid=$!
    wait_healthy; e=$(now)
    second=$(echo "$e - $s" | bc)
    kill -TERM $pid; wait $pid || true
    printf "run %d: first start %.2f s, data file %d bytes, log %d bytes (peak during the first start %d), second start %.3f s\n" \
        "$i" "$first" "$db" "$wal" "$peak" "$second"
    rm -rf "$dir" "$dir.healthy" "$dir.peak"
done
