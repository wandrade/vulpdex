#!/usr/bin/env bash
# Build and flash one Jukeslot box with a name derived from its own MAC.
#
# Every board must have a unique ESPHome name. The name also becomes the Home
# Assistant entity prefix (jukeslot-<suffix> -> jukeslot_<suffix>), and HA fixes
# entity ids when the integration entry is created. So the name has to be right
# before the box is added to HA, not renamed afterwards.
#
# Naming rule: ESPHome's name_add_mac_suffix (jukeslot-core.yaml) appends the
# last six hex digits of the chip MAC to the base name at runtime. So
# device_name must be the bare base "jukeslot", never a suffixed name. Passing
# jukeslot-<suffix> here makes ESPHome append its suffix a second time and the
# device comes out as jukeslot-887360-887360. device_slug is not the device
# name: the firmware only interpolates it into Home Assistant entity ids, so it
# must be the final prefix jukeslot_<suffix>.
#
# If name_add_mac_suffix is ever turned off in the firmware, pass $DEVICE_NAME
# (defined below) as device_name instead of $DEVICE_BASE. Nothing else moves.
#
# MAC suffix choice: the first three MAC bytes are the Espressif OUI and are
# identical on every board from the same vendor/batch. The final three bytes,
# six hex digits, are the part that differs per chip, and they are exactly what
# ESPHome appends: a board whose MAC ends in 887360 is named jukeslot-887360.
# 16.7 million values make a collision implausible on a bench of boards. If one
# ever happens, pass --suffix to set the second board's suffix, which ESPHome
# still appends on its own.
#
# ESPHome 2026.11.1 has no --substitution option on the compile/upload
# subcommands, but it does have the global -s/--substitution KEY VALUE option,
# which must come before the subcommand and applies to every subcommand. This
# script uses it; jukeslot.yaml therefore needs no per-device copy.
#
# MAC discovery:
#   serial  esptool read-mac -p PORT. Reads the chip, does not erase flash.
#   OTA     the "mac" field of the device's _esphomelib._tcp mDNS TXT record.
#
# Usage:
#   tools/flash_box.sh                      # prefer OTA, else the one serial port
#   tools/flash_box.sh --serial             # force the serial port
#   tools/flash_box.sh --port /dev/ttyACM0
#   tools/flash_box.sh --host jukeslot-<suffix>.local
#   tools/flash_box.sh --mac aa:bb:cc:dd:ee:ff --dry-run
#
# Options:
#   --port PORT           Serial port, implies --serial.
#   --host HOST           Reachable device hostname/IP, implies --ota.
#   --serial              Force serial.
#   --ota                 Force OTA. Uses --host, or the only Jukeslot found.
#   --mac MAC             Skip discovery and use this MAC.
#   --suffix HEX          Skip MAC discovery and use this suffix (the six hex
#                         digits ESPHome appends to the base name).
#   --players LIST        Spotify media_player ids for the printed HA command.
#   --esphome PATH        esphome executable (default: esphome on PATH).
#   --esptool PATH        esptool executable (default: esptool on PATH).
#   --no-upload           Compile but do not flash.
#   --dry-run             Print the commands without building or flashing.
#   -h, --help            Show this help.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CONFIG="$ROOT/firmware/jukeslot.yaml"

# ESPHome appends the last six hex digits of the MAC, so the script must
# derive the same six. A shorter suffix would make device_slug disagree with
# the entity prefix Home Assistant creates.
SUFFIX_LEN=6
PLAYERS="media_player.dungeon_spotify_werner"
MODE=""
PORT=""
HOST=""
MAC_IN=""
SUFFIX_IN=""
DRY_RUN=0
NO_UPLOAD=0
ESPHOME_BIN="${ESPHOME:-}"
ESPTOOL_BIN="${ESPTOOL:-}"
OTA_INSTANCE=""
OTA_HOST=""
OTA_ADDR=""
OTA_MAC=""

die() {
  printf 'flash_box: %s\n' "$*" >&2
  exit 1
}

