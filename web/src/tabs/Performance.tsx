// Performance: a load test run inside the server's engine, measured live,
// and saved benchmark results (each linked to its raw output).
//
// Charts follow one rule each: one y-axis per chart (throughput and latency
// are separate charts, never two scales on one), a legend for two series,
// numbers available as a table.

import { useCallback, useEffect, useState } from "react";
import {
  Bar, BarChart, CartesianGrid, LabelList, Legend, Line, LineChart, ResponsiveContainer, Tooltip, XAxis, YAxis,
} from "recharts";
import { api, ApiError } from "../lib/api";
import type { LoadTestStatus, Workload } from "../lib/api";
import { flooding, FLOODING_FILE, headlineResults, resultUrl } from "../lib/benchResults";
import { fmtInt, fmtPct, fmtUs } from "../lib/format";

const axis = { stroke: "var(--axis)", tick: { fill: "var(--text-secondary)", fontSize: 11 } };

export default function PerformanceTab() {
  const [st, setSt] = useState<LoadTestStatus | null>(null);
  const [workload, setWorkload] = useState<Workload>("read");
  const [error, setError] = useState<string | null>(null);
  const running = st?.phase === "running";

  const refresh = useCallback(async () => {
    try {
      setSt(await api.loadTest());
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  }, []);
  useEffect(() => {
    void refresh();
  }, [refresh]);
  useEffect(() => {
    if (!running) return;
    const t = window.setInterval(() => void refresh(), 500);
    return () => window.clearInterval(t);
  }, [running, refresh]);

  const start = async () => {
    setError(null);
    try {
      await api.startLoadTest(workload);
      await refresh();
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  };

  const series = (st?.series ?? []).map(([t, ops, p50, p99, reads, writes]) => ({
    t: t / 1000, ops, p50, p99, reads, writes,
  }));
  const hitRate = st && st.pool_hits + st.pool_misses > 0 ? st.pool_hits / (st.pool_hits + st.pool_misses) : null;

  return (
    <>
      <section className="panel" aria-label="Load test">
        <h2>Load test</h2>
        <p className="hint">
          Runs for 5 seconds inside the server, on the same engine everyone is using: 4 threads, each with its own SQL
          session. <b>read</b>: <code>SELECT name FROM users WHERE id = ?</code> with random ids. <b>mixed</b>: the same
          plus 10% <code>INSERT</code>s into a private table (at most 1,000), each committed with an fsync. Latency is
          measured around each statement: parse, plan, execute, commit. One run at a time, then a 30 s pause.
        </p>
        <div className="row">
          <label htmlFor="workload">Workload</label>
          <select id="workload" value={workload} onChange={(e) => setWorkload(e.target.value as Workload)} disabled={running}>
            <option value="read">read</option>
            <option value="mixed">mixed (90% read, 10% insert)</option>
          </select>
          <button className="primary" onClick={() => void start()} disabled={running}>
            {running ? "Running…" : "Start load test"}
          </button>
          {st && st.run > 0 && <span className="muted">run {st.run} · {st.workload} · {st.phase}</span>}
        </div>
        {error && <p className="error" role="alert">{error}</p>}
        {st?.phase === "failed" && <p className="error" role="alert">The load test failed: {st.error}</p>}

        {st && st.run > 0 && (
          <>
            {st.phase === "done" && (
              <div className="kpis">
                <Kpi label="statements" value={fmtInt(st.ops)} />
                <Kpi label="throughput" value={`${fmtInt(st.ops_per_s)}/s`} />
                <Kpi label="median latency" value={fmtUs(st.p50_us)} />
                <Kpi label="99th percentile" value={fmtUs(st.p99_us)} />
                <Kpi label="slowest" value={fmtUs(st.max_us)} />
                <Kpi label="inserts" value={fmtInt(st.writes)} />
                <Kpi label="pool hit rate" value={fmtPct(hitRate)} />
                <Kpi label="errors" value={fmtInt(st.errors)} />
              </div>
            )}
            <h3 className="chart-title">Throughput</h3>
            <p className="chart-sub">Statements completed per second, in 250 ms windows.</p>
            <div className="chart">
              <ResponsiveContainer>
                <LineChart data={series} margin={{ top: 8, right: 16, bottom: 4, left: 8 }}>
                  <CartesianGrid stroke="var(--grid)" vertical={false} />
                  <XAxis dataKey="t" type="number" domain={[0, 5]} unit=" s" {...axis} />
                  <YAxis {...axis} width={60} tickFormatter={(v: number) => fmtInt(v)} />
                  <Tooltip content={<WindowTip />} />
                  <Line dataKey="ops" name="statements/s" stroke="var(--series-1)" strokeWidth={2} dot={false} isAnimationActive={false} />
                </LineChart>
              </ResponsiveContainer>
            </div>
            <h3 className="chart-title">Latency</h3>
            <p className="chart-sub">Median and 99th percentile per 250 ms window, in microseconds.</p>
            <div className="chart">
              <ResponsiveContainer>
                <LineChart data={series} margin={{ top: 8, right: 16, bottom: 4, left: 8 }}>
                  <CartesianGrid stroke="var(--grid)" vertical={false} />
                  <XAxis dataKey="t" type="number" domain={[0, 5]} unit=" s" {...axis} />
                  <YAxis {...axis} width={60} unit=" µs" />
                  <Tooltip content={<WindowTip />} />
                  <Legend itemSorter={null} wrapperStyle={{ fontSize: 12, color: "var(--text-secondary)" }} />
                  <Line dataKey="p50" name="median (p50)" stroke="var(--series-1)" strokeWidth={2} dot={false} isAnimationActive={false} />
                  <Line dataKey="p99" name="99th percentile" stroke="var(--series-2)" strokeWidth={2} dot={false} isAnimationActive={false} />
                </LineChart>
              </ResponsiveContainer>
            </div>
            {series.length > 0 && (
              <details>
                <summary>Show the numbers</summary>
                <div className="table-wrap" style={{ marginTop: 8 }}>
                  <table className="data">
                    <thead>
                      <tr><th>window end</th><th>statements/s</th><th>p50</th><th>p99</th><th>reads</th><th>inserts</th></tr>
                    </thead>
                    <tbody>
                      {series.map((w) => (
                        <tr key={w.t}>
                          <td className="num">{w.t.toFixed(2)} s</td>
                          <td className="num">{fmtInt(w.ops)}</td>
                          <td className="num">{fmtUs(w.p50)}</td>
                          <td className="num">{fmtUs(w.p99)}</td>
                          <td className="num">{fmtInt(w.reads)}</td>
                          <td className="num">{fmtInt(w.writes)}</td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                </div>
              </details>
            )}
          </>
        )}
      </section>

      <section className="panel" aria-label="Saved benchmark results">
        <h2>Saved benchmarks</h2>
        <p className="hint">
          Measured offline on a shared 4-vCPU cloud VM; each links to its date, command, machine and raw output.
        </p>
        <h3 className="chart-title">LRU vs LRU-2 while a full scan runs</h3>
        <p className="chart-sub">
          Share of point lookups that had to read from disk while a table scan passed through the same buffer pool.
          Lower is better. LRU lets the scan flush the hot pages; LRU-2 keeps them.{" "}
          <a href={resultUrl(FLOODING_FILE)}>Raw results</a>
        </p>
        <div className="chart" style={{ height: 240 }}>
          <ResponsiveContainer>
            <BarChart data={flooding} margin={{ top: 20, right: 16, bottom: 4, left: 8 }} barGap={3}>
              <CartesianGrid stroke="var(--grid)" vertical={false} />
              <XAxis dataKey="pool" {...axis} />
              <YAxis {...axis} unit="%" width={48} />
              <Tooltip content={<FloodTip />} cursor={{ fill: "var(--surface-3)" }} />
              <Legend itemSorter={null} wrapperStyle={{ fontSize: 12, color: "var(--text-secondary)" }} />
              <Bar dataKey="lru" name="LRU" fill="var(--series-1)" radius={[4, 4, 0, 0]} isAnimationActive={false}>
                <LabelList dataKey="lru" position="top" fill="var(--text-secondary)" fontSize={11} formatter={(v) => `${v}%`} />
              </Bar>
              <Bar dataKey="lru2" name="LRU-2" fill="var(--series-2)" radius={[4, 4, 0, 0]} isAnimationActive={false}>
                <LabelList dataKey="lru2" position="top" fill="var(--text-secondary)" fontSize={11} formatter={(v) => `${v}%`} />
              </Bar>
            </BarChart>
          </ResponsiveContainer>
        </div>
        <h3>Headline numbers</h3>
        <div className="table-wrap">
          <table className="data">
            <tbody>
              {headlineResults.map((r) => (
                <tr key={r.what}>
                  <td style={{ whiteSpace: "normal", fontFamily: "var(--sans)" }}>{r.what}</td>
                  <td className="num">{r.value}</td>
                  <td><a href={resultUrl(r.file)}>source</a></td>
                </tr>
              ))}
            </tbody>
          </table>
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

type WindowRow = { t: number; ops: number; p50: number; p99: number; reads: number; writes: number };

function WindowTip({ active, payload }: { active?: boolean; payload?: { payload: WindowRow }[] }) {
  if (!active || !payload?.length) return null;
  const w = payload[0].payload;
  return (
    <div className="tooltip">
      <div className="t">window ending at {w.t.toFixed(2)} s</div>
      <div className="r">{fmtInt(w.ops)} statements/s</div>
      <div className="r"><i className="swatch" style={{ background: "var(--series-1)" }} /> p50 {fmtUs(w.p50)}</div>
      <div className="r"><i className="swatch" style={{ background: "var(--series-2)" }} /> p99 {fmtUs(w.p99)}</div>
      <div className="r">{fmtInt(w.reads)} reads, {fmtInt(w.writes)} inserts</div>
    </div>
  );
}

type FloodRow = (typeof flooding)[number];

function FloodTip({ active, payload }: { active?: boolean; payload?: { payload: FloodRow }[] }) {
  if (!active || !payload?.length) return null;
  const f = payload[0].payload;
  return (
    <div className="tooltip">
      <div className="t">pool of {f.pool}</div>
      <div className="r"><i className="swatch" style={{ background: "var(--series-1)" }} /> LRU {f.lru}% during the scan ({f.lruBefore}% before)</div>
      <div className="r"><i className="swatch" style={{ background: "var(--series-2)" }} /> LRU-2 {f.lru2}% during the scan ({f.lru2Before}% before)</div>
    </div>
  );
}
