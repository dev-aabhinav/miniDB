# 0012: Backend hosting (engine + API container with a persistent volume)

- **Status:** Accepted in M10 (Oracle Cloud Always Free, chosen by the owner after the prices below were checked)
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

## Decision (M10, owner's choice on 2026-12-09)
**Oracle Cloud Always Free**: one Arm (Ampere A1) VM running Ubuntu 24.04, with the server container behind Caddy
(ADR 0038). Prices were re-checked on the providers' official pages on 2026-12-09, from the build environment:

| Option | Official facts (2026-12-09) |
|---|---|
| Oracle Always Free (chosen) | Arm A1: 1,500 OCPU-hours and 9,000 GB-hours a month (= 2 OCPUs, 12 GB); 200 GB block storage; 10 TB/month outbound; free for the life of the account, also after an upgrade; idle instances (7 days under 20% CPU p95, network and, for Arm, memory) may be reclaimed |
| Fly.io (was proposed) | Free plan: $0/month including $5 of usage, credit card required, pay-as-you-go above $5 with no cap; shared-cpu-1x 256 MB $2.19/month; volumes $0.15/GB/month |
| Railway | Free: $0, $5/month usage credits, no card, services sleep and wake on request, 0.5 GB RAM, 0.5 GB volume |
| Render | Free web services: 512 MB, no persistent disk; disks $0.25/GB/month on paid instances from $7/month |

Measured needs: ~22 MB of memory, ~400 MB of disk at the first start's peak, an always-on process.

## Alternatives considered
| Option | Why rejected (or kept as fallback) |
|---|---|
| Render | Free web services sleep after idle and have no persistent disk; disks are on paid plans only. Sleeping also breaks the live dashboard. |
| Railway | Volumes supported, but the free allowance is very small (about $1/month of usage per third-party reports); comparable cost to Fly.io once paid. |
| AWS EC2 / Lightsail | Full control and a real VM; more setup (security groups, TLS, process manager) and free tier is time-limited. |
| DigitalOcean droplet | Simple VM with a fixed monthly price; we would manage TLS, updates and Docker ourselves. Strong fallback if Fly.io pricing is unsuitable. |
| Oracle Cloud Always Free VM | Genuinely free ARM VM, but account approval is unreliable and ARM needs a multi-arch image. Possible zero-cost fallback. |

## Consequences and trade-offs
- $0 expected, with no card-backed automatic billing like Fly.io's; but we run the VM ourselves (Docker, firewall,
  updates), scripted in `deploy/setup-vm.sh`.
- One VM, one disk: no replication. Acceptable: the shared data is regenerated deterministically on first start.
- Idle reclamation is a real risk for a lightly used demo: rebuilding is documented (DEPLOYMENT.md, RUNBOOK.md).
- The image must be built for arm64 too (Docker Buildx with QEMU in the deploy workflow).

## How I would explain this in an interview
The database needs a disk that survives restarts and a process that stays up for live streams, which rules out
serverless and free tiers that sleep or lack disks. I compared the official prices, measured what miniDB needs (22 MB
of memory), and we chose a free VM over a container host that needed a credit card with uncapped billing. The price of
a free VM is running it ourselves, and the risk that an idle free VM is reclaimed, so the rebuild is scripted.
