#!/usr/bin/env bash
# One-time setup of the Oracle Cloud VM (M10). Ubuntu 24.04, Arm (Ampere A1)
# or x86. Run as root on the VM:
#
#   curl -fsSL https://raw.githubusercontent.com/dev-aabhinav/miniDB/main/deploy/setup-vm.sh | sudo bash
#
# What it does, each step safe to repeat:
#   1. installs Docker (Ubuntu's packages) and automatic security updates;
#   2. opens TCP 80 and 443 in the VM's own firewall (Oracle's Ubuntu images
#      reject everything but SSH by default). The cloud's network rules (the
#      VCN security list) must ALSO allow them: see docs/DEPLOYMENT.md;
#   3. puts compose.yaml, the Caddyfile and deploy.sh / backup.sh in /opt/minidb,
#      and an .env to fill in;
#   4. lets the login user run docker (the deploy workflow logs in as it).
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "run as root (sudo)" >&2
    exit 1
fi
REPO_RAW=${REPO_RAW:-https://raw.githubusercontent.com/dev-aabhinav/miniDB/main}
DEPLOY_USER=${DEPLOY_USER:-${SUDO_USER:-ubuntu}}
DIR=/opt/minidb

echo "== 1. packages"
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y docker.io docker-compose-v2 unattended-upgrades iptables-persistent curl
systemctl enable --now docker
dpkg-reconfigure -f noninteractive unattended-upgrades

echo "== 2. firewall: allow 80 and 443"
for port in 80 443; do
    if ! iptables -C INPUT -p tcp --dport "$port" -m conntrack --ctstate NEW -j ACCEPT 2>/dev/null; then
        # Inserted at the top, before the image's final REJECT rule.
        iptables -I INPUT 1 -p tcp --dport "$port" -m conntrack --ctstate NEW -j ACCEPT
    fi
done
netfilter-persistent save

echo "== 3. files in $DIR"
mkdir -p "$DIR/backups"
for f in compose.yaml Caddyfile deploy.sh backup.sh restore.sh .env.example; do
    curl -fsSL "$REPO_RAW/deploy/$f" -o "$DIR/$f"
done
chmod +x "$DIR/deploy.sh" "$DIR/backup.sh" "$DIR/restore.sh"
if [ ! -f "$DIR/.env" ]; then
    cp "$DIR/.env.example" "$DIR/.env"
    echo "   created $DIR/.env: edit MINIDB_DOMAIN and MINIDB_ALLOWED_ORIGIN before starting"
fi
chown -R "$DEPLOY_USER" "$DIR"

echo "== 4. docker for $DEPLOY_USER"
usermod -aG docker "$DEPLOY_USER"

echo
echo "Done. Next: edit $DIR/.env, then (as $DEPLOY_USER, after logging in again):"
echo "  cd $DIR && docker compose up -d && docker compose logs -f"
