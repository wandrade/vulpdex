#!/usr/bin/env bash
# Run PlatformIO in the tool container, with the USB serial device and a
# persistent PlatformIO cache on the host.
#
# The ESPHome container image carries PlatformIO 6.x. The container has no
# access to the host USB devices, so this wrapper starts a fresh container
# from the committed image with /dev/ttyACM0 passed through.
#
# If flashing fails with a permission error, run:
#   sudo chmod a+rw /dev/ttyACM0
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CACHE="${HOME}/.platformio"
PORT="${PIO_PORT:-/dev/ttyACM0}"
mkdir -p "$CACHE"

# Regenerate the MDI icon bitmaps from the reference TTF when Pillow is
# available on the host. The generated header is checked in so a build host
# without Pillow can still build.
if python3 -I -c 'import PIL' >/dev/null 2>&1; then
  python3 -I "$ROOT/device/tools/gen_mdi_icons.py"
elif [[ ! -f "$ROOT/device/src/mdi_icons.h" ]]; then
  printf 'pio.sh: src/mdi_icons.h is missing and Pillow is not available\n' >&2
  exit 1
fi

# The OTA environment needs the password from device/secrets.h. Parse it on the
# host and pass it into the container so platformio.ini can use
# ${sysenv.VULPDEX_OTA_PASSWORD} without a committed secret. The old
# JUKESLOT_OTA_HOST name is still accepted for script compatibility.
PODMAN_ENV=()
SECRETS_FILE="${ROOT}/device/secrets.h"
if [[ -f "$SECRETS_FILE" ]]; then
  OTA_PASSWORD="$(awk -F'"' '/^[[:space:]]*#define[[:space:]]+OTA_PASSWORD[[:space:]]+"/ {print $2; exit}' "$SECRETS_FILE")"
  [[ -n "$OTA_PASSWORD" ]] && PODMAN_ENV+=(-e "VULPDEX_OTA_PASSWORD=${OTA_PASSWORD}")
fi
OTA_HOST="${VULPDEX_OTA_HOST:-${JUKESLOT_OTA_HOST:-vulpdex-887360.local}}"
PODMAN_ENV+=(-e "VULPDEX_OTA_HOST=${OTA_HOST}")

[[ -e "$PORT" ]] || { printf 'pio.sh: %s not found\n' "$PORT" >&2; exit 1; }
[[ -r "$PORT" && -w "$PORT" ]] || {
  printf 'pio.sh: %s is not read/writable by this user; run sudo chmod a+rw %s\n' "$PORT" "$PORT" >&2
  exit 1
}

exec podman run --rm -i \
  --userns=keep-id \
  --network=host \
  --security-opt label=disable \
  --device "$PORT" \
  -v "$ROOT":/w:Z \
  -v "$CACHE":/pio:Z \
  -w /w/device \
  -e HOME=/tmp \
  -e PLATFORMIO_CORE_DIR=/pio \
  "${PODMAN_ENV[@]}" \
  localhost/jukeslot-tools:latest \
  /tmp/esphome-venv/bin/pio "$@"
