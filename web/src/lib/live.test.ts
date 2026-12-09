import { describe, expect, it } from "vitest";
import type { Metrics, Tick } from "./api";
import { applyTick, ratesBetween, sampleBefore } from "./live";
import type { LiveState } from "./live";

function metrics(over: Partial<{ hits: number; misses: number; query: number; commit: number; bytes: number }> = {}): Metrics {
  return {
    uptime_s: 1,
    pool: { frames: 1024, hits: over.hits ?? 0, misses: over.misses ?? 0, evictions: 0, pages_written: 0, wal_forced_flushes: 0 },
    log: { records: 0, bytes: over.bytes ?? 0, fsyncs: 0, durable_end: 0 },
    locks: { waits: 0, deadlocks: 0, waiting_now: 0 },
    events: { query: over.query ?? 0, commit: over.commit ?? 0 },
    visitors: 0,
    event_streams: 1,
  };
}

describe("ratesBetween", () => {
  it("divides counter differences by the elapsed time", () => {
    const r = ratesBetween(
      { t: 0, m: metrics({ hits: 100, misses: 0, query: 10, bytes: 0 }) },
      { t: 2000, m: metrics({ hits: 190, misses: 10, query: 30, bytes: 4096 }) },
    );
    expect(r.queriesPerS).toBe(10);
    expect(r.hitRate).toBeCloseTo(0.9);
    expect(r.logBytesPerS).toBe(2048);
  });
  it("has no hit rate without page requests", () => {
    expect(ratesBetween({ t: 0, m: metrics() }, { t: 1000, m: metrics() }).hitRate).toBeNull();
  });
  it("treats a counter that went down as a server restart", () => {
    const r = ratesBetween({ t: 0, m: metrics({ query: 500 }) }, { t: 1000, m: metrics({ query: 3 }) });
    expect(r.queriesPerS).toBe(3);
  });
});

describe("sampleBefore", () => {
  const h = [0, 1000, 2000, 3000, 4000].map((t) => ({ t, m: metrics() }));
  it("finds the newest sample at least n seconds older than the last", () => {
    expect(sampleBefore(h, 2)?.t).toBe(2000);
    expect(sampleBefore(h, 1.5)?.t).toBe(2000);
  });
  it("falls back to the oldest sample", () => {
    expect(sampleBefore(h, 60)?.t).toBe(0);
    expect(sampleBefore([], 5)).toBeUndefined();
  });
});

describe("applyTick", () => {
  const empty: LiveState = { connected: false, metrics: null, history: [], events: [], missed: 0 };
  const tick = (seq: number, n: number, missed = 0): Tick => ({
    batch: { seq, missed, events: Array.from({ length: n }, (_, i) => [seq - n + 1 + i, 0, "commit", i, 0, ""]) },
    metrics: metrics(),
  });
  it("appends events, counts missed ones, and keeps a bounded history", () => {
    let s = applyTick(empty, tick(5, 5, 2), 1000);
    expect(s.connected).toBe(true);
    expect(s.events.length).toBe(5);
    expect(s.missed).toBe(2);
    s = applyTick(s, tick(400, 395), 2000);
    expect(s.events.length).toBe(300);          // only the most recent are kept
    expect(s.events[s.events.length - 1][0]).toBe(400);
    s = applyTick(s, tick(400, 0), 70_000);      // 60 s later: old samples dropped
    expect(s.history.map((x) => x.t)).toEqual([70_000]);
  });
});
