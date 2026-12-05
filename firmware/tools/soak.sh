#!/usr/bin/env bash
# sample device health, exercise the reader/buttons/web and report soak results





















# strict shell options
set -uo pipefail

# host, interval and output defaults
HOST="${VULPDEX_HOST:-${JUKESLOT_HOST:-10.55.41.176}}"
INTERVAL="${SOAK_INTERVAL:-300}"
STAMP="$(date -u +%Y%m%d)"
OUT="${SOAK_OUT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/soak-${STAMP}.csv}"
MIN_HEAP_KB="${SOAK_MIN_HEAP_KB:-30}"
MIN_WEB_BYTES="${SOAK_MIN_WEB_BYTES:-40000}"
# the owner's selected device; every sample must target only this player
EXPECTED_TARGET="${SOAK_EXPECT_TARGET:-bazzite}"

# read one field from the version json
field() {
  
  python3 - "$1" "$2" <<'PY' 2>/dev/null
import json,sys
try:
    d=json.loads(sys.argv[1])
except Exception:
    print(""); raise SystemExit
expr=sys.argv[2]
try:
    print(eval(expr, {"d": d}))
except Exception:
    print("")
PY
}

# summarize a soak csv and print a verdict
report() {
  local file="$1"
  [ -f "$file" ] || { echo "no such file: $file" >&2; exit 1; }
  python3 - "$file" "$MIN_HEAP_KB" "$MIN_WEB_BYTES" "$EXPECTED_TARGET" <<'PY'
import csv,sys,datetime,math
path,min_kb,min_web,expected_target=sys.argv[1],float(sys.argv[2]),float(sys.argv[3]),sys.argv[4]
rows=list(csv.DictReader(open(path)))
if not rows:
    print("empty soak file"); raise SystemExit
def f(v):
    try: return float(v)
    except Exception: return None
def i(v):
    try: return int(float(v))
    except Exception: return None
def ts(r):
    try: return datetime.datetime.fromisoformat(r["timestamp_utc"].replace("Z","+00:00"))
    except Exception: return None
first,last=rows[0],rows[-1]
t0,t1=ts(first),ts(last)
hours=(t1-t0).total_seconds()/3600 if t0 and t1 else 0
heaps=[f(r["heap"]) for r in rows if f(r["heap"]) is not None]
largest=[f(r["largest"]) for r in rows if r.get("largest","") not in ("",None) and f(r["largest"]) is not None]
unexpected=sum(i(r.get("unexpected_transfers","0")) or 0 for r in rows)
target_bad=sum(1 for r in rows if str(r.get("target_ok","1"))=="0")
safe_samples=sum(1 for r in rows if str(r.get("safe_mode","")).lower()=="true")
http_fail=sum(1 for r in rows if r["http_code"]!="200")
web_code_fail=sum(1 for r in rows if str(r.get("web_code",""))!="200")
# web_size is the decoded body length, so gzip and identity both compare to
# the full SPA size. Old files have no web_encoding/web_wire_size columns.
web_fail=sum(1 for r in rows if i(r.get("web_size","")) is None or i(r["web_size"])<min_web)
gzip_samples=sum(1 for r in rows if r.get("web_encoding","").lower()=="gzip")
wire=[i(r.get("web_wire_size","")) for r in rows]
wire=[v for v in wire if v is not None and v>0]
boots=[i(r["boot"]) for r in rows if i(r["boot"]) is not None]
reboots=sum(1 for a,b in zip(boots,boots[1:]) if a!=b)
rec=[i(r["recoveries"]) for r in rows if i(r["recoveries"]) is not None]
rec_new=(rec[-1]-rec[0]) if rec else 0
bad_heap=sum(1 for h in heaps if h < min_kb*1024) if heaps else 0
print(f"file: {path}")
print(f"samples: {len(rows)}")
print(f"window: {hours:.1f} h  ({first['timestamp_utc']} .. {last['timestamp_utc']})")
print(f"http failures: {http_fail}   web code failures: {web_code_fail}   short web responses: {web_fail}")
print(f"web encoding: {gzip_samples} gzip sample(s)" + (f", wire min/median {min(wire)}/{sorted(wire)[len(wire)//2]} bytes" if wire else ""))
print(f"heap min/median: {min(heaps)/1024:.1f} / {sorted(heaps)[len(heaps)//2]/1024:.1f} KB" if heaps else "heap: no data")
print(f"heap samples below {min_kb:.0f} KB: {bad_heap}")
if largest:
    print(f"largest free block min/median: {min(largest)/1024:.1f} / {sorted(largest)[len(largest)//2]/1024:.1f} KB")
print(f"unexpected transfers: {unexpected}   safe-mode samples: {safe_samples}")
print(f"target mismatches: {target_bad} (expected target: {expected_target or 'any'})")
print(f"boot count changes: {reboots}  (first {boots[0] if boots else '?'}, last {boots[-1] if boots else '?'})")
print(f"reader recoveries: +{rec_new}")
problems=[]
if hours < 24: problems.append(f"only {hours:.1f} h of 24 h")
if http_fail: problems.append(f"{http_fail} HTTP failures")
if web_code_fail: problems.append(f"{web_code_fail} web code failures")
if web_fail: problems.append(f"{web_fail} short web responses")
if reboots: problems.append(f"{reboots} unexpected reboots")
if bad_heap: problems.append(f"{bad_heap} heap samples below {min_kb:.0f} KB")
if rec_new: problems.append(f"{rec_new} reader recoveries")
if unexpected: problems.append(f"{unexpected} unexpected transfers")
if target_bad: problems.append(f"{target_bad} target mismatches")
if safe_samples: problems.append(f"{safe_samples} safe-mode samples")
if hours < 24:
    print("VERDICT: PENDING (24 hours have not elapsed)")
elif problems:
    print("VERDICT: REVIEW - " + "; ".join(problems))
else:
    print("VERDICT: PASS - 24 h, heap above threshold, no reboots, HTTP and reader stable")
PY
}

