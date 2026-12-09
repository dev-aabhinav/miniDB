# Server startup: seeding cost and disk use (M7)

`minidb_server` on an empty data directory creates the shared demo tables (users 10,000, orders 50,000,
products 200, six indexes, ANALYZE, checkpoint) before it answers. Measured: time from launch until
`GET /api/health` answers, the files left behind, and a second start on the same data (no seeding, clean
shutdown so no recovery). fsync on (the server's real configuration).

```
date (UTC): 2026-12-09 17:21:11
commit: 976b78d
command: bench/server_startup.sh build <scratch dir> 3
machine: shared cloud VM (KVM), 4 vCPUs Intel Xeon @ 2.30GHz, 15 GB RAM, virtio disk, Linux 6.18
compiler: g++ 13.3.0, -O3 -DNDEBUG -std=c++17 (CMake Release); nothing else running

run 1: first start 5.56 s, data file 11186176 bytes, log 1589389756 bytes, second start 0.064 s
run 2: first start 5.79 s, data file 11186176 bytes, log 1589389756 bytes, second start 0.062 s
run 3: first start 6.44 s, data file 11186176 bytes, log 1589389756 bytes, second start 0.065 s
```

## Reading it
- First start: **5.6-6.4 s**. Later starts: **~0.06 s** (the data survives restarts).
- The data file is **11 MB**; the write-ahead log is **1.59 GB**, 142 times larger. Every page change is
  logged as before and after images of the changed byte range (ADR 0017: about 7 KB per random B+ tree
  insert), building six indexes over 60,000 rows changes many pages, and nothing truncates the log after
  a checkpoint yet.
- Consequence for deployment (M10): a host with a small disk cannot even finish seeding, and visitor
  activity grows the log further. Log truncation after a checkpoint (and smaller log records) is the fix;
  it is listed as an owner decision in the M7 summary.
