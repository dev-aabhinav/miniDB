# 0038: One container behind Caddy on a VM; images from CI, deployed over SSH with rollback

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M10 (replaces the supervisor plan of ADR 0015, already superseded by ADR 0033)

## Context
The API runs on an Oracle Cloud VM (ADR 0012) that we manage ourselves. It needs HTTPS, survives reboots and upgrades
with its data intact, takes new versions automatically after CI passes, and must not stay broken if a new version fails
to start. The VM is Arm; GitHub's runners are x86.

## Decision
- **Image:** `deploy/Dockerfile`, two stages (compile; then only the two binaries on Ubuntu), non-root user, data on a
  volume (`/data`), a health check calling `/api/health`. Built for amd64 and arm64 with Buildx and QEMU.
- **Stack:** `deploy/compose.yaml`: the server (not published on the host) and **Caddy** on 80/443. Caddy obtains and
  renews the certificate by itself and flushes Server-Sent Events immediately. The server trusts the last
  `X-Forwarded-For` entry (ADR 0034).
- **Pipeline:** the `deploy` workflow runs after CI succeeds on `main`. It builds, starts the amd64 image and runs a real
  query (smoke test), pushes both architectures to `ghcr.io` tagged with the commit, then runs `deploy.sh <image>` on the
  VM over SSH with a pinned host key. `deploy.sh` waits for the health check and goes back to the previous image if the
  new one is not healthy within 2 minutes.
- **Backups:** `backup.sh` stops the server for a few seconds (its closing checkpoint leaves a consistent, truncated
  state) and archives the volume; `restore.sh` keeps the current state aside before replacing it.

## Alternatives considered
| Option | Why rejected |
|---|---|
| nginx + certbot | Two tools, a renewal timer, and SSE needs `proxy_buffering off`; Caddy does HTTPS and renewal by itself. |
| The server terminating TLS itself (cpp-httplib with OpenSSL) | Certificates and renewal in our C++ code; a crash would also take down TLS. |
| Building on the VM (`git pull && cmake`) | A compiler on the production machine, slow Arm builds, and the deployed binary would not be the one CI tested. |
| A pull-based updater on the VM (Watchtower) | No health-checked rollback, and deploys would not show up in GitHub's history. |
| Kubernetes (k3s) | Far more machinery than one container needs. |

## Consequences and trade-offs
- The image CI smoke-tested is, byte for byte, the image the VM runs (same tag).
- The deploy needs SSH access from GitHub to the VM: a dedicated key, stored as a secret, and a pinned host key (no
  trust on first use).
- A deploy restarts the server: a few seconds of downtime, and visitors' sessions and tables are lost (they are
  temporary by design). Zero-downtime deploys would need two servers sharing nothing: not worth it for a demo.
- New GHCR packages are private by default: the owner makes the package public once (documented).
- Only the arm64 image's *build* is verified in CI; the smoke test runs the amd64 image.

## How I would explain this in an interview
CI builds one image per commit for both architectures, starts it and runs a real query, and only then pushes it; the VM
switches to exactly that image over SSH and waits for its health check, rolling back automatically if it fails. Caddy
handles HTTPS and certificate renewal, so the C++ server only speaks plain HTTP on a private network.
