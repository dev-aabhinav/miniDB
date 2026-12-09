#!/usr/bin/env bash
# Switch the VM to a new miniDB image (M10). Run on the VM, by the deploy
# workflow over SSH or by hand:
#
#   /opt/minidb/deploy.sh ghcr.io/dev-aabhinav/minidb:sha-0123abc
#
# Pulls the image, restarts the server on it (a clean shutdown: the closing
# checkpoint), and waits for the health check. If the new server is not
# healthy within the timeout, it goes back to the previous image and fails.
set -euo pipefail
cd "$(dirname "$0")"
NEW=${1:?usage: deploy.sh <image>}
TIMEOUT=${TIMEOUT:-120}

set_image() { sed -i "s|^MINIDB_IMAGE=.*|MINIDB_IMAGE=$1|" .env; }
healthy() {
    local id
    id=$(docker compose ps -q minidb)
    [ -n "$id" ] && [ "$(docker inspect --format '{{.State.Health.Status}}' "$id")" = healthy ]
}
wait_healthy() {
    for _ in $(seq 1 "$TIMEOUT"); do
        healthy && return 0
        sleep 1
    done
    return 1
}

OLD=$(grep '^MINIDB_IMAGE=' .env | cut -d= -f2-)
echo "deploy: $OLD -> $NEW"
docker pull "$NEW"
set_image "$NEW"
docker compose up -d
if wait_healthy; then
    echo "deploy: healthy on $NEW"
    docker image prune -f >/dev/null
    exit 0
fi
echo "deploy: NOT healthy after ${TIMEOUT}s; rolling back to $OLD" >&2
docker compose logs --tail 50 minidb >&2 || true
set_image "$OLD"
docker compose up -d
wait_healthy && echo "deploy: back on $OLD" >&2
exit 1
