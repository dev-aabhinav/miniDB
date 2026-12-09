# 0009: Frontend is React + TypeScript + Vite

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M8)

## Context
The dashboard has five interactive tabs sharing state (server status, the live event stream, demo
data). It is a static single-page app that talks to the API; there is no server-side rendering need.

## Decision
React 18 with TypeScript, built with Vite, output as static files.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Next.js | Adds server-side rendering, routing conventions and a server runtime we do not need for a client-only dashboard. |
| Plain JavaScript | Fine for one page; five tabs with shared live state become hard to keep correct without components and types. |
| Svelte | Less boilerplate, but React is far more common in job interviews and has the mature chart/D3 ecosystem. |

## Consequences and trade-offs
- TypeScript types mirror the API's JSON shapes, so an API change shows up as a compile error.
- Static output deploys anywhere (ADR 0013).
- React re-renders need care with high-frequency events; we batch SSE updates.

## How I would explain this in an interview
It is a client-only dashboard, so I used React with TypeScript on Vite and skipped the server-side
features of Next.js. Types shared with the API shapes catch contract mismatches at compile time,
and the build is just static files.

## Outcome (M8)
Built in `web/` with React 18.3, TypeScript 5.9 and Vite 7. Tabs load lazily: 157 KB of JavaScript at first
load (52 KB gzipped). Unit tests with Vitest, end-to-end tests with Playwright against a real server, in CI.
