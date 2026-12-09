# Saved benchmark results

Every file records the date, the exact command, machine specs (`nproc`, `lscpu`, RAM) and raw output.

The files dated **2026-11-18 to 2026-11-22** were produced by the original index engine
(`dev-aabhinav/project3`) before it was ported here. The engine code they measured was copied
unchanged (only the namespace was renamed), so they remain valid for the index layer.
They were run on a shared 4-vCPU KVM cloud VM, not a dedicated machine.

**Layout change in M2:** every page now starts with an 8-byte page LSN, so node capacities changed
(leaf 255 -> 254 keys, internal 340 -> 339 children, hash directory 1024 -> 512 entries per page).
The project3 files above were measured with the OLD capacities and have not been re-run yet.

M2 results: `recovery_2026-12-08.md` (recovery time vs log size, log volume per insert) and
`crash_test_2026-12-08.md` (2 x 1,000 random kills).

M3/M4 results: `concurrency_2026-12-09.md`, `crash_test_threads_2026-12-09.md`, `bank_crash_test_2026-12-09.md`.

M5 results:
- `table_2026-12-09.md`: insert cost of indexes, index scan vs full scan by selectivity.
- `table_crash_test_2026-12-09.md`: tables with two indexes, 2 x 300 random kills.
- `crash_test_threads_m5_2026-12-09.md`: the 4-thread crash runs repeated after two recovery bugs were
  found and fixed in M5 (the M3 file's runs passed, but did not hit them; see that file).
- `tree_bytes_keys_2026-12-09.md`: B+ tree throughput after the byte-key change (single-thread cost).
- `sql_2026-12-09.md`: the SQL planner's choices against both measured plans (and the recalibration they led to), SQL overhead.

M7-M9 results:
- `server_startup_2026-12-09.md`, `crashlab_runs_2026-12-09.md` (M7), `loadtest_2026-12-09.md` (M8).
- `m9_readonly_and_truncation_2026-12-09.md`: before/after M9 (read-only transactions, log truncation);
  supersedes the load test numbers and the log sizes of the two files above.
- `crash_campaign_m9_2026-12-09.md`: every crash test repeated after M9.

The index of everything, with commands: [docs/BENCHMARKS.md](../../docs/BENCHMARKS.md).
