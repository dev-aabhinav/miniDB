// B+ tree view (ADR 0010): the nodes of an index, laid out with d3-hierarchy
// and drawn as SVG. It
//   - redraws when the live feed reports a split, merge or root change on a
//     page it shows, and outlines the pages that changed;
//   - animates a lookup: the pages a search visits, one per step, at the
//     chosen speed (GET /api/tree/path);
//   - can create a small index of the visitor's own and insert keys into it,
//     so splits happen in front of you.

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { api, ApiError } from "../lib/api";
import type { SearchPath, TableInfo, TreeSnapshot } from "../lib/api";
import { onEvents } from "../lib/live";
import { layoutTree, NODE_H, NODE_W, summarizeKeys } from "../lib/treeLayout";

const TREE_EVENTS = new Set(["split", "merge", "new_root", "root_collapse"]);
const DEMO_TABLE = "demo";
const DEMO_INDEX = "demo_k";

export default function TreeTab() {
  const [indexes, setIndexes] = useState<{ name: string; label: string }[]>([]);
  const [index, setIndex] = useState("users_id");
  const [snap, setSnap] = useState<TreeSnapshot | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [changed, setChanged] = useState<Set<number>>(new Set());
  const [searchKey, setSearchKey] = useState("42");
  const [path, setPath] = useState<SearchPath | null>(null);
  const [step, setStep] = useState(-1);
  const [speedMs, setSpeedMs] = useState(600);
  const [scale, setScale] = useState(1);
  const [busy, setBusy] = useState(false);
  const nextDemoKey = useRef(1);

  const loadIndexes = useCallback(async () => {
    const t = await api.tables();
    setIndexes(
      t.tables.flatMap((tb: TableInfo) =>
        tb.indexes.map((i) => ({ name: i.name, label: `${i.name} — ${tb.name} (${i.columns})${tb.shared ? "" : " · yours"}` })),
      ),
    );
  }, []);

  const load = useCallback(async () => {
    try {
      setSnap(await api.tree(index, 300));
      setError(null);
    } catch (e) {
      setSnap(null);
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  }, [index]);

  useEffect(() => {
    loadIndexes().catch(() => {});
  }, [loadIndexes]);
  useEffect(() => {
    setPath(null);
    setStep(-1);
    void load();
  }, [load]);

  // Redraw (at most twice a second) when a split / merge touches a shown page.
  const shownPages = useMemo(() => new Set(snap?.nodes.map((n) => n.page) ?? []), [snap]);
  const pending = useRef<number | null>(null);
  useEffect(
    () =>
      onEvents((events) => {
        const hit = events.filter((e) => TREE_EVENTS.has(e[2]) && (shownPages.has(e[3]) || shownPages.has(e[4])));
        if (hit.length === 0) return;
        setChanged(new Set(hit.flatMap((e) => [e[3], e[4]])));
        if (pending.current === null) {
          pending.current = window.setTimeout(() => {
            pending.current = null;
            void load();
          }, 500);
        }
        window.setTimeout(() => setChanged(new Set()), 2500);
      }),
    [shownPages, load],
  );

  // Step through the search path.
  useEffect(() => {
    if (!path || step < 0 || step >= path.pages.length - 1) return;
    const t = window.setTimeout(() => setStep((s) => s + 1), speedMs);
    return () => window.clearTimeout(t);
  }, [path, step, speedMs]);

  const search = async () => {
    try {
      const p = await api.treePath(index, searchKey);
      setPath(p);
      setStep(0);
      setError(null);
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    }
  };

  const makeDemo = async () => {
    setBusy(true);
    try {
      const t = await api.tables();
      if (!t.tables.some((x) => !x.shared && x.name === DEMO_TABLE)) {
        for (const q of [`CREATE TABLE ${DEMO_TABLE} (k INTEGER NOT NULL)`, `CREATE UNIQUE INDEX ${DEMO_INDEX} ON ${DEMO_TABLE} (k)`]) {
          const r = await api.query(q);
          if (!r.ok) throw new ApiError(400, r.error?.message ?? "failed");
        }
      }
      await loadIndexes();
      setIndex(DEMO_INDEX);
      setError(null);
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    } finally {
      setBusy(false);
    }
  };

  const insertKeys = async (n: number) => {
    setBusy(true);
    try {
      if (nextDemoKey.current === 1) {
        // The table may already hold keys (a reload): continue after the largest.
        const top = await api.query(`SELECT k FROM ${DEMO_TABLE} ORDER BY k DESC LIMIT 1`);
        if (top.ok && top.rows.length === 1) nextDemoKey.current = Number(top.rows[0][0]) + 1;
      }
      // Shuffled keys, so splits happen all over the tree, not only on the right.
      const keys = Array.from({ length: n }, () => nextDemoKey.current++);
      for (let i = keys.length - 1; i > 0; --i) {
        const j = Math.floor(Math.random() * (i + 1));
        [keys[i], keys[j]] = [keys[j], keys[i]];
      }
      const r = await api.query(`INSERT INTO ${DEMO_TABLE} VALUES ${keys.map((k) => `(${k})`).join(", ")}`);
      if (!r.ok) setError(r.error?.message ?? "insert failed");
      await load();
    } catch (e) {
      setError(e instanceof ApiError ? e.message : "The server could not be reached.");
    } finally {
      setBusy(false);
    }
  };

  const layout = useMemo(() => (snap ? layoutTree(snap) : null), [snap]);
  const visited = new Set(path && step >= 0 ? path.pages.slice(0, step + 1) : []);
  const pos = new Map(layout?.nodes.map((n) => [n.page, n]) ?? []);

  // Keep the interesting page in view: the page the search is on, else the
  // root. A big index has over a hundred leaves, so the root sits far to the
  // right of where the scroll area starts.
  const scroller = useRef<HTMLDivElement>(null);
  const focusPage = path && step >= 0 ? path.pages[Math.min(step, path.pages.length - 1)] : layout?.nodes[0]?.page;
  const focus = focusPage === undefined ? undefined : pos.get(focusPage);
  useEffect(() => {
    const el = scroller.current;
    if (!el || !focus) return;
    el.scrollTo({ left: focus.x * scale - el.clientWidth / 2, top: focus.y * scale - el.clientHeight / 3, behavior: "smooth" });
  }, [focus?.x, focus?.y, scale]);   // only when the position changes, not on every render
  const isDemo = index === DEMO_INDEX;

  return (
    <section className="panel" aria-label="B+ tree">
      <h2>B+ tree</h2>
      <p className="hint">
        Every index is a B+ tree of 4 KB pages: internal pages (orange) route a search, leaf pages (blue) hold the keys
        and link to the next leaf. Pages outlined in yellow just changed.
      </p>
      <div className="row">
        <label htmlFor="index">Index</label>
        <select id="index" value={index} onChange={(e) => setIndex(e.target.value)}>
          {indexes.length === 0 && <option value={index}>{index}</option>}
          {indexes.map((i) => <option key={i.name} value={i.name}>{i.label}</option>)}
        </select>
        <button onClick={() => void load()}>Refresh</button>
        <span className="spacer" />
        {!isDemo && <button onClick={() => void makeDemo()} disabled={busy}>Make a demo index to grow</button>}
        {isDemo && (
          <>
            <button onClick={() => void insertKeys(20)} disabled={busy}>Insert 20 keys</button>
            <button onClick={() => void insertKeys(200)} disabled={busy}>Insert 200 keys</button>
          </>
        )}
      </div>
      <div className="row" style={{ marginTop: 8 }}>
        <label htmlFor="key">Search for</label>
        <input id="key" value={searchKey} onChange={(e) => setSearchKey(e.target.value)} style={{ width: 140 }}
          onKeyDown={(e) => e.key === "Enter" && void search()} />
        <button onClick={() => void search()}>Search</button>
        <label htmlFor="speed">Step</label>
        <input id="speed" type="range" min={150} max={1500} step={50} value={speedMs}
          onChange={(e) => setSpeedMs(Number(e.target.value))} aria-valuetext={`${speedMs} ms per page`} />
        <span className="muted">{speedMs} ms per page</span>
        <span className="spacer" />
        <label htmlFor="zoom">Zoom</label>
        <input id="zoom" type="range" min={0.3} max={1.2} step={0.05} value={scale}
          onChange={(e) => setScale(Number(e.target.value))} />
      </div>

      {error && <p className="error" role="alert">{error}</p>}
      {snap && (
        <p className="hint" style={{ marginTop: 10 }}>
          {snap.columns} · height {snap.height} · up to {snap.leaf_max} keys per leaf, {snap.internal_max} per internal page
          {snap.truncated && ` · showing the first ${snap.nodes.length} pages, breadth-first`}
        </p>
      )}
      {path && (
        <p className="hint" aria-live="polite">
          Search for {path.key}: {path.pages.length} page{path.pages.length === 1 ? "" : "s"} read
          ({path.pages.join(" → ")}),{" "}
          {step >= path.pages.length - 1 ? (path.found ? "found in the leaf." : "not in the tree.") : "descending…"}
        </p>
      )}

      {layout && layout.nodes.length > 0 ? (
        <div className="tree-scroll" ref={scroller}>
          <svg width={layout.width * scale} height={layout.height * scale} role="img"
            aria-label={`B+ tree of ${snap?.index}, ${layout.nodes.length} pages shown`}>
            <g transform={`scale(${scale})`}>
              {layout.links.map((l) => {
                const a = pos.get(l.from)!;
                const b = pos.get(l.to)!;
                const on = visited.has(l.from) && visited.has(l.to);
                return (
                  <path key={`${l.from}-${l.to}`} className={`tree-edge ${on ? "on-path" : ""}`}
                    d={`M${a.x},${a.y + NODE_H} C${a.x},${a.y + NODE_H + 28} ${b.x},${b.y - 28} ${b.x},${b.y}`} />
                );
              })}
              {layout.leafLinks.map((l) => {
                const a = pos.get(l.from)!;
                const b = pos.get(l.to)!;
                return (
                  <line key={`n${l.from}`} className="tree-leaf-link" x1={a.x + NODE_W / 2} y1={a.y + NODE_H / 2}
                    x2={b.x - NODE_W / 2} y2={b.y + NODE_H / 2} />
                );
              })}
              {layout.nodes.map((n) => (
                <g key={n.page}
                  className={`tree-node ${n.kind} ${visited.has(n.page) ? "on-path" : ""} ${changed.has(n.page) ? "changed" : ""}`}
                  transform={`translate(${n.x - NODE_W / 2},${n.y})`}>
                  <title>{`page ${n.page} (${n.kind}), ${n.keys.length} keys: ${n.keys.slice(0, 20).join(", ")}${n.keys.length > 20 ? ", …" : ""}`}</title>
                  <rect width={NODE_W} height={NODE_H} rx={4} />
                  <text x={6} y={15}>{summarizeKeys(n.keys, 2)}</text>
                  <text className="sub" x={6} y={31}>
                    p{n.page} · {n.keys.length} key{n.keys.length === 1 ? "" : "s"}
                    {n.hiddenChildren > 0 ? ` · +${n.hiddenChildren} not shown` : ""}
                  </text>
                </g>
              ))}
            </g>
          </svg>
        </div>
      ) : (
        snap && <p className="muted">This index is empty.{isDemo && " Insert some keys."}</p>
      )}
    </section>
  );
}
