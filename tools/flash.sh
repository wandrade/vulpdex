#!/usr/bin/env bash
# Build the firmware and flash it over the network.
# Enters safe mode first so the OTA upload cannot fail under low heap.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HOST="${VULPDEX_HOST:-10.55.41.176}"
CACHE="${HOME}/.platformio"
IMAGE="${ROOT}/firmware/.pio/build/vulpdex/firmware.bin"
TOOLS_IMAGE="${VULPDEX_TOOLS_IMAGE:-localhost/jukeslot-tools:latest}"

echo "building"
podman run --rm -i \
  --userns=keep-id \
  --network=host \
  --security-opt label=disable \
  -v "${ROOT}":/w:Z \
  -v "${CACHE}":/pio:Z \
  -w /w/firmware \
  -e HOME=/tmp \
  -e PLATFORMIO_CORE_DIR=/pio \
  "${TOOLS_IMAGE}" \
  /tmp/esphome-venv/bin/pio run

echo "requesting safe mode on ${HOST}"
curl -sS --max-time 8 -X POST \
  -H 'Content-Type: application/json' \
  -d '{"restart":true}' \
  "http://${HOST}/api/debug/boot/safe-mode" >/dev/null || true

for _ in $(seq 1 30); do
  sleep 2
  if curl -sS --max-time 5 "http://${HOST}/api/version" 2>/dev/null |
    grep -q '"safe_mode":true'; then
    break
  fi
done

echo "flashing ${IMAGE}"
curl -sS --max-time 240 -X POST \
  --data-binary "@${IMAGE}" \
  -H 'Content-Type: application/octet-stream' \
  "http://${HOST}/api/ota"
echo

echo "waiting for the device"
for _ in $(seq 1 30); do
  sleep 2
  VERSION="$(curl -sS --max-time 5 "http://${HOST}/api/version" 2>/dev/null || true)"
  if [ -n "${VERSION}" ]; then
    printf '%s\n' "${VERSION}"
    exit 0
  fi
done

echo "device did not answer after the flash" >&2
exit 1
