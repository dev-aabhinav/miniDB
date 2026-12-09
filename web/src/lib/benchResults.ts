// Saved benchmark results shown in the Performance tab. These are NOT live:
// each number is copied from a results file in bench/results/ (date,
// command, machine and raw output are there), and the UI links to it.

export const REPO_URL = "https://github.com/dev-aabhinav/miniDB";
export const resultUrl = (file: string): string => `${REPO_URL}/blob/main/bench/results/${file}`;

// Sequential flooding, LRU vs LRU-2 (bench_flooding, 2026-11-22): the share of
// Zipf point lookups that needed at least one disk read, while a full scan
// ran through the same buffer pool (phase B). Deterministic: both process
// runs gave the same percentages.
export const FLOODING_FILE = "flooding_2026-11-22.md";
export const flooding = [
  { pool: "512 frames (9%)", lru: 50.0, lru2: 31.1, lruBefore: 39.2, lru2Before: 31.7 },
  { pool: "1024 frames (18%)", lru: 37.9, lru2: 21.6, lruBefore: 26.6, lru2Before: 21.7 },
  { pool: "2048 frames (36%)", lru: 21.8, lru2: 10.2, lruBefore: 13.2, lru2Before: 10.6 },
];

export const headlineResults = [
  { what: "SQL point lookup (parse, plan, execute, autocommit)", value: "6.8 µs", file: "sql_2026-12-09.md" },
  { what: "Selective join: index nested loop vs nested loop", value: "0.9 ms vs 737 ms", file: "sql_2026-12-09.md" },
  { what: "Crash lab: kill -9 and recover, verified", value: "200 / 200", file: "crashlab_runs_2026-12-09.md" },
  { what: "Recovery after 71 MB of log, nothing flushed", value: "388 ms", file: "recovery_2026-12-08.md" },
  { what: "Inserts/s with 0 / 1 / 2 secondary indexes", value: "72k / 27k / 16k", file: "table_2026-12-09.md" },
];