# exercise the tag reader and buttons without leaving playback on another device
exercise_actions() {
  local tag1="$1" target="$2" tag
  case "$(printf '%s' "$target" | tr '[:upper:]' '[:lower:]')" in
    *bazzite*|*msi*) ;;
    *) return ;;
  esac
  if [ -z "${SOAK_TAG_RFID:-}" ]; then
    local slots
    slots=$(curl -s --max-time 8 "http://${HOST}/api/slots" 2>/dev/null)
    SOAK_TAG_RFID=$(python3 - "$slots" "$tag1" <<'PY'
import json,sys
try:
    d=json.loads(sys.argv[1])["slots"]
except Exception:
    print(""); raise SystemExit
cur=sys.argv[2]
for v in d.values():
    rfid=v.get("rfid","")
    pl=v.get("playlist","")
    if rfid and rfid!=cur and (pl.startswith("playlist:") or pl.startswith("album:") or pl.startswith("artist:") or pl.startswith("track:")) and not pl.startswith("device:") and not pl.startswith("user:"):
        print(rfid); break
else:
    print("")
PY
)
  fi
  tag="$SOAK_TAG_RFID"
  if [ -n "$tag" ]; then
    curl -s --max-time 5 -X POST "http://${HOST}/api/debug/reader/inject" \
      -H 'Content-Type: application/json' \
      -d "{\"tag\":\"${tag}\",\"hold_ms\":2500}" >/dev/null 2>&1
    sleep 1
    curl -s --max-time 5 -X POST "http://${HOST}/api/debug/reader/inject" \
      -H 'Content-Type: application/json' -d '{"clear":true}' >/dev/null 2>&1
  fi
  curl -s --max-time 5 -X POST "http://${HOST}/api/debug/buttons" \
    -H 'Content-Type: application/json' \
    -d '{"button":"forward","event":"tap"}' >/dev/null 2>&1
}

