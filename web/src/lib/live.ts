// The live feed: one EventSource (Server-Sent Events, ADR 0005) for the whole
// dashboard. Every 250 ms the server sends a `tick` with the engine events
// since the last tick and all counters (docs/API.md). This module keeps:
//   - the latest counters,
//   - a short history of counters (the last 60 s), from which rates are
//     computed (queries/s, hit rate...),
//   - the most recent events, newest last,
// and lets components subscribe. The browser's EventSource reconnects by
// itself after a network error or a server restart.

import { useSyncExternalStore } from "react";
import type { EngineEvent, Metrics, Tick } from "./api";
import { eventsUrl } from "./api";

export interface Sample {
  t: number; // Date.now() when the tick arrived
  m: Metrics;
}

export interface Rates {
  queriesPerS: number;
  commitsPerS: number;
  abortsPerS: number;
  hitRate: number | null; // null: no page accesses in the interval
  evictionsPerS: number;
  logBytesPerS: number;
  fsyncsPerS: number;
}

// Rates between two samples (pure: unit-tested). Counters only grow, except
// after a server restart, when they start again from 0: a negative difference
// means "restarted", and the rate is computed from the new value alone.
export function ratesBetween(a: Sample, b: Sample): Rates {
  const dt = Math.max(0.001, (b.t - a.t) / 1000);
  const d = (x: number, y: number) => (y >= x ? y - x : y);
  const hits = d(a.m.pool.hits, b.m.pool.hits);
  const misses = d(a.m.pool.misses, b.m.pool.misses);
  const ev = (k: string) => d(a.m.events[k] ?? 0, b.m.events[k] ?? 0);
  return {
    queriesPerS: ev("query") / dt,
    commitsPerS: ev("commit") / dt,
    abortsPerS: ev("abort") / dt,
    hitRate: hits + misses > 0 ? hits / (hits + misses) : null,
    evictionsPerS: d(a.m.pool.evictions, b.m.pool.evictions) / dt,
    logBytesPerS: d(a.m.log.bytes, b.m.log.bytes) / dt,
    fsyncsPerS: d(a.m.log.fsyncs, b.m.log.fsyncs) / dt,
  };
}

// The sample about `seconds` before the newest one (or the oldest we have).
export function sampleBefore(history: Sample[], seconds: number): Sample | undefined {
  if (history.length === 0) return undefined;
  const target = history[history.length - 1].t - seconds * 1000;
  for (let i = history.length - 1; i >= 0; --i) {
    if (history[i].t <= target) return history[i];
  }
  return history[0];
}

export interface LiveState {
  connected: boolean;
  metrics: Metrics | null;
  history: Sample[];
  events: EngineEvent[];
  missed: number; // events the server dropped before we read them, in total
}

const HISTORY_MS = 60_000;
const MAX_EVENTS = 300;

let state: LiveState = { connected: false, metrics: null, history: [], events: [], missed: 0 };
const listeners = new Set<() => void>();
const eventListeners = new Set<(events: EngineEvent[]) => void>();
let source: EventSource | null = null;

function emit(next: LiveState) {
  state = next;
  listeners.forEach((l) => l());
}

// Applies one tick to a state (pure: unit-tested).
export function applyTick(s: LiveState, tick: Tick, now: number): LiveState {
  const history = [...s.history, { t: now, m: tick.metrics }].filter((x) => now - x.t <= HISTORY_MS);
  const events = tick.batch.events.length
    ? [...s.events, ...tick.batch.events].slice(-MAX_EVENTS)
    : s.events;
  return { connected: true, metrics: tick.metrics, history, events, missed: s.missed + tick.batch.missed };
}

function connect() {
  if (source) return;
  source = new EventSource(eventsUrl());
  source.addEventListener("tick", (e) => {
    const tick = JSON.parse((e as MessageEvent<string>).data) as Tick;
    emit(applyTick(state, tick, Date.now()));
    if (tick.batch.events.length) eventListeners.forEach((l) => l(tick.batch.events));
  });
  source.onerror = () => {
    // EventSource retries on its own; just show that we are disconnected.
    if (state.connected) emit({ ...state, connected: false });
  };
}

function subscribe(listener: () => void) {
  connect();
  listeners.add(listener);
  return () => listeners.delete(listener);
}

export function useLive(): LiveState {
  return useSyncExternalStore(subscribe, () => state);
}

// Called with each batch of new events (for views that react to specific
// events, like the tree view redrawing after a split). Returns unsubscribe.
export function onEvents(listener: (events: EngineEvent[]) => void): () => void {
  connect();
  eventListeners.add(listener);
  return () => {
    eventListeners.delete(listener);
  };
}
