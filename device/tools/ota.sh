#!/usr/bin/env bash
# OTA wrapper: keeps the USB CDC link alive, then runs the PlatformIO `ota`
# environment through tools/pio.sh. The keepalive prevents the host from
# autosuspending the CDC interface and resetting the C3 during the transfer.
#
# Usage:
#   VULPDEX_OTA_HOST=<device-ip> tools/ota.sh
# The legacy JUKESLOT_OTA_HOST name is still accepted.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PORT="${PIO_PORT:-/dev/ttyACM0}"
HOST="${VULPDEX_OTA_HOST:-${JUKESLOT_OTA_HOST:-}}"

[[ -n "$HOST" ]] || {
  printf 'ota.sh: set VULPDEX_OTA_HOST to the device IP\n' >&2
  exit 1
}

# The keepalive must outlive the transfer. The default covers the normal LAN;
# a degraded link can take many minutes for the 1.5 MB image, so allow an
# override (for example VULPDEX_OTA_KEEPALIVE_SECONDS=1800).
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

# Opening the keepalive port can reset the board; let it boot and rejoin WiFi.
sleep 12

# Build only, then upload with the long-accept espota. PlatformIO's stock
# espota gives the device 10 s to connect back, but the ESP32 erases the OTA
# partition inside Update.begin() before it opens that connection. On this
# board the erase can exceed 10 s, so the host closes the listener and the
# device sees a refused connection (ArduinoOTA error 2). espota_long.py keeps
# the listener open for 120 s.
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
