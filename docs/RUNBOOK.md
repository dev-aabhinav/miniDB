# Runbook

What to do when operating the deployed miniDB (see [DEPLOYMENT.md](DEPLOYMENT.md) for how it is set up). All commands run
on the VM in `/opt/minidb` unless said otherwise.

## Is it up?
```bash
curl -fsS https://<domain>/api/health          # {"status":"ok","visitors":N}
docker compose ps                               # minidb should be "healthy", caddy "running"
docker compose logs --tail 50 minidb            # startup, recovery and shutdown lines
docker compose logs --tail 50 caddy             # certificates, proxy errors
curl -fsS https://<domain>/api/metrics          # every counter (pool, log, locks, events, visitors)
```
The dashboard's header shows "live" while its event stream is connected.

## The server does not answer
1. `docker compose ps`: is it running? If it restarts in a loop, read `docker compose logs minidb`. A line starting
   `miniDB:` followed by an error is a startup failure (exit 1), e.g. a data directory it cannot open.
2. If the container is up but unhealthy: `docker compose restart minidb`. Restarting is always safe: a stop checkpoints;
   a crash (or `docker kill`) is repaired by recovery on the next start (`miniDB: recovery ... loser(s)` in the log).
3. If the server is healthy inside the VM
   (`docker compose exec minidb curl -fsS http://127.0.0.1:8080/api/health`) but not from outside: read Caddy's log,
   then check the VM firewall (`sudo iptables -L INPUT -n | grep -E 'dpt:(80|443)'`) and the VCN security list
   (DEPLOYMENT step 3).

## Deploy and roll back
- Normal: push to `main`; CI, then the **deploy** workflow (Actions tab) builds, smoke-tests, pushes and deploys.
- By hand: `./deploy.sh ghcr.io/dev-aabhinav/minidb:sha-<12 hex digits>` (image tags are listed under the package
  on GitHub). It waits for the health check and returns to the previous image if the new one is not healthy within
  2 minutes (exit status 1).
- Roll back on purpose: run `./deploy.sh` with an older tag.
- The current image is `MINIDB_IMAGE` in `.env`.

## Backups
```bash
./backup.sh                               # stops the server for a few seconds; archive in backups/
./restore.sh backups/minidb-<stamp>.tgz   # replaces the database; the old state is kept as backups/before-restore-*
```
A daily backup: `crontab -e`, then `17 3 * * * /opt/minidb/backup.sh >> /opt/minidb/backups/backup.log 2>&1`.
Backups live on the VM's own disk. The shared demo data can always be recreated (it is generated deterministically), so
a lost VM loses only visitors' temporary tables.

## Disk
`df -h /` and `docker system df`. The log is truncated at every quiet checkpoint (ADR 0037); a background checkpoint runs
after every 8 MB of log. If the volume grows anyway: `curl -fsS https://<domain>/api/metrics` shows `log.bytes`;
a transaction left open stops truncation until it ends (visitors' are rolled back after 60 s idle), and a restart
(`docker compose restart minidb`) checkpoints and truncates. Old images: `docker image prune -f` (deploys do this).
Dropped tables' pages are never reused (miniDB has no free-space map yet), so the data file grows a little with every
visitor table created and dropped. To shrink it: take a backup if wanted, then `docker compose down`,
`docker volume rm minidb_minidb-data`, `docker compose up -d`. The demo data is recreated on the first start; visitors'
tables are lost, as on any restart.

## Abuse or overload
Limits are built in (ADR 0032, 0034): 10 requests/s per visitor, 10 new sessions per address per minute, 200 visitors,
32 event streams, 2 s statements, 16 KB bodies; one crash-lab run per 10 s and one load test per 30 s. If one address is
abusive anyway, block it in Caddy (a `@blocked remote_ip <addr>` matcher with `abort @blocked` in the `Caddyfile`, then
`docker compose restart caddy`) or in the VCN security list.

## Certificates
Caddy renews them by itself. Its state is in the volume `minidb_caddy-data`: never delete it casually (new certificates
are rate-limited by Let's Encrypt). Errors appear in `docker compose logs caddy`.

## The VM was reclaimed or lost
Oracle may reclaim idle Always Free instances (DEPLOYMENT.md, "Risk"). Create a new VM and repeat DEPLOYMENT steps 2 to
8: the data is recreated on first start. Update `DEPLOY_HOST` / `DEPLOY_KNOWN_HOSTS` and the DNS record. Upgrading the
Oracle account to Pay As You Go is an option the owner may decide on: Oracle's page states Always Free resources stay free
after an upgrade; whether upgraded accounts are exempt from idle reclamation is not stated there.

## Updating the VM
Security updates install automatically (`unattended-upgrades`). Kernel updates need a reboot:
`sudo reboot`; Docker restarts both containers (`restart: unless-stopped`), and the server's stop checkpoints first.

## Changing configuration
Edit `.env` (domain, dashboard origin, image) or the `Caddyfile`, then `docker compose up -d`. Changing the domain
makes Caddy request a new certificate.
