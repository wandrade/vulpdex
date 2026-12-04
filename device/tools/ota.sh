#!/usr/bin/env bash
# OTA wrapper: keeps the USB CDC link alive, then runs the PlatformIO `ota`
# environment through tools/pio.sh. The keepalive prevents the host from
# autosuspending the CDC interface and resetting the C3 during the transfer.
#
# Usage:
#   JUKESLOT_OTA_HOST=<device-ip> tools/ota.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PORT="${PIO_PORT:-/dev/ttyACM0}"
HOST="${JUKESLOT_OTA_HOST:-}"

[[ -n "$HOST" ]] || {
  printf 'ota.sh: set JUKESLOT_OTA_HOST to the device IP\n' >&2
  exit 1
}

KEEPALIVE="jukeslot-ota-keepalive-$$"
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
  /tmp/esphome-venv/bin/python /keepalive.py "$PORT" 300 \
  >/dev/null 2>&1 &

# Opening the keepalive port can reset the board; let it boot and rejoin WiFi.
sleep 12

JUKESLOT_OTA_HOST="$HOST" "$ROOT/device/tools/pio.sh" run -e ota -t upload "$@"
