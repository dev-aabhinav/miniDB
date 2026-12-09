// Buffer pool and write-ahead log, live.
//   - Every frame of the pool as a square, coloured by what kind of page it
//     holds; a dot marks a dirty page (changed in memory, not yet written), a
//     ring a pinned one (in use right now). Frames flash when the live feed
//     reports an eviction from them.
//   - The pool's hit rate over the last minute, from the live counters.
//   - The tail of the log: which records are durable (fsynced) and which are
//     still only in memory.

import { useEffect, useMemo, useState } from "react";
import { Line, LineChart, ResponsiveContainer, Tooltip, XAxis, YAxis, CartesianGrid } from "recharts";
import { api } from "../lib/api";
import type { BufferPool, WalTail } from "../lib/api";
import { onEvents, ratesBetween, useLive } from "../lib/live";
import { fmtInt, fmtPct } from "../lib/format";

const KINDS = [
  { kind: "leaf", label: "B+ tree leaf", cls: "leaf" },
  { kind: "internal", label: "B+ tree internal", cls: "internal" },
  { kind: "heap", label: "table rows (heap)", cls: "heap" },
  { kind: "other", label: "other (headers, catalog)", cls: "other" },
  { kind: "empty", label: "empty frame", cls: "empty" },
];

// Polls `load` every `ms` while the component is shown.
function usePoll<T>(load: () => Promise<T>, ms: number): T | null {
  const [value, setValue] = useState<T | null>(null);
  useEffect(() => {
    let alive = true;
    const tick = () => load().then((v) => alive && setValue(v)).catch(() => {});
    tick();
    const t = window.setInterval(tick, ms);
    return () => {
      alive = false;
      window.clearInterval(t);
    };
  }, [load, ms]);
  return value;
}

