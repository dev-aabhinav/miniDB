// Header: name, connection state, and live numbers computed over the last
// 5 seconds of the event stream.

import { ratesBetween, sampleBefore, useLive } from "../lib/live";
import { fmtBytes, fmtPct, fmtRate } from "../lib/format";

export default function Header() {
  const live = useLive();
  const last = live.history[live.history.length - 1];
  const before = sampleBefore(live.history, 5);
  const r = last && before && before !== last ? ratesBetween(before, last) : null;
  return (
    <header className="header">
      <div className="brand">
        <h1>miniDB</h1>
        <span className="tagline">a relational database built from scratch in C++, running live</span>
      </div>
      <span className={`conn ${live.connected ? "on" : ""}`} role="status">
        <span className="dot" aria-hidden />
        {live.connected ? "live" : "connecting…"}
      </span>
      <div className="stats" aria-label="Live numbers, last 5 seconds">
        <Stat label="API queries" value={r ? fmtRate(r.queriesPerS) : "–"} />
        <Stat label="commits" value={r ? fmtRate(r.commitsPerS) : "–"} />
        <Stat label="pool hit rate" value={r ? fmtPct(r.hitRate) : "–"} />
        <Stat label="log written" value={r ? `${fmtBytes(r.logBytesPerS)}/s` : "–"} />
        <Stat label="visitors" value={live.metrics ? String(live.metrics.visitors) : "–"} />
      </div>
    </header>
  );
}

function Stat({ label, value }: { label: string; value: string }) {
  return (
    <div className="stat">
      <span className="label">{label}</span>
      <span className="value">{value}</span>
    </div>
  );
}