# take one health sample and append it to the csv
sample_once() {
  local now iso code ms body web_code web_size web_encoding web_wire_size
  local web_headers web_body
  # capture the timestamp
  now=$(date +%s)
  iso=$(date -u +%Y-%m-%dT%H:%M:%SZ)
  local out
  # query the version endpoint
  out=$(curl -s --max-time 10 -w '\n%{http_code} %{time_total}' "http://${HOST}/api/version" 2>/dev/null)
  code=$(printf '%s' "$out" | tail -n1 | awk '{print $1}')
  ms=$(printf '%s' "$out" | tail -n1 | awk '{print int($2*1000)}')
  body=$(printf '%s' "$out" | sed '$d')
  if [ -z "$code" ] || [ "$code" = "000" ]; then
    code="000"; ms=""
  fi
  
  
  
  # fetch the web page and its headers
  web_headers=$(mktemp) || web_headers="/tmp/vulpdex-web-$$.h"
  web_body=$(mktemp) || web_body="/tmp/vulpdex-web-$$.b"
  web_code=$(curl -s --compressed --max-time 15 -D "$web_headers" -o "$web_body" \
                  -w '%{http_code}' "http://${HOST}/" 2>/dev/null || true)
  [ -n "$web_code" ] || web_code="000"
  web_size=$(wc -c < "$web_body" 2>/dev/null || echo 0)
  web_size=$(printf '%s' "$web_size" | tr -d '[:space:]')
  [ -n "$web_size" ] || web_size=0
  web_wire_size=$(awk 'BEGIN{IGNORECASE=1} /^Content-Length:/{v=$2} END{gsub(/\r/,"",v); print v}' "$web_headers" 2>/dev/null)
  web_encoding=$(awk 'BEGIN{IGNORECASE=1} /^Content-Encoding:/{v=$2} END{gsub(/\r/,"",v); print v}' "$web_headers" 2>/dev/null)
  rm -f "$web_headers" "$web_body"
  local version boot uptime heap polls failures recov consec playing tags mqtt vol
  local largest reset_name safe_mode target tag1 unexpected status target_ok
  # pull health fields from the response
  version=$(field "$body" 'd.get("version","")')
  boot=$(field "$body" 'd.get("boot_count","")')
  uptime=$(field "$body" 'd.get("uptime","")')
  heap=$(field "$body" 'd.get("free_heap","")')
  largest=$(field "$body" 'd.get("memory",{}).get("largest","")')
  reset_name=$(field "$body" 'd.get("boot",{}).get("reset_reason_name","")')
  safe_mode=$(field "$body" 'd.get("safe_mode",False)')
  polls=$(field "$body" 'd.get("health",{}).get("reader_polls","")')
  failures=$(field "$body" 'd.get("health",{}).get("reader_failures","")')
  recov=$(field "$body" 'd.get("health",{}).get("reader_recoveries","")')
  consec=$(field "$body" 'd.get("health",{}).get("reader_consecutive","")')
  playing=$(field "$body" 'd.get("health",{}).get("playing","")')
  tags=$(field "$body" 'd.get("health",{}).get("tags","")')
  mqtt=$(field "$body" 'd.get("health",{}).get("mqtt_enabled","")')
  vol=$(field "$body" 'd.get("settings",{}).get("stored_volume","")')

  # one status fetch for playback target and current tag
  status=$(curl -s --max-time 8 "http://${HOST}/api/status?fast=1" 2>/dev/null)
  target=$(field "$status" 'd.get("playback",{}).get("target",{}).get("name","")')
  if [ -z "$target" ]; then
    target=$(field "$status" 'd.get("playback",{}).get("player",{}).get("device","")')
  fi
  tag1=$(field "$status" 'd.get("tag1","")')
  unexpected=0
  case "$(printf '%s' "$target" | tr '[:upper:]' '[:lower:]')" in
    *soundbar*|*echo*|*dot*) unexpected=1 ;;
  esac
  # every sample must target only the owner's selected device
  target_ok=1
  if [ -n "$EXPECTED_TARGET" ]; then
    if [ "$(printf '%s' "$target" | tr '[:upper:]' '[:lower:]')" != \
         "$(printf '%s' "$EXPECTED_TARGET" | tr '[:upper:]' '[:lower:]')" ]; then
      target_ok=0
    fi
  fi

  # create the csv header on first run
  if [ ! -f "$OUT" ]; then
    printf '%s\n' 'epoch,timestamp_utc,http_code,http_ms,version,boot,uptime,heap,polls,failures,recoveries,consecutive,playing,tags,mqtt_enabled,stored_volume,web_code,web_size,web_encoding,web_wire_size,largest,reset_reason,safe_mode,unexpected_transfers,target,target_ok' > "$OUT"
  fi
  printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
    "$now" "$iso" "$code" "$ms" "$version" "$boot" "$uptime" "$heap" \
    "$polls" "$failures" "$recov" "$consec" "$playing" "$tags" "$mqtt" \
    "$vol" "$web_code" "$web_size" "$web_encoding" "$web_wire_size" \
    "$largest" "$reset_name" "$safe_mode" "$unexpected" "$target" \
    "$target_ok" >> "$OUT"

  # print the sample with any warning flags
  local flag=""
  if [ "$code" != "200" ]; then flag="$flag HTTP_FAIL"; fi
  if [ -n "$heap" ] && [ "$heap" -lt $((MIN_HEAP_KB * 1024)) ] 2>/dev/null; then flag="$flag LOW_HEAP"; fi
  if [ -n "${LAST_BOOT:-}" ] && [ -n "$boot" ] && [ "$boot" != "$LAST_BOOT" ]; then flag="$flag REBOOT"; fi
  if [ -n "${LAST_RECOV:-}" ] && [ -n "$recov" ] && [ "$recov" -gt "$LAST_RECOV" ] 2>/dev/null; then flag="$flag READER_RECOVERY"; fi
  if [ "$unexpected" = "1" ]; then flag="$flag UNEXPECTED_TRANSFER($target)"; fi
  if [ "$target_ok" != "1" ]; then flag="$flag TARGET_MISMATCH($target)"; fi
  if [ "$safe_mode" = "True" ] || [ "$safe_mode" = "true" ]; then flag="$flag SAFE_MODE"; fi
  LAST_BOOT="${boot:-$LAST_BOOT}"
  LAST_RECOV="${recov:-$LAST_RECOV}"
  echo "$iso code=$code heap=${heap:-?} largest=${largest:-?} boot=${boot:-?} polls=${polls:-?} recov=${recov:-?} playing=${playing:-?} tags=${tags:-?} target=${target:-?} web=${web_code}/${web_size} enc=${web_encoding:-?} wire=${web_wire_size:-?}${flag}"

  # periodic tag and button exercise, only while the target is MSI/bazzite
  if [ "${SOAK_ACTIONS:-1}" = "1" ] && [ -z "$flag" ]; then
    exercise_actions "$tag1" "$target"
  fi
}

# run a one-off sample or a report
case "${1:-sample}" in
  report)
    report "${2:-$OUT}"
    ;;
  sample|start)
    echo "soak: host=$HOST interval=${INTERVAL}s out=$OUT"
    trap 'echo "soak stopped at $(date -u +%Y-%m-%dT%H:%M:%SZ)"; exit 0' INT TERM
    while true; do
      sample_once
      sleep "$INTERVAL"
    done
    ;;
  *)
    echo "usage: $0 [sample|report <csv>]" >&2
    exit 2
    ;;
esac
