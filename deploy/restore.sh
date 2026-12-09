#!/usr/bin/env bash
# Restore the miniDB volume from a backup made by backup.sh (M10). Run on the
# VM. REPLACES the current database (it is moved aside first, not deleted):
#
#   /opt/minidb/restore.sh backups/minidb-20261209T224848Z.tgz
set -euo pipefail
cd "$(dirname "$0")"
ARCHIVE=${1:?usage: restore.sh <backups/minidb-....tgz>}
[ -f "$ARCHIVE" ] || { echo "no such file: $ARCHIVE" >&2; exit 1; }
IMAGE=$(grep '^MINIDB_IMAGE=' .env | cut -d= -f2-)
STAMP=$(date -u +%Y%m%dT%H%M%SZ)

docker compose stop minidb
# Keep the current state, in case the backup turns out to be the wrong one.
docker run --rm --entrypoint tar --user "$(id -u):$(id -g)" -v minidb_minidb-data:/data:ro \
    -v "$PWD/backups:/backup" "$IMAGE" czf "/backup/before-restore-$STAMP.tgz" -C /data .
# Empty the volume, unpack the archive, give the files back to the server's user.
docker run --rm --entrypoint sh --user 0 -v minidb_minidb-data:/data -v "$PWD/backups:/backup:ro" "$IMAGE" \
    -c "rm -rf /data/* && tar xzf /backup/$(basename "$ARCHIVE") -C /data && chown -R minidb:minidb /data"
docker compose start minidb
echo "restore: done (previous state saved as backups/before-restore-$STAMP.tgz)"
