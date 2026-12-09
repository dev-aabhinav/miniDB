// Query console: type SQL, run it on the visitor's own session, see rows,
// plans and errors. The schema list on the left shows the shared tables
// (read-only) and the visitor's own.

import { useCallback, useEffect, useState } from "react";
import { api, ApiError } from "../lib/api";
import type { QueryResult, SqlValue, TableInfo } from "../lib/api";
import { fmtInt } from "../lib/format";

const EXAMPLES: { label: string; sql: string }[] = [
  { label: "Point lookup", sql: "SELECT id, name, city, age FROM users WHERE id = 42" },
  { label: "Composite index", sql: "EXPLAIN SELECT name FROM users WHERE city = 'pune' AND age = 30" },
  { label: "Join", sql: "SELECT u.name, o.amount FROM users u JOIN orders o ON o.user_id = u.id WHERE u.id = 7" },
  { label: "Plan with actuals", sql: "EXPLAIN ANALYZE SELECT COUNT(*) FROM orders WHERE status = 'new'" },
  { label: "Your own table", sql: "CREATE TABLE notes (id INTEGER NOT NULL, body VARCHAR(40))" },
  { label: "Insert", sql: "INSERT INTO notes VALUES (1, 'hello'), (2, 'world')" },
  { label: "Transaction", sql: "BEGIN" },
];

// The line of `sql` an error points at, and a caret under its column.
export function caretFor(sql: string, line?: number, column?: number): string | null {
  if (!line || !column) return null;
  const text = sql.split("\n")[line - 1];
  if (text === undefined) return null;
  return `${text}\n${" ".repeat(Math.max(0, column - 1))}^`;
}

function Cell({ v }: { v: SqlValue }) {
  if (v === null) return <td className="null">NULL</td>;
  return <td className={typeof v === "number" ? "num" : undefined}>{String(v)}</td>;
}

export default function ConsoleTab() {
  const [sql, setSql] = useState(EXAMPLES[0].sql);
  const [ran, setRan] = useState("");
  const [result, setResult] = useState<QueryResult | null>(null);
  const [failure, setFailure] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [tables, setTables] = useState<TableInfo[]>([]);
  const [history, setHistory] = useState<string[]>([]);

  const loadTables = useCallback(() => {
    api.tables().then((t) => setTables(t.tables)).catch(() => {});
  }, []);
  useEffect(loadTables, [loadTables]);

  const run = async () => {
    const text = sql.trim();
    if (!text || busy) return;
    setBusy(true);
    setFailure(null);
    try {
      const r = await api.query(text);
      setResult(r);
      setRan(text);
      setHistory((h) => [text, ...h.filter((x) => x !== text)].slice(0, 10));
      if (/^\s*(create|drop|insert|delete|update|commit|rollback|analyze)/i.test(text)) loadTables();
    } catch (e) {
      setResult(null);
      setFailure(e instanceof ApiError ? e.message : "The server could not be reached.");
    } finally {
      setBusy(false);
    }
  };

  const shared = tables.filter((t) => t.shared);
  const own = tables.filter((t) => !t.shared);
  const caret = result && !result.ok ? caretFor(ran, result.error?.line, result.error?.column) : null;

  return (
    <div className="console">
      <section className="panel schema" aria-label="Tables">
        <h2>Tables</h2>
        <p className="hint">Shared tables are read-only. Create your own (up to 5) to write.</p>
        <h3>Shared</h3>
        {shared.map((t) => <TableEntry key={t.name} t={t} />)}
        <h3>Yours</h3>
        {own.length === 0 ? <p className="muted">None yet.</p> : own.map((t) => <TableEntry key={t.name} t={t} />)}
      </section>

      <section className="panel" aria-label="Query">
        <h2>Query console</h2>
        <p className="hint">
          One statement at a time, on your own session: <code>BEGIN</code> … <code>COMMIT</code> spans several runs.
          Ctrl+Enter runs.
        </p>
        <label className="sr-only" htmlFor="sql">SQL statement</label>
        <textarea
          id="sql"
          className="editor"
          value={sql}
          spellCheck={false}
          onChange={(e) => setSql(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === "Enter" && (e.ctrlKey || e.metaKey)) {
              e.preventDefault();
              void run();
            }
          }}
        />
        <div className="examples" aria-label="Example statements">
          {EXAMPLES.map((x) => (
            <button key={x.label} onClick={() => setSql(x.sql)}>{x.label}</button>
          ))}
        </div>
        <div className="row">
          <button className="primary" onClick={() => void run()} disabled={busy}>
            {busy ? "Running…" : "Run"}
          </button>
          {history.length > 0 && (
            <select aria-label="Recent statements" value="" onChange={(e) => e.target.value && setSql(e.target.value)}>
              <option value="">Recent…</option>
              {history.map((h) => <option key={h} value={h}>{h.length > 70 ? `${h.slice(0, 70)}…` : h}</option>)}
            </select>
          )}
          <span className="spacer" />
          {result?.in_transaction && <span className="badge txn">inside a transaction</span>}
        </div>

        {failure && <p className="error" role="alert">{failure}</p>}
        {result && (
          <div aria-live="polite">
            <div className="result-meta">
              <span className={result.ok ? "ok-text" : "error"}>{result.ok ? result.message : "Error"}</span>
              <span>{result.elapsed_ms.toFixed(2)} ms in the engine</span>
              {result.truncated && <span>showing the first {fmtInt(result.rows.length)} rows</span>}
            </div>
            {!result.ok && (
              <>
                <p className="error" role="alert">{result.error?.message}</p>
                {caret && <pre className="caret">{caret}</pre>}
              </>
            )}
            {result.plan && <pre className="plan">{result.plan}</pre>}
            {result.columns.length > 0 && (
              <div className="table-wrap">
                <table className="data">
                  <thead>
                    <tr>{result.columns.map((c, i) => <th key={i}>{c}</th>)}</tr>
                  </thead>
                  <tbody>
                    {result.rows.map((row, i) => (
                      <tr key={i}>{row.map((v, j) => <Cell key={j} v={v} />)}</tr>
                    ))}
                  </tbody>
                </table>
              </div>
            )}
          </div>
        )}
      </section>
    </div>
  );
}

function TableEntry({ t }: { t: TableInfo }) {
  return (
    <details>
      <summary>
        {t.name} <span className="muted">({fmtInt(t.rows)} rows)</span>
      </summary>
      <ul>
        {t.columns.map((c) => (
          <li key={c.name}>
            {c.name} {c.type}
            {c.nullable ? "" : " NOT NULL"}
          </li>
        ))}
        {t.indexes.map((i) => (
          <li key={i.name}>
            index {i.name} ({i.columns}){i.unique ? " UNIQUE" : ""}
          </li>
        ))}
      </ul>
    </details>
  );
}
