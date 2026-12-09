# Deployment

miniDB runs as two pieces (ADR 0038):

```mermaid
flowchart LR
    B["browser"] -->|"HTTPS: static files"| V["Vercel (Hobby): the dashboard"]
    B -->|"HTTPS: /api, live events"| C["Caddy (port 443)"]
    subgraph VM["Oracle Cloud Always Free VM (Ubuntu 24.04, Arm)"]
        C -->|"HTTP, private network"| S["minidb_server container"]
        S --> D[("volume minidb-data: minidb.db / .wal / .master")]
    end
    GH["GitHub Actions"] -->|"push image"| R["ghcr.io/dev-aabhinav/minidb"]
    GH -->|"ssh: deploy.sh <image>"| VM
    R -->|"docker pull"| VM
```

- **The API** runs on an Oracle Cloud Always Free VM: the server container behind Caddy, which obtains and renews
  the HTTPS certificate. Every push to `main` that passes CI builds a new image and deploys it.
- **The dashboard** is a static site on Vercel's free Hobby plan (personal, non-commercial use), rebuilt by Vercel on
  every push.

## Cost (checked 2026-12-09 on the providers' official pages)
| Item | Price | Source |
|---|---|---|
| Oracle Always Free: Arm (Ampere A1) VM, up to 2 OCPUs and 12 GB memory in total (1,500 OCPU-hours and 9,000 GB-hours a month) | $0 | Oracle "Always Free Resources" documentation |
| 200 GB of block volume storage; 10 TB a month of outbound data | $0 | same |
| Vercel Hobby | $0 (non-commercial personal use only) | Vercel docs (Hobby plan, fair use) |
| GitHub Actions and GitHub Container Registry for a public repository | $0 | GitHub's published policy for public repositories (not re-checked on 2026-12-09) |

**Expected cost: $0.** miniDB uses about 22 MB of memory and 400 MB of disk at its peak (measured), far inside the free
limits. Oracle charges nothing for Always Free resources even after an account is upgraded, and charges only for use
above the limits.

**Risk: idle reclamation.** Oracle's page says idle Always Free instances may be reclaimed. It counts an instance as
idle if, during a 7-day period, its CPU (95th percentile), network and (for Arm) memory use all stay under 20%. A quiet
demo can meet that. Nothing irreplaceable lives on the VM: the shared tables are recreated deterministically on the
first start, and visitors' tables are temporary by design. If the VM is reclaimed, follow steps 2 to 8 again (about
20 minutes). Upgrading the account to Pay As You Go is the owner's decision (see the RUNBOOK); this guide does not rely
on it.

## First deployment

### 1. Oracle Cloud account
Sign up at cloud.oracle.com. Choose the **home region** carefully: Oracle's page says Always Free resources are free
only in the tenancy's home region, which is chosen at sign-up.

### 2. The VM
Compute -> Instances -> Create instance:
- **Image:** Canonical Ubuntu 24.04. **Shape:** VM.Standard.A1.Flex (Ampere, "Always Free eligible"), 1 OCPU and 6 GB
  memory is plenty (miniDB uses ~22 MB).
- **Networking:** a public subnet, **assign a public IPv4 address**.
- **SSH key:** paste your public key (or download the generated one).
- Create it, then note its **public IP address**.

If creation fails with "out of host capacity", Arm capacity in that availability domain is exhausted: retry later or
choose another availability domain of the same region.

### 3. Open ports 80 and 443 in Oracle's network
Networking -> Virtual cloud networks -> your VCN -> the subnet's **security list** -> Add ingress rules:
- source `0.0.0.0/0`, TCP, destination port `80`
- source `0.0.0.0/0`, TCP, destination port `443`

