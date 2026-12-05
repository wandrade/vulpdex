#!/usr/bin/env bash
# run platformio inside the build container









# stop on any error
set -euo pipefail

# resolve repo root, cache and serial port
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CACHE="${HOME}/.platformio"
PORT="${PIO_PORT:-/dev/ttyACM0}"
mkdir -p "$CACHE"




# regenerate icons when pillow is available
if python3 -I -c 'import PIL' >/dev/null 2>&1; then
  python3 -I "$ROOT/firmware/tools/gen_mdi_icons.py"
elif [[ ! -f "$ROOT/firmware/src/mdi_icons.h" ]]; then
  printf 'pio.sh: src/mdi_icons.h is missing and Pillow is not available\n' >&2
  exit 1
fi





# collect container environment for ota
PODMAN_ENV=()
SECRETS_FILE="${ROOT}/firmware/secrets.h"
if [[ -f "$SECRETS_FILE" ]]; then
  OTA_PASSWORD="$(awk -F'"' '/^[[:space:]]*#define[[:space:]]+OTA_PASSWORD[[:space:]]+"/ {print $2; exit}' "$SECRETS_FILE")"
  [[ -n "$OTA_PASSWORD" ]] && PODMAN_ENV+=(-e "VULPDEX_OTA_PASSWORD=${OTA_PASSWORD}")
fi
# pass the resolved ota host
OTA_HOST="${VULPDEX_OTA_HOST:-${JUKESLOT_OTA_HOST:-vulpdex-60.local}}"
PODMAN_ENV+=(-e "VULPDEX_OTA_HOST=${OTA_HOST}")

# check that the serial port exists and is writable
[[ -e "$PORT" ]] || { printf 'pio.sh: %s not found\n' "$PORT" >&2; exit 1; }
[[ -r "$PORT" && -w "$PORT" ]] || {
  printf 'pio.sh: %s is not read/writable by this user; run sudo chmod a+rw %s\n' "$PORT" "$PORT" >&2
  exit 1
}

# run platformio in the container
exec podman run --rm -i \
  --userns=keep-id \
  --network=host \
  --security-opt label=disable \
  --device "$PORT" \
  -v "$ROOT":/w:Z \
  -v "$CACHE":/pio:Z \
  -w /w/firmware \
  -e HOME=/tmp \
  -e PLATFORMIO_CORE_DIR=/pio \
  "${PODMAN_ENV[@]}" \
  localhost/jukeslot-tools:latest \
  /tmp/esphome-venv/bin/pio "$@"