export default function BufferPoolTab() {
  const pool = usePoll<BufferPool>(api.bufferPool, 1000);
  const wal = usePoll<WalTail>(() => api.wal(30), 1000);
  const live = useLive();
  const [flash, setFlash] = useState<Set<number>>(new Set());

  useEffect(
    () =>
      onEvents((events) => {
        const frames = events.filter((e) => e[2] === "evict").map((e) => e[4]);
        if (frames.length === 0) return;
        setFlash(new Set(frames));
        window.setTimeout(() => setFlash(new Set()), 1200);
      }),
    [],
  );

  const counts = useMemo(() => {
    const c: Record<string, number> = {};
    let dirty = 0;
    let pinned = 0;
    for (const f of pool?.frames ?? []) {
      const k = KINDS.some((x) => x.kind === f[4]) ? f[4] : "other";
      c[k] = (c[k] ?? 0) + 1;
      if (f[3]) dirty += 1;
      if (f[2] > 0) pinned += 1;
    }
    return { c, dirty, pinned };
  }, [pool]);

  // Hit rate per second over the last minute (each point: the second ending at t).
  const hitSeries = useMemo(() => {
    const h = live.history;
    const out: { t: number; rate: number | null }[] = [];
    for (let i = 4; i < h.length; i += 4) {
      const r = ratesBetween(h[i - 4], h[i]);
      out.push({ t: Math.round((h[i].t - h[h.length - 1].t) / 1000), rate: r.hitRate === null ? null : r.hitRate * 100 });
    }
    return out;
  }, [live.history]);

  return (
    <>
      <section className="panel" aria-label="Buffer pool frames">
        <h2>Buffer pool</h2>
        <p className="hint">
          {pool ? fmtInt(pool.frames_total) : "…"} frames of 4 KB in memory. Pages are read from disk into a frame on a miss;
          when no frame is free, the least recently used unpinned page is evicted (written back first if dirty).
        </p>
        {pool && (
          <>
            <div className="kpis">
              <Kpi label="hits" value={fmtInt(pool.hits)} />
              <Kpi label="misses" value={fmtInt(pool.misses)} />
              <Kpi label="hit rate (all time)" value={fmtPct(pool.hits / Math.max(1, pool.hits + pool.misses))} />
              <Kpi label="evictions" value={fmtInt(pool.evictions)} />
              <Kpi label="dirty now" value={fmtInt(counts.dirty)} />
              <Kpi label="pinned now" value={fmtInt(counts.pinned)} />
            </div>
            <div className="legend" aria-label="Legend">
              {KINDS.map((k) => (
                <span key={k.kind}>
                  <i className={`swatch frame ${k.cls}`} aria-hidden /> {k.label}: {fmtInt(counts.c[k.kind] ?? 0)}
                </span>
              ))}
              <span><i className="swatch frame other dirty" aria-hidden /> dot = dirty</span>
              <span><i className="swatch frame other pinned" aria-hidden /> ring = pinned</span>
            </div>
            <div className="frames" role="img" aria-label="Buffer pool frames by page kind (counts in the legend)">
              {pool.frames.map(([frame, page, pins, dirty, kind]) => (
                <div key={frame}
                  className={`frame ${KINDS.some((x) => x.kind === kind) ? kind : "other"} ${dirty ? "dirty" : ""} ${pins > 0 ? "pinned" : ""} ${flash.has(frame) ? "evicted" : ""}`}
                  title={page < 0 ? `frame ${frame}: empty` : `frame ${frame}: page ${page} (${kind})${dirty ? ", dirty" : ""}${pins ? `, pinned ×${pins}` : ""}`} />
              ))}
            </div>
          </>
        )}
        <h3 className="chart-title">Hit rate, last minute</h3>
        <p className="chart-sub">Share of page requests served from memory, per second. Gaps: no page requests in that second.</p>
        <div className="chart">
          <ResponsiveContainer>
            <LineChart data={hitSeries} margin={{ top: 8, right: 16, bottom: 4, left: 0 }}>
              <CartesianGrid stroke="var(--grid)" vertical={false} />
              <XAxis dataKey="t" type="number" domain={[-60, 0]} ticks={[-60, -45, -30, -15, 0]} stroke="var(--axis)" tick={{ fill: "var(--text-secondary)", fontSize: 11 }} unit=" s" />
              <YAxis domain={[0, 100]} stroke="var(--axis)" tick={{ fill: "var(--text-secondary)", fontSize: 11 }} unit="%" width={44} />
              <Tooltip content={<HitTip />} />
              <Line type="monotone" dataKey="rate" stroke="var(--series-1)" strokeWidth={2} dot={false} isAnimationActive={false} connectNulls={false} />
            </LineChart>
          </ResponsiveContainer>
        </div>
      </section>

      <section className="panel" aria-label="Write-ahead log">
        <h2>Write-ahead log</h2>
        <p className="hint">
          Every change is written here before the page itself may go to disk. A commit waits until its records are
          durable (fsynced). Durable up to {wal ? fmtInt(wal.durable_end) : "…"} bytes.
        </p>
        <div className="wal">
          {wal?.records.slice().reverse().map((r) => (
            <div key={r.lsn} className={r.durable ? "" : "pending"}>
              {r.durable ? "✓" : "…"} {r.text}
              {!r.durable && " (in memory, not yet on disk)"}
            </div>
          ))}
        </div>
      </section>
    </>
  );
}

function Kpi({ label, value }: { label: string; value: string }) {
  return (
    <div className="kpi">
      <div className="label">{label}</div>
      <div className="value">{value}</div>
    </div>
  );
}

function HitTip({ active, payload }: { active?: boolean; payload?: { payload: { t: number; rate: number | null } }[] }) {
  if (!active || !payload?.length) return null;
  const p = payload[0].payload;
  return (
    <div className="tooltip">
      <div className="t">{p.t === 0 ? "now" : `${-p.t} s ago`}</div>
      <div className="r">{p.rate === null ? "no requests" : `${p.rate.toFixed(1)}% hits`}</div>
    </div>
  );
}
