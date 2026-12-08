# 0012: Backend hosting (engine + API container with a persistent volume)

- **Status:** Proposed: final choice and cost to be confirmed with the owner before M10
- **Date:** 2026-12-08
- **Milestone:** M0 (deployed in M10)

## Context
The engine + API run as one Docker container that needs: a persistent volume (the database file and
WAL must survive restarts and redeploys), a long-running process (SSE streams, not serverless), the
ability to kill and restart the engine process for the crash demo, and low cost.

Pricing was researched on 2026-12-08 from third-party summaries; the official Fly.io pricing page
could not be loaded from the build environment, and the sources disagree on whether Fly.io has a free
allowance for new accounts. **No paid service will be used until the owner confirms the current
price.**

## Decision (proposed)
Fly.io: one small Machine plus a 1 GB volume, deployed from GitHub Actions with `flyctl`.

## Alternatives considered
| Option | Why rejected (or kept as fallback) |
|---|---|
| Render | Free web services sleep after idle and have no persistent disk; disks are on paid plans only. Sleeping also breaks the live dashboard. |
| Railway | Volumes supported, but the free allowance is very small (about $1/month of usage per third-party reports); comparable cost to Fly.io once paid. |
| AWS EC2 / Lightsail | Full control and a real VM; more setup (security groups, TLS, process manager) and free tier is time-limited. |
| DigitalOcean droplet | Simple VM with a fixed monthly price; we would manage TLS, updates and Docker ourselves. Strong fallback if Fly.io pricing is unsuitable. |
| Oracle Cloud Always Free VM | Genuinely free ARM VM, but account approval is unreliable and ARM needs a multi-arch image. Possible zero-cost fallback. |

## Consequences and trade-offs
- Fly.io volumes are tied to one machine in one region: no automatic replication. Acceptable for a demo;
  documented in SYSTEM_DESIGN.md.
- Volumes bill on provisioned size even when the machine is stopped.

## How I would explain this in an interview
The database needs a disk that survives restarts and a process that stays up for live streams, which
rules out serverless and free tiers that sleep or lack disks. I chose a small container host with a
persistent volume and checked the price before committing; a plain VM was the fallback.