note() {
  printf '==> %s\n' "$*" >&2
}

usage() {
  sed -n '2,/^set -euo pipefail$/p' "${BASH_SOURCE[0]}" |
    sed -e '$d' -e 's/^# \{0,1\}//'
}

while (($#)); do
  case "$1" in
    --port)
      [[ $# -ge 2 ]] || die "--port needs a value"
      PORT="$2"
      MODE="serial"
      shift 2
      ;;
    --host)
      [[ $# -ge 2 ]] || die "--host needs a value"
      HOST="$2"
      MODE="ota"
      shift 2
      ;;
    --serial)
      MODE="serial"
      shift
      ;;
    --ota)
      MODE="ota"
      shift
      ;;
    --mac)
      [[ $# -ge 2 ]] || die "--mac needs a value"
      MAC_IN="$2"
      shift 2
      ;;
    --suffix)
      [[ $# -ge 2 ]] || die "--suffix needs a value"
      SUFFIX_IN="$2"
      shift 2
      ;;
    --players)
      [[ $# -ge 2 ]] || die "--players needs a value"
      PLAYERS="$2"
      shift 2
      ;;
    --esphome)
      [[ $# -ge 2 ]] || die "--esphome needs a value"
      ESPHOME_BIN="$2"
      shift 2
      ;;
    --esptool)
      [[ $# -ge 2 ]] || die "--esptool needs a value"
      ESPTOOL_BIN="$2"
      shift 2
      ;;
    --no-upload)
      NO_UPLOAD=1
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      die "unknown argument: $1 (try --help)"
      ;;
  esac
done

[[ -n $PORT && -n $HOST ]] && die "use either --port or --host, not both"

resolve_bin() {
  # Resolve a possibly-bare command name to an absolute path.
  local value="$1" found
  [[ $value == */* ]] || value="$(command -v "$value" || true)"
  [[ -n $value && -x $value ]] || return 1
  printf '%s\n' "$value"
}

if ! ESPHOME_BIN="$(resolve_bin "$ESPHOME_BIN" 2>/dev/null)"; then
  die "esphome not found; activate the ESPHome venv or pass --esphome PATH"
fi

find_esptool() {
  [[ -n $ESPTOOL_BIN ]] && return 0
  local candidate dir
  for candidate in esptool esptool.py; do
    if candidate="$(command -v "$candidate" 2>/dev/null)"; then
      ESPTOOL_BIN="$candidate"
      return 0
    fi
  done
  dir="$(dirname "$ESPHOME_BIN")"
  for candidate in esptool esptool.py; do
    if [[ -x "$dir/$candidate" ]]; then
      ESPTOOL_BIN="$dir/$candidate"
      return 0
    fi
  done
  return 1
}

detect_serial_port() {
  local ports=() port
  for port in /dev/ttyACM* /dev/ttyUSB*; do
    [[ -e $port ]] && ports+=("$port")
  done
  ((${#ports[@]} == 1)) || return 1
  printf '%s\n' "${ports[0]}"
}

read_mac_serial() {
  local port="$1" out mac
  find_esptool || die "esptool not found; activate the ESPHome venv or pass --esptool PATH"
  # esptool 5 renamed the command to read-mac. Older releases use read_mac.
  if "$ESPTOOL_BIN" --help 2>&1 | grep -q -- 'read-mac'; then
    out="$("$ESPTOOL_BIN" read-mac -p "$port" 2>&1)" || true
  else
    out="$("$ESPTOOL_BIN" read_mac -p "$port" 2>&1)" || true
  fi
  mac="$(printf '%s\n' "$out" | grep -Eoi '([0-9a-f]{2}:){5}[0-9a-f]{2}' | head -n1 || true)"
  if [[ -z $mac ]]; then
    printf '%s\n' "$out" >&2
    die "could not read a MAC from $port"
  fi
  printf '%s\n' "$mac"
}

# Print one TSV record per resolved _esphomelib mDNS service:
#   instance <TAB> hostname <TAB> address <TAB> mac
discover_ota() {
  command -v avahi-browse >/dev/null 2>&1 || return 1
  local raw line eq iface proto inst stype domain host addr port txt mac
  raw="$( { timeout 8 avahi-browse -prt _esphomelib._tcp 2>/dev/null || true; } )"
  [[ -n $raw ]] || return 1
  declare -A seen=()
  while IFS=';' read -r eq iface proto inst stype domain host addr port txt; do
    [[ $eq == "=" && -n $inst ]] || continue
    [[ $inst == jukeslot* ]] || continue
    [[ -z ${seen[$inst]:-} ]] || continue
    seen[$inst]=1
    mac="$(printf '%s' "$txt" | grep -Eoi 'mac=[0-9a-f:]+' | head -n1 | cut -d= -f2 || true)"
    printf '%s\t%s\t%s\t%s\n' "$inst" "$host" "$addr" "$mac"
  done <<< "$raw"
}

# Fill OTA_INSTANCE/OTA_HOST/OTA_ADDR/OTA_MAC from discovery.
# With no argument, require exactly one reachable Jukeslot.
resolve_ota() {
  local want="${1:-}" records=() line inst host addr mac key value
  mapfile -t records < <(discover_ota || true)
  ((${#records[@]})) || return 1

  if [[ -n $want ]]; then
    key="$(printf '%s' "${want%.local}" | tr '[:upper:]' '[:lower:]')"
    for line in "${records[@]}"; do
      IFS=$'\t' read -r inst host addr mac <<< "$line"
      value="$(printf '%s' "${inst%.local}" | tr '[:upper:]' '[:lower:]')"
      local host_key addr_key
      host_key="$(printf '%s' "${host%.local}" | tr '[:upper:]' '[:lower:]')"
      addr_key="$(printf '%s' "$addr" | tr '[:upper:]' '[:lower:]')"
      if [[ $value == "$key" || $host_key == "$key" || $addr_key == "$key" ]]; then
        OTA_INSTANCE="$inst"
        OTA_HOST="${host:-$want}"
        OTA_ADDR="$addr"
        OTA_MAC="$mac"
        return 0
      fi
    done
    return 1
  fi

  if ((${#records[@]} > 1)); then
    printf 'Multiple Jukeslot devices are reachable:\n' >&2
    printf '  %s\n' "${records[@]}" >&2
    return 2
  fi
  IFS=$'\t' read -r OTA_INSTANCE OTA_HOST OTA_ADDR OTA_MAC <<< "${records[0]}"
  OTA_HOST="${OTA_HOST:-$OTA_INSTANCE}"
  return 0
}

# 1. Choose transport. OTA wins when a Jukeslot is reachable.
if [[ -z $MODE ]]; then
  if resolve_ota; then
    MODE="ota"
  else
    status=$?
    if ((status == 2)); then
      die "more than one Jukeslot is reachable; pass --host to pick one"
    fi
    if PORT="$(detect_serial_port)"; then
      MODE="serial"
    else
      die "no reachable Jukeslot over mDNS and no single serial port; pass --host or --port"
    fi
  fi
elif [[ $MODE == "ota" && -n $HOST ]]; then
  resolve_ota "$HOST" >/dev/null 2>&1 || true
fi

if [[ $MODE == "serial" && -z $PORT ]]; then
  PORT="$(detect_serial_port)" || die "no single serial port; pass --port"
fi

# 2. Derive the suffix. The last hex characters vary between boards; the OUI
#    at the front does not.
if [[ -n $SUFFIX_IN ]]; then
  SUFFIX="$(printf '%s' "$SUFFIX_IN" | tr '[:upper:]' '[:lower:]')"
  [[ $SUFFIX =~ ^[0-9a-f]+$ ]] || die "--suffix must be hex characters"
  MAC_DISPLAY="not read (--suffix given)"
else
  if [[ -n $MAC_IN ]]; then
    MAC_RAW="$MAC_IN"
  elif [[ $MODE == "ota" ]]; then
    [[ -n $OTA_MAC ]] || resolve_ota "${HOST:-}" >/dev/null 2>&1 || true
    [[ -n $OTA_MAC ]] || die "the device did not advertise its MAC over mDNS; pass --mac or use --serial"
    MAC_RAW="$OTA_MAC"
  else
    MAC_RAW="$(read_mac_serial "$PORT")"
  fi
  MAC_HEX="$(printf '%s' "$MAC_RAW" | tr -cd '0-9A-Fa-f' | tr '[:lower:]' '[:upper:]')"
  [[ $MAC_HEX =~ ^[0-9A-F]{12}$ ]] || die "not a 6-byte MAC: $MAC_RAW"
  MAC_DISPLAY="$MAC_RAW"
  START=$((${#MAC_HEX} - SUFFIX_LEN))
  SUFFIX="$(printf '%s' "${MAC_HEX:START:SUFFIX_LEN}" | tr '[:upper:]' '[:lower:]')"
fi

# device_name is the base only. ESPHome appends "-<suffix>" at runtime
# (name_add_mac_suffix: true). DEVICE_NAME is the name that will exist on the
# board, used for display and for tools/new_box.py, but never passed as
# device_name. DEVICE_SLUG is the resulting HA entity prefix.
DEVICE_BASE="jukeslot"
DEVICE_NAME="$DEVICE_BASE-$SUFFIX"
DEVICE_SLUG="${DEVICE_NAME//-/_}"

printf '\n'
printf 'MAC:           %s\n' "$MAC_DISPLAY"
printf 'Suffix:        %s (last %s hex digits of the MAC, appended by ESPHome)\n' "$SUFFIX" "$SUFFIX_LEN"
printf 'Base name:     %s\n' "$DEVICE_BASE"
printf 'ESPHome name:  %s\n' "$DEVICE_NAME"
printf 'Entity prefix: %s\n' "$DEVICE_SLUG"
if [[ $MODE == "ota" ]]; then
  printf 'Transport:     OTA to %s\n' "${OTA_HOST:-$HOST}"
else
  printf 'Transport:     serial %s\n' "$PORT"
fi
printf '\n'

# 3. Build and flash. The global -s options must precede the subcommand.
# device_name is the base; ESPHome adds the MAC suffix itself. device_slug is
# the final entity prefix the firmware imports. No friendly_name: the firmware
# does not define that substitution, and ESPHome defaults the friendly name to
# the runtime name anyway.
ESPHOME_ARGS=(
  "$ESPHOME_BIN"
  -s device_name "$DEVICE_BASE"
  -s device_slug "$DEVICE_SLUG"
)
COMPILE_CMD=("${ESPHOME_ARGS[@]}" compile "$CONFIG")
if [[ $MODE == "ota" ]]; then
  UPLOAD_TARGET="${OTA_HOST:-$HOST}"
else
  UPLOAD_TARGET="$PORT"
fi
UPLOAD_CMD=("${ESPHOME_ARGS[@]}" upload "$CONFIG" --device "$UPLOAD_TARGET")

print_cmd() {
  printf '  '
  printf '%q ' "$@"
  printf '\n'
}

if ((DRY_RUN)); then
  printf 'Would run:\n'
  print_cmd "${COMPILE_CMD[@]}"
  ((NO_UPLOAD)) || print_cmd "${UPLOAD_CMD[@]}"
else
  note "compiling $DEVICE_NAME"
  "${COMPILE_CMD[@]}"
  if ((NO_UPLOAD)); then
    note "built only (--no-upload); not flashed"
  else
    note "flashing $DEVICE_NAME via $UPLOAD_TARGET"
    "${UPLOAD_CMD[@]}"
  fi
fi

cat <<EOF

Home Assistant package command for this box:

  python3 -I tools/new_box.py --name $DEVICE_NAME --players $PLAYERS

Run it from the repository root before adding the box to Home Assistant. The
integration creates entity ids from the ESPHome name on first add (for example
text.${DEVICE_SLUG}_slot_01). Renaming the device later does not rename them.
EOF
