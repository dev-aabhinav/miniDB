// Crash lab (ADR 0033): start a real crash test and watch it. The server
// starts a worker process doing bank transfers on its own small database,
// kills it with SIGKILL at a random moment, recovers the database in a new
// process and checks that no money was created or lost.

import { useCallback, useEffect, useState } from "react";
import { api, ApiError } from "../lib/api";
import type { CrashLabStatus, CrashPhase } from "../lib/api";
import { fmtInt } from "../lib/format";

const STEPS: { phase: CrashPhase; label: string }[] = [
  { phase: "starting", label: "1. start the worker" },
  { phase: "running", label: "2. transfers, then kill -9" },
  { phase: "recovering", label: "3. recover in a new process" },
  { phase: "done", label: "4. verify" },
];
const ORDER: CrashPhase[] = ["idle", "starting", "running", "recovering", "done"];

export default function CrashLabTab() {
  const [st, setSt] = useState<CrashLabStatus | null>(null);
  const [error, setError] = useState<string | null>(null);
  const running = st !== null && ["starting", "running", "recovering"].includes(st.phase);

  const refresh = useCallback(async () => {
    try {
      setSt(await api.crashLab());
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  }, []);

  useEffect(() => {
    void refresh();
  }, [refresh]);
  useEffect(() => {
    if (!running) return;
    const t = window.setInterval(() => void refresh(), 300);
    return () => window.clearInterval(t);
  }, [running, refresh]);

  const start = async () => {
    setError(null);
    try {
      await api.startCrashLab();
      await refresh();
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  };

  const at = st ? ORDER.indexOf(st.phase === "failed" ? "recovering" : st.phase) : 0;
  return (
    <section className="panel" aria-label="Crash lab">
      <h2>Crash lab</h2>
      <p className="hint">
        A real crash, not a simulation. A separate worker process moves money between 20 accounts (1,000 each) in SQL
        transactions on its own small database. At a random moment it is killed with <code>kill -9</code>: no cleanup, no
        flush. A new process then opens the database, which runs recovery from the write-ahead log, and checks the total is
        still exactly 20,000. The shared tables and your session are not touched.
      </p>
      <div className="row">
        <button className="primary" onClick={() => void start()} disabled={running}>
          {running ? "Running…" : "Crash it"}
        </button>
        {st && st.run > 0 && (
          <span className="muted">
            Runs since the server started: {st.runs_verified} verified, {st.runs_failed} failed
          </span>
        )}
      </div>
      {error && <p className="error" role="alert">{error}</p>}

      {st && st.run > 0 && (
        <>
          <div className="steps" aria-label="Progress">
            {STEPS.map((s) => {
              const i = ORDER.indexOf(s.phase);
              const cls = st.phase === s.phase && running ? "active" : i <= at ? "done" : "";
              return <span key={s.phase} className={`step ${cls}`}>{s.label}</span>;
            })}
          </div>
          {(st.phase === "done" || st.phase === "failed") && (
            <>
              <div className="verdict" role="status">
                {st.verified ? (
                  <span className="ok-text">✓ Verified: total {fmtInt(st.total)}, table and index consistent</span>
                ) : (
                  <span className="error">✗ Verification failed (total {fmtInt(st.total)})</span>
                )}
              </div>
              <div className="kpis">
                <Kpi label="transfers committed before the kill" value={fmtInt(st.committed_before_kill)} />
                <Kpi label="worker ran" value={`${st.ran_ms.toFixed(0)} ms`} />
                <Kpi label="recovery took" value={`${st.recovery_ms.toFixed(1)} ms`} />
                <Kpi label="unfinished transactions rolled back" value={fmtInt(st.losers)} />
                <Kpi label="undo steps (logical / physical)" value={`${st.undo_logical} / ${st.undo_physical}`} />
                <Kpi label="torn log tail cut" value={st.torn_tail ? "yes" : "no"} />
              </div>
            </>
          )}
          <h3>What happened (run {st.run})</h3>
          <div className="log" aria-live="polite">{st.log.join("\n")}</div>
        </>
      )}
    </section>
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
