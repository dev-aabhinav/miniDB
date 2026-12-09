# deploy/

Running miniDB on a server (M10). The full guide is [docs/DEPLOYMENT.md](../docs/DEPLOYMENT.md); day-to-day
operations are in [docs/RUNBOOK.md](../docs/RUNBOOK.md).

| File | What it is |
|---|---|
| `Dockerfile` | The server image: a build stage (compiler, CMake) and a small runtime stage (two binaries, non-root user, `/data` volume, health check). Built for amd64 and arm64. |
| `compose.yaml` | The stack on the VM: the server and Caddy (HTTPS, reverse proxy, flushes live events). Only 80/443 are public. |
| `Caddyfile` | Caddy's configuration: the domain, the proxy, security headers. |
| `.env.example` | What to fill in on the VM: domain, dashboard origin, image. |
| `setup-vm.sh` | One-time VM setup: Docker, firewall ports, files in `/opt/minidb`. |
| `deploy.sh` | Switch to a new image; waits for the health check, rolls back if it fails. Used by the deploy workflow. |
| `backup.sh` / `restore.sh` | Consistent backup (a few seconds' stop) and restore of the database volume. |

The image is built and pushed by `.github/workflows/deploy.yml`; the dashboard is deployed by Vercel
(`web/vercel.json`).
