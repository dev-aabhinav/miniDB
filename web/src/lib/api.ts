// The dashboard's client for the miniDB HTTP API (docs/API.md).
//
// Every function returns typed data or throws ApiError. The visitor token is
// kept in sessionStorage: one token per browser tab, gone when the tab
// closes, and the server forgets it after 30 idle minutes anyway. When the
// server answers 401 (token unknown: it expired or the server restarted), we
// create a new session once and retry, and tell the UI the visitor's own
// tables are gone (onNewSession).

export const API_BASE: string = (import.meta.env.VITE_API_URL ?? "").replace(/\/$/, "");

export class ApiError extends Error {
  constructor(
    public status: number,
    message: string,
  ) {
    super(message);
  }
}

// ---- Response types (field names exactly as the server sends them) ----

export type SqlValue = number | string | null;

export interface QueryResult {
  ok: boolean;
  error?: { message: string; line?: number; column?: number };
  message: string;
  columns: string[];
  rows: SqlValue[][];
  truncated: boolean;
  plan: string;
  affected: number;
  elapsed_ms: number;
  in_transaction: boolean;
}

export interface SessionInfo {
  token: string;
  limits: {
    max_tables: number;
    max_rows_per_table: number;
    max_result_rows: number;
    statement_timeout_ms: number;
    requests_per_second: number;
    idle_timeout_s: number;
  };
}

export interface TableInfo {
  name: string;
  shared: boolean;
  rows: number;
  columns: { name: string; type: string; nullable: boolean }[];
  indexes: { name: string; columns: string; unique: boolean }[];
}

export interface TreeNode {
  page: number;
  level: number;
  kind: "leaf" | "internal";
  keys: string[];
  children?: number[];
  next?: number;
}

export interface TreeSnapshot {
  index: string;
  columns: string;
  key_size: number;
  leaf_max: number;
  internal_max: number;
  nodes: TreeNode[];
  truncated: boolean;
  height: number;
}

export interface SearchPath {
  index: string;
  key: string;
  pages: number[];
  leaf_index: number;
  found: boolean;
}

// [frame, page, pin_count, dirty, kind]
export type Frame = [number, number, number, boolean, string];

export interface BufferPool {
  frames_total: number;
  hits: number;
  misses: number;
  evictions: number;
  frames: Frame[];
}

export interface WalRecord {
  lsn: number;
  type: string;
  txn: number;
  size: number;
  durable: boolean;
  text: string;
}

export interface WalTail {
  durable_end: number;
  records: WalRecord[];
}

export interface Metrics {
  uptime_s: number;
  pool: {
    frames: number;
    hits: number;
    misses: number;
    evictions: number;
    pages_written: number;
    wal_forced_flushes: number;
  };
  log: { records: number; bytes: number; fsyncs: number; durable_end: number };
  locks: { waits: number; deadlocks: number; waiting_now: number };
  events: Record<string, number>;
  visitors: number;
  event_streams: number;
}

// [seq, time_ms, type, a, b, detail]
export type EngineEvent = [number, number, string, number, number, string];

export interface Tick {
  batch: { seq: number; missed: number; events: EngineEvent[] };
  metrics: Metrics;
}

export type CrashPhase = "idle" | "starting" | "running" | "recovering" | "done" | "failed";

export interface CrashLabStatus {
  run: number;
  phase: CrashPhase;
  committed_before_kill: number;
  ran_ms: number;
  recovery_ms: number;
  losers: number;
  undo_logical: number;
  undo_physical: number;
  torn_tail: boolean;
  total: number;
  verified: boolean;
  runs_verified: number;
  runs_failed: number;
  log: string[];
}

export type LoadPhase = "idle" | "running" | "done" | "failed";
export type Workload = "read" | "mixed";

// [t_ms, ops_per_s, p50_us, p99_us, reads, writes]
export type LoadWindow = [number, number, number, number, number, number];

