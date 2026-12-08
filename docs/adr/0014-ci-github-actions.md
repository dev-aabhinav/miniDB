# 0014: CI/CD with GitHub Actions

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (deploy steps added in M10)

## Context
The code lives on GitHub. Every push to `main` must build and pass tests in Release, ASan/UBSan and
TSan; later, a green build on `main` deploys.

## Decision
GitHub Actions, `.github/workflows/ci.yml`, a matrix of three build configurations on
`ubuntu-24.04`. Deploy jobs (M10) run only after the test jobs pass.

## Alternatives considered
| Option | Why rejected |
|---|---|
| CircleCI | Capable, but a separate account and config; no advantage for a GitHub-hosted repo. |
| GitLab CI | Would mean mirroring the repo to GitLab. |
| Build and deploy by hand | No guarantee that what is deployed was tested. |

## Consequences and trade-offs
- Free for public repositories on standard runners.
- Shared runners are noisy, so CI never produces benchmark numbers (benchmarks are run by hand and
  saved in `bench/results/` with machine specs).

## How I would explain this in an interview
The repo is on GitHub, so Actions needs no extra service. Each push builds three ways, normal,
memory-sanitized and race-sanitized, and deploys only from a green `main`.