(This is the cloud's firewall. The VM has its own, which `setup-vm.sh` opens.)

### 4. A domain name for the API
Caddy needs a name that points at the VM's IP to obtain a certificate. Either:
- your own domain: an `A` record, e.g. `api.example.com -> <public IP>`; or
- a free wildcard DNS name such as `<ip-with-dashes>.sslip.io` (e.g. `129-146-12-34.sslip.io`). Certificates for
  shared services like this can hit Let's Encrypt's rate limits; if Caddy's log shows a rate-limit error, use your own
  domain or a free dynamic-DNS name.

### 5. Prepare the VM
```bash
ssh ubuntu@<public IP>
curl -fsSL https://raw.githubusercontent.com/dev-aabhinav/miniDB/main/deploy/setup-vm.sh | sudo bash
```
Then edit `/opt/minidb/.env`: `MINIDB_DOMAIN` (step 4) and `MINIDB_ALLOWED_ORIGIN` (the dashboard's URL, step 7;
put a placeholder for now and fix it after step 7). Log out and in again (for the `docker` group).

### 6. Make the image public, start the stack
The first run of the **deploy** workflow (after a push to `main`) creates the package `ghcr.io/dev-aabhinav/minidb`.
GitHub creates new packages as private: on GitHub, Packages -> minidb -> Package settings -> Change visibility ->
Public (the repository is public anyway). Then on the VM:
```bash
cd /opt/minidb && docker compose up -d && docker compose logs -f
```
The first start creates the demo tables (about 6-7 s on the build machine). Check: `curl https://<domain>/api/health`.

### 7. The dashboard on Vercel
On vercel.com: Add New -> Project -> import `dev-aabhinav/miniDB`:
- **Root Directory:** `web` (the build settings come from `web/vercel.json`);
- **Environment variable:** `VITE_API_URL = https://<domain>` (no trailing slash);
- Deploy, and note the URL (e.g. `https://minidb-xyz.vercel.app`).

Put that URL in `MINIDB_ALLOWED_ORIGIN` on the VM and restart: `cd /opt/minidb && docker compose up -d`.

### 8. Automatic deploys
Create a key pair used only for deploys, and allow it on the VM:
```bash
ssh-keygen -t ed25519 -N "" -f minidb_deploy -C minidb-deploy
ssh-copy-id -i minidb_deploy.pub ubuntu@<public IP>
ssh-keyscan <public IP>          # compare the fingerprint with the VM's console, then copy the lines
```
On GitHub: Settings -> Secrets and variables -> Actions -> New repository secret, for each of:
`DEPLOY_HOST` (the IP), `DEPLOY_USER` (`ubuntu`), `DEPLOY_SSH_KEY` (the content of `minidb_deploy`),
`DEPLOY_KNOWN_HOSTS` (the `ssh-keyscan` lines), `DEPLOY_URL` (`https://<domain>`).

From then on, every push to `main` that passes CI is built, smoke-tested, pushed and deployed; a deploy whose new server
does not become healthy within 2 minutes is rolled back automatically (`deploy.sh`).

## What was tested before the first real deployment
On the build machine (2026-12-09): the image builds, runs as a non-root user, passes its health check, creates the
demo tables in 7 s, runs a crash-lab verification inside the container, shuts down cleanly on `docker stop`, recovers
after `docker kill` (SIGKILL) during a load test. The full stack with Caddy (domain `localhost`, Caddy's local
certificate authority): HTTPS over HTTP/2, HTTP redirected to HTTPS, HSTS and CORS headers, live events arriving every
250 ms through the proxy, the per-address session limit seeing the real client address, and the production build of the
dashboard working against it in Chromium (query, crash lab). `deploy.sh` switching images and rolling back a broken
one (exit status 1), `backup.sh` and `restore.sh`. The workflow files pass `actionlint`. On GitHub, the deploy workflow's first run (after CI on commit 9607239) built the
image, passed the smoke test and pushed `ghcr.io/dev-aabhinav/minidb` for amd64 and arm64; its SSH step skipped because
no VM is configured yet. **Not tested here:** the Oracle
VM itself, a public certificate from Let's Encrypt, Vercel, and the deploy workflow's SSH step (they need the accounts).
