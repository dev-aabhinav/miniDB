# web/

The miniDB dashboard (M8): React 18 + TypeScript, built with Vite (ADR 0009). The B+ tree is laid out
with d3-hierarchy and drawn as SVG (ADR 0010); charts use Recharts (ADR 0011). It talks to
`minidb_server` over the HTTP API ([docs/API.md](../docs/API.md)) and its Server-Sent Events stream.

| Tab | What it shows |
|---|---|
| Query console | Run SQL on your own session; rows, plans (`EXPLAIN [ANALYZE]`), errors with a caret; shared and own tables |
| B+ tree | An index's pages; a lookup animated page by page; a demo index of your own that splits as you insert |
| Buffer pool & log | Every frame by page kind, dirty and pinned; evictions flash; hit rate over the last minute; the log tail, durable or not |
| Crash lab | Start a real `kill -9` + recovery run and watch it |
| Performance | A 5 s load test in the server's engine (throughput, p50 / p99 per 250 ms); saved benchmark results with links to their raw output |

A live event feed (splits, evictions, commits, deadlocks...) sits beside every tab.

## Run it locally

```bash
cmake -B build -G Ninja && cmake --build build      # from the repository root
./build/minidb_server --data data --port 8080       # first start creates the demo tables (~6 s)
cd web && npm ci && npm run dev                      # http://localhost:5173, /api proxied to :8080
```

## Test it

```bash
npm test          # unit tests (Vitest): rates, tree layout, formatting
npm run build     # type-check + production build into dist/
npm run e2e       # Playwright: starts a fresh minidb_server (../build) and Vite, drives every tab
```

## Deploy

`npm run build` produces static files in `dist/`. Set `VITE_API_URL` to the API's address at build time
(for example `https://api.example.com`), and start the server with `--origin <the dashboard's URL>` so CORS
allows it. Hosting is decided in M10 (ADR 0013).

| File | What it is |
|---|---|
| `src/lib/api.ts` | Typed client for every endpoint; visitor token in sessionStorage, new session on 401 |
| `src/lib/live.ts` | The one EventSource; latest counters, 60 s history, recent events; rates |
| `src/lib/treeLayout.ts` | Tree positions with d3-hierarchy |
| `src/lib/benchResults.ts` | Saved benchmark numbers, each with its results file |
| `src/lib/format.ts` | Number formatting |
| `src/App.tsx`, `src/components/` | Shell, header numbers, event feed |
| `src/tabs/` | One file per tab |
| `e2e/dashboard.spec.ts`, `playwright.config.ts` | End-to-end tests |
