#!/usr/bin/env bash







set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PORT="${PIO_PORT:-/dev/ttyACM0}"
HOST="${VULPDEX_OTA_HOST:-${JUKESLOT_OTA_HOST:-}}"

[[ -n "$HOST" ]] || {
  printf 'ota.sh: set VULPDEX_OTA_HOST to the device IP\n' >&2
  exit 1
}




KEEPALIVE_SECONDS="${VULPDEX_OTA_KEEPALIVE_SECONDS:-300}"
KEEPALIVE="vulpdex-ota-keepalive-$$"
cleanup() {
  podman rm -f "$KEEPALIVE" >/dev/null 2>&1 || true
}
trap cleanup EXIT

podman run --rm --name "$KEEPALIVE" \
  --userns=keep-id \
  --security-opt label=disable \
  --device "$PORT" \
  -v "$ROOT/device/tools/serial_keepalive.py:/keepalive.py:ro" \
  localhost/jukeslot-tools:latest \
  /tmp/esphome-venv/bin/python /keepalive.py "$PORT" "$KEEPALIVE_SECONDS" \
  >/dev/null 2>&1 &


sleep 12







VULPDEX_OTA_HOST="$HOST" "$ROOT/device/tools/pio.sh" run -e ota

PASSWORD="$(awk -F'"' '/^[[:space:]]*#define[[:space:]]+OTA_PASSWORD[[:space:]]+/ {print $2; exit}' "$ROOT/device/secrets.h")"
[[ -n "$PASSWORD" ]] || {
  printf 'ota.sh: OTA_PASSWORD not found in device/secrets.h\n' >&2
  exit 1
}

python3 "$ROOT/device/tools/espota_long.py" \
  -i "$HOST" \
  -p 3232 \
  -P "${VULPDEX_OTA_HOST_PORT:-54322}" \
  -a "$PASSWORD" \
  -f "$ROOT/device/.pio/build/ota/firmware.bin" "$@"
