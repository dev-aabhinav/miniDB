#!/usr/bin/env bash
# A consistent backup of the miniDB volume (M10). Run on the VM (e.g. daily
# from cron: 17 3 * * * /opt/minidb/backup.sh).
#
# The server is stopped for a few seconds: its closing checkpoint flushes every
# page and truncates the log, so the copied files form one consistent state.
# (Copying the files of a RUNNING database could catch the data file and the
# log at different moments.) Keeps the newest $KEEP archives.
set -euo pipefail
cd "$(dirname "$0")"
KEEP=${KEEP:-7}
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
docker compose stop minidb
trap 'docker compose start minidb >/dev/null' EXIT   # restart even if tar fails
# tar inside the image (the volume is only reachable through a container), run
# as the host user so the archive belongs to it; the data files are readable by all.
docker run --rm --entrypoint tar --user "$(id -u):$(id -g)" \
    -v minidb_minidb-data:/data:ro -v "$PWD/backups:/backup" \
    "$(grep '^MINIDB_IMAGE=' .env | cut -d= -f2-)" czf "/backup/minidb-$STAMP.tgz" -C /data .
echo "backup: backups/minidb-$STAMP.tgz"
ls -1t backups/minidb-*.tgz | tail -n +$((KEEP + 1)) | xargs -r rm --
