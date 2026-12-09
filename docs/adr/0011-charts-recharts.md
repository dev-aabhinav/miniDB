# 0011: Charts with Recharts

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M8)

## Context
Line charts for ops/sec, p50/p99 latency and hit rate over time; a bar chart for LRU vs LRU-2.
Updated a few times per second.

## Decision
Recharts (React components over D3 scales).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Chart.js | Canvas-based and fast, but imperative; needs a wrapper to fit React's data flow. |
| ECharts | Very powerful, large bundle; most features unused. |
| Raw D3 | Maximum control, much more code for standard line and bar charts. |

## Consequences and trade-offs
- Declarative charts as React components; simple to read.
- SVG charts slow down with thousands of points, so we keep a sliding window (e.g. last 120 samples).

## How I would explain this in an interview
Recharts lets me write charts as React components fed by state, which fits the rest of the app.
I keep only a sliding window of points so SVG rendering stays cheap at several updates a second.

## Outcome (M8)
Recharts 3.11 (2.x is no longer maintained upstream; 3.x supports React 18). Charts: load-test throughput and
latency (separate charts, one axis each), pool hit rate, LRU vs LRU-2 from saved results. Colours are the first
three slots of a palette validated for colour-blind separation in both themes; every chart has a legend or a
single series, and the load test has a table view.
