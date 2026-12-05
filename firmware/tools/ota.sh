#!/usr/bin/env bash
# build and flash a firmware image over the air







# stop on any error
set -euo pipefail

# resolve repo root, serial port and device host
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PORT="${PIO_PORT:-/dev/ttyACM0}"
HOST="${VULPDEX_OTA_HOST:-${JUKESLOT_OTA_HOST:-}}"

# require the device address
[[ -n "$HOST" ]] || {
  printf 'ota.sh: set VULPDEX_OTA_HOST to the device IP\n' >&2
  exit 1
}




# start a serial keepalive so the device stays awake during ota
KEEPALIVE_SECONDS="${VULPDEX_OTA_KEEPALIVE_SECONDS:-300}"
KEEPALIVE="vulpdex-ota-keepalive-$$"
# stop the keepalive container on exit
cleanup() {
  podman rm -f "$KEEPALIVE" >/dev/null 2>&1 || true
}
trap cleanup EXIT

# hold the serial port open for the transfer
podman run --rm --name "$KEEPALIVE" \
  --userns=keep-id \
  --security-opt label=disable \
  --device "$PORT" \
  -v "$ROOT/firmware/tools/serial_keepalive.py:/keepalive.py:ro" \
  localhost/jukeslot-tools:latest \
  /tmp/esphome-venv/bin/python /keepalive.py "$PORT" "$KEEPALIVE_SECONDS" \
  >/dev/null 2>&1 &


# give the device time to rejoin the network
sleep 12







# build the ota firmware locally
VULPDEX_OTA_HOST="$HOST" "$ROOT/firmware/tools/pio.sh" run -e ota

# read the ota password from secrets
PASSWORD="$(awk -F'"' '/^[[:space:]]*#define[[:space:]]+OTA_PASSWORD[[:space:]]+/ {print $2; exit}' "$ROOT/firmware/secrets.h")"
[[ -n "$PASSWORD" ]] || {
  printf 'ota.sh: OTA_PASSWORD not found in firmware/secrets.h\n' >&2
  exit 1
}

# upload the firmware image
python3 "$ROOT/firmware/tools/espota_long.py" \
  -i "$HOST" \
  -p 3232 \
  -P "${VULPDEX_OTA_HOST_PORT:-54322}" \
  -a "$PASSWORD" \
  -f "$ROOT/firmware/.pio/build/ota/firmware.bin" "$@"