export interface LoadTestStatus {
  run: number;
  phase: LoadPhase;
  workload: Workload | "";
  threads: number;
  duration_ms: number;
  series: LoadWindow[];
  ops: number;
  writes: number;
  errors: number;
  ops_per_s: number;
  p50_us: number;
  p99_us: number;
  max_us: number;
  pool_hits: number;
  pool_misses: number;
  error: string;
}

// ---- Session handling ----

const TOKEN_KEY = "minidb.token";
let onNewSession: ((info: SessionInfo) => void) | null = null;

export function setOnNewSession(cb: (info: SessionInfo) => void): void {
  onNewSession = cb;
}

function storedToken(): string | null {
  try {
    return sessionStorage.getItem(TOKEN_KEY);
  } catch {
    return null; // storage disabled: a new session per page load
  }
}

async function parseError(res: Response): Promise<ApiError> {
  let message = `${res.status} ${res.statusText}`;
  try {
    const body = (await res.json()) as { error?: string };
    if (body.error) message = body.error;
  } catch {
    // not JSON: keep the status line
  }
  return new ApiError(res.status, message);
}

export async function createSession(): Promise<SessionInfo> {
  const res = await fetch(`${API_BASE}/api/session`, { method: "POST" });
  if (!res.ok) throw await parseError(res);
  const info = (await res.json()) as SessionInfo;
  try {
    sessionStorage.setItem(TOKEN_KEY, info.token);
  } catch {
    // ignore
  }
  onNewSession?.(info);
  return info;
}

let pendingSession: Promise<SessionInfo> | null = null;

// One session creation at a time, however many requests need a token at once.
async function token(): Promise<string> {
  const t = storedToken();
  if (t) return t;
  pendingSession ??= createSession().finally(() => {
    pendingSession = null;
  });
  return (await pendingSession).token;
}

// A request. `auth`: send the visitor token, and on 401 start a new session
// and retry once.
async function call<T>(path: string, init: RequestInit = {}, auth = false): Promise<T> {
  const send = async (): Promise<Response> => {
    const headers = new Headers(init.headers);
    if (auth) headers.set("X-Visitor-Token", await token());
    return fetch(`${API_BASE}${path}`, { ...init, headers });
  };
  let res = await send();
  if (res.status === 401 && auth) {
    try {
      sessionStorage.removeItem(TOKEN_KEY);
    } catch {
      // ignore
    }
    res = await send();
  }
  if (!res.ok) throw await parseError(res);
  return (await res.json()) as T;
}

// ---- Endpoints ----

export const api = {
  health: () => call<{ status: string; visitors: number }>("/api/health"),
  query: (sql: string) =>
    call<QueryResult>("/api/query", { method: "POST", body: sql, headers: { "Content-Type": "text/plain" } }, true),
  tables: () => call<{ tables: TableInfo[] }>("/api/tables", {}, true),
  tree: (index: string, maxNodes = 200) =>
    call<TreeSnapshot>(`/api/tree?index=${encodeURIComponent(index)}&max_nodes=${maxNodes}`, {}, true),
  treePath: (index: string, key: string) =>
    call<SearchPath>(`/api/tree/path?index=${encodeURIComponent(index)}&key=${encodeURIComponent(key)}`, {}, true),
  bufferPool: () => call<BufferPool>("/api/bufferpool"),
  wal: (limit = 30) => call<WalTail>(`/api/wal?limit=${limit}`),
  metrics: () => call<Metrics>("/api/metrics"),
  crashLab: () => call<CrashLabStatus>("/api/crashlab"),
  startCrashLab: () => call<{ run: number }>("/api/crashlab/run", { method: "POST" }, true),
  loadTest: () => call<LoadTestStatus>("/api/loadtest"),
  startLoadTest: (workload: Workload) =>
    call<{ run: number }>(`/api/loadtest?workload=${workload}`, { method: "POST" }, true),
};

export const eventsUrl = (): string => `${API_BASE}/api/events`;
