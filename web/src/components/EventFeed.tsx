// The live event feed: the newest engine events first. Each line says what
// happened in plain words; the numbers are page ids, transaction ids or LSNs
// as documented in docs/API.md.

import type { EngineEvent } from "../lib/api";
import { useLive } from "../lib/live";
import { fmtBytes } from "../lib/format";

export function describe(e: EngineEvent): string {
  const [, , type, a, b, detail] = e;
  switch (type) {
    case "split": return `${detail} page ${a} split, new page ${b}`;
    case "merge": return `${detail} page ${b} merged into ${a}`;
    case "new_root": return `tree grew a level, root ${a}`;
    case "root_collapse": return `tree lost a level, root ${a}`;
    case "evict": return `page ${a} evicted from frame ${b}`;
    case "page_write": return `page ${a} written to disk`;
    case "log_flush": return `log durable up to ${fmtBytes(a)}`;
    case "checkpoint": return `checkpoint at LSN ${a}`;
    case "commit": return `txn ${a} committed`;
    case "abort": return `txn ${a} rolled back`;
    case "lock_wait": return `txn ${a} waits for ${detail}`;
    case "deadlock": return `deadlock: txn ${a} chosen as victim`;
    case "query": return `${detail || "statement"} ${b ? "ran" : "failed"} in ${(a / 1000).toFixed(2)} ms`;
    case "crash_lab": return detail;
    default: return `${type} ${a} ${b} ${detail}`;
  }
}

export default function EventFeed() {
  const live = useLive();
  const recent = live.events.slice(-120).reverse();
  return (
    <aside className="panel feed" aria-label="Live engine events">
      <h2>Live events</h2>
      <p className="hint">
        What the engine is doing right now, sent 4 times a second.
        {live.missed > 0 && ` ${live.missed.toLocaleString("en-US")} events were too many to show.`}
      </p>
      {recent.length === 0 ? (
        <p className="muted">Nothing yet. Run a query to see events.</p>
      ) : (
        <ol>
          {recent.map((e) => (
            <li key={e[0]}>
              <span className={`type ${e[2]}`}>{e[2]}</span>
              <span>{describe(e)}</span>
            </li>
          ))}
        </ol>
      )}
    </aside>
  );
}
