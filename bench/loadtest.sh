#!/usr/bin/env bash
# The dashboard's load test (M8, ADR 0035), run from the command line: a fresh
# server (Release build, fresh data directory, shared tables seeded), then
# `runs` load tests of each workload through the real API, one after another
# (30 s cooldown between runs), printing each run's totals.
#
# usage: bench/loadtest.sh <build dir> <scratch dir> [runs]
set -euo pipefail
build=$1
scratch=$2
runs=${3:-3}
port=18095
dir="$scratch/loadtest_data"
rm -rf "$dir" && mkdir -p "$dir"
"$build/minidb_server" --data "$dir" --port $port >"$dir.log" 2>&1 &
pid=$!
trap 'kill -TERM $pid 2>/dev/null; wait $pid 2>/dev/null; rm -rf "$dir"' EXIT
until curl -s "localhost:$port/api/health" >/dev/null; do sleep 0.2; done
token=$(curl -s -X POST "localhost:$port/api/session" | python3 -c 'import sys,json;print(json.load(sys.stdin)["token"])')
first=1
for workload in read mixed; do
    for i in $(seq 1 "$runs"); do
        [ $first -eq 1 ] || sleep 31   # the server's cooldown between runs
        first=0
        curl -s -X POST -H "X-Visitor-Token: $token" "localhost:$port/api/loadtest?workload=$workload" >/dev/null
        until curl -s "localhost:$port/api/loadtest" | grep -q '"phase":"\(done\|failed\)"'; do sleep 0.5; done
        curl -s "localhost:$port/api/loadtest" | python3 -c '
import sys, json
d = json.load(sys.stdin)
d["hit"] = 100 * d["pool_hits"] / max(1, d["pool_hits"] + d["pool_misses"])
d["secs"] = d["duration_ms"] / 1000
print("{workload:5} run {run}: {ops} statements in {secs:.2f} s = {ops_per_s:.0f}/s, p50 {p50_us:.0f} us, "
      "p99 {p99_us:.0f} us, max {max_us:.0f} us, inserts {writes}, errors {errors}, pool hit rate {hit:.2f}%".format(**d))'
    done
done
