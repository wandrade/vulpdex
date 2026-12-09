#!/usr/bin/env python3
"""Continuously capture the Vulpdex device log and periodic debug snapshots.

The firmware keeps only a ~2 KB live log buffer (LogService::kLiveSize), so
the tail loop polls /api/log as tightly as it can.  It also captures the full
debug surface on every connect, every 60 seconds, and immediately after an
E/W line (debounced to one snapshot per 10 seconds).

Device API used (verified against firmware/src/main.cpp and log.cpp):

  GET  /api/version                -> version, uptime, boot_count
  POST /api/log/mask {"mask":15}   -> enable error+warning+info+debug
  GET  /api/log?since=<seq>        -> {"lines":[{seq,line}], "next", ...}

The firmware's since=0 response contains only the 10+10 warning/error cache,
not the live buffer, so the script primes with both since=1 (live window) and
since=0 (caches) and merges them by sequence.

When the web PIN is enabled the API requires X-Vulpdex-Pin on every request.
Use --pin or --pin-file.

Standard library only.  Works with Python 3.7+.
"""

from __future__ import annotations

import argparse
import http.client
import json
import os
import re
import signal
import socket
import sys
import time
from datetime import datetime, timezone
from urllib.parse import urlsplit

DEFAULT_HOST = "10.55.41.176"
DEFAULT_PORT = 80
DEFAULT_LOG_NAME = "device-log.txt"
DEFAULT_SNAPSHOT_NAME = "device-debug.jsonl"

LOG_MASK = 15                      # error | warning | info | debug
IDLE_SLEEP = 0.1                   # seconds to sleep only when no new lines
RECONNECT_DELAY = 2.0              # seconds between /api/version retries
VERSION_INTERVAL = 2.0             # how often to check boot_count mid-run
SNAPSHOT_INTERVAL = 60.0           # periodic full snapshot
ALERT_SNAPSHOT_DEBOUNCE = 10.0     # at most one alert snapshot per 10 s
SNAPSHOT_TIMEOUT = 3.0             # per-endpoint budget so the tail stays fast
DEFAULT_TIMEOUT = 5.0

# GET endpoints gathered into each snapshot.  All require the web PIN when it
# is enabled, so the same X-Vulpdex-Pin header is sent with every request.
SNAPSHOT_ENDPOINTS = (
    "/api/status",
    "/api/debug/playback",
    "/api/debug/reader",
    "/api/debug/display",
    "/api/debug/buttons",
    "/api/debug/led",
    "/api/debug/memory",
    "/api/debug/nvs",
    "/api/debug/slots",
    "/api/debug/tags",
    "/api/debug/notifications",
    "/api/settings",
    "/api/mqtt",
    "/api/spotify",
)

HEADER_BOOT_RE = re.compile(r"\bboot_count=(\d+)\b")
SEQ_RE = re.compile(r"^#(\d+)\s")
LEVEL_RE = re.compile(r"^#\d+\s+([DIWE])\b")


class DeviceError(Exception):
    """Base class for device/transport failures."""


class RequestTimeout(DeviceError):
    """A single request timed out.  The device may still be alive."""


class ConnectionLost(DeviceError):
    """The connection failed or dropped.  Reconnect required."""


class PinError(DeviceError):
    """The device refused an API request because of its web PIN."""

    def __init__(self, status: int, payload: bytes):
        self.status = status
        self.raw = payload.decode("utf-8", "replace") if payload else ""
        self.detail = ""
        self.must_change = False
        self.pin_required = False
        try:
            obj = json.loads(self.raw)
            self.detail = str(obj.get("error") or "")
            self.must_change = bool(obj.get("must_change"))
            self.pin_required = bool(obj.get("pin_required"))
        except ValueError:
            pass
        super().__init__(f"HTTP {status}: {self.detail or self.raw}")


def now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def pin_hint(exc: PinError) -> str:
    if exc.status == 401:
        hint = ("The device web PIN is enabled. Re-run with --pin <pin> "
                "or --pin-file <path>.")
    elif exc.must_change:
        hint = ("The device still has the default PIN and requires it to be "
                "changed in the web UI before API access. --pin cannot "
                "bypass this.")
    else:
        hint = "Access denied. --pin <pin> or --pin-file <path> may be required."
    detail = f" ({exc.detail})" if exc.detail else ""
    return f"PIN error: HTTP {exc.status}{detail}\n{hint}"


class DeviceLogTailer:
    def __init__(self, args):
        self.host = args.host
        self.port = args.port
        self.host_label = self.host if self.port == 80 else f"{self.host}:{self.port}"
        self.pin = args.pin
        self.log_path = args.log_file
        self.snapshot_path = args.snapshot_file
        self.timeout = args.timeout
        self.snapshot_interval = args.snapshot_interval

        self.conn = None
        self.running = True
        self.primed = False

        # Log cursor state.  last_seq is the highest device sequence we have
        # written or deliberately skipped.
        self.last_seq = 0
        self.boot_count = None
        self.version = None

        self.last_version_check = 0.0
        self.last_snapshot_time = 0.0
        self.pending_alert_snapshot = False
        self.last_snapshot_signature = None

        self.log_fp = None
        self.snapshot_fp = None

    # ------------------------------------------------------------------ files

    def _open_append(self, path: str):
        directory = os.path.dirname(os.path.abspath(path))
        if directory:
            os.makedirs(directory, exist_ok=True)
        needs_newline = False
        try:
            with open(path, "rb") as fh:
                fh.seek(0, os.SEEK_END)
                if fh.tell() > 0:
                    fh.seek(-1, os.SEEK_END)
                    needs_newline = fh.read(1) != b"\n"
        except FileNotFoundError:
            pass
        fp = open(path, "a", encoding="utf-8", errors="surrogateescape",
                  newline="\n")
        if needs_newline:
            fp.write("\n")
            fp.flush()
        return fp

    def _open_files(self) -> None:
        self.log_fp = self._open_append(self.log_path)
        self.snapshot_fp = self._open_append(self.snapshot_path)

    def _emit(self, lines) -> None:
        """Append a batch of lines to the log file and flush once."""
        if not lines:
            return
        self.log_fp.write("\n".join(lines))
        self.log_fp.write("\n")
        self.log_fp.flush()

    def close(self) -> None:
        self._close_conn()
        for fp in (self.log_fp, self.snapshot_fp):
            if fp is not None:
                try:
                    fp.flush()
                    fp.close()
                except OSError:
                    pass
        self.log_fp = None
        self.snapshot_fp = None

    def stop(self) -> None:
        self.running = False

    def _wait(self, seconds: float) -> bool:
        """Sleep in small slices so Ctrl-C is handled promptly."""
        deadline = time.monotonic() + seconds
        while self.running:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            time.sleep(min(0.1, remaining))
        return self.running

    # ------------------------------------------------------------------- http

    def _close_conn(self) -> None:
        if self.conn is not None:
            try:
                self.conn.close()
            except OSError:
                pass
            self.conn = None

    def _request(self, method: str, path: str, body=None, timeout=None):
        """One HTTP request.  The device usually closes keep-alive sockets, so
        Connection: close is handled explicitly.  A dropped reused socket is
        retried once on a fresh connection before declaring the device gone.
        """
        if not self.running:
            raise ConnectionLost("stop requested")
        timeout = self.timeout if timeout is None else timeout
        headers = {"Accept": "application/json"}
        if self.pin:
            headers["X-Vulpdex-Pin"] = self.pin
        if body is not None:
            headers["Content-Type"] = "application/json"
            if isinstance(body, str):
                body = body.encode("utf-8")

        had_conn = self.conn is not None
        for attempt in (0, 1):
            if self.conn is None:
                self.conn = http.client.HTTPConnection(
                    self.host, self.port, timeout=timeout)
            else:
                self.conn.timeout = timeout
                sock = getattr(self.conn, "sock", None)
                if sock is not None:
                    try:
                        sock.settimeout(timeout)
                    except OSError:
                        pass
            try:
                self.conn.request(method, path, body=body, headers=headers)
                resp = self.conn.getresponse()
                status = resp.status
                payload = resp.read()
                reconnect = resp.will_close or \
                    "close" in (resp.getheader("Connection") or "").lower()
                if reconnect:
                    self._close_conn()
                return status, payload
            except (socket.timeout, TimeoutError) as exc:
                self._close_conn()
                raise RequestTimeout(f"{method} {path}: {exc}") from exc
            except (http.client.HTTPException, OSError) as exc:
                self._close_conn()
                if attempt == 0 and had_conn:
                    had_conn = False
                    continue
                raise ConnectionLost(f"{method} {path}: {exc}") from exc
        raise ConnectionLost(f"{method} {path}: request failed")

    def _parse_json(self, payload: bytes, what: str):
        try:
            return json.loads(payload.decode("utf-8", "surrogateescape"))
        except ValueError as exc:
            raise ConnectionLost(f"{what}: invalid JSON ({exc})") from exc

    def fetch_version(self, timeout=None):
        status, payload = self._request("GET", "/api/version", timeout=timeout)
        if status != 200:
            raise ConnectionLost(f"GET /api/version -> HTTP {status}")
        return self._parse_json(payload, "/api/version")

    def _log_request(self, since: int):
        status, payload = self._request("GET", f"/api/log?since={since}")
        if status in (401, 403):
            raise PinError(status, payload)
        if status != 200:
            raise ConnectionLost(f"GET /api/log -> HTTP {status}")
        return self._parse_json(payload, "/api/log")

    def set_mask(self) -> None:
        status, payload = self._request(
            "POST", "/api/log/mask", body='{"mask":15}')
        if status in (401, 403):
            raise PinError(status, payload)
        if status != 200:
            raise ConnectionLost(f"POST /api/log/mask -> HTTP {status}")
        data = self._parse_json(payload, "/api/log/mask")
        mask = data.get("mask")
        if mask != LOG_MASK:
            sys.stderr.write(
                f"[{now_iso()}] warning: device reports log mask {mask!r}, "
                f"wanted {LOG_MASK}\n")
            sys.stderr.flush()

    # ------------------------------------------------------------------ log

    @staticmethod
    def _seq_of(record) -> int:
        try:
            return int(record.get("seq", 0))
        except (TypeError, ValueError):
            return 0

    @staticmethod
    def _int(value, default: int) -> int:
        try:
            return int(value)
        except (TypeError, ValueError):
            return default

    @staticmethod
    def _line_level(text: str):
        match = LEVEL_RE.match(text)
        return match.group(1) if match else None

    def _recover_cursor(self, boot_count):
        """Read the tail of an existing log to resume without duplicates.

        Returns (last_header_boot_count, resume_seq).  resume_seq is None when
        the file cannot be trusted to belong to the same boot.
        """
        try:
            size = os.path.getsize(self.log_path)
        except OSError:
            return None, None
        if size <= 0:
            return None, None
        tail = min(size, 4 * 1024 * 1024)
        try:
            with open(self.log_path, "r", encoding="utf-8",
                      errors="surrogateescape", newline="") as fh:
                if size > tail:
                    fh.seek(size - tail)
                    text = fh.read()
                    nl = text.find("\n")
                    text = text[nl + 1:] if nl >= 0 else ""
                else:
                    text = fh.read()
        except OSError:
            return None, None

        found_seq = None
        last_header_boot = None
        for line in reversed(text.split("\n")):
            if line.startswith("=== device-log"):
                match = HEADER_BOOT_RE.search(line)
                header_boot = None
                if match:
                    try:
                        header_boot = int(match.group(1))
                    except ValueError:
                        header_boot = None
                if last_header_boot is None:
                    last_header_boot = header_boot
                if header_boot == boot_count:
                    if found_seq is not None:
                        return header_boot, found_seq
                    # Nothing written since this header; keep looking back
                    # through headers from the same boot.
                    continue
                return last_header_boot, None
            match = SEQ_RE.match(line)
            if match:
                try:
                    seq = int(match.group(1))
                except ValueError:
                    continue
                if found_seq is None or seq > found_seq:
                    found_seq = seq
        return last_header_boot, None

    def _seed(self) -> None:
        """Prime the cursor without losing the live window.

        The firmware's since=0 response contains only the 10+10 warning/error
        cache, not the live buffer (despite the API description).  Read the
        live window with since=1 as well, merge both windows by sequence, and
        advance the cursor to the newest sequence seen.
        """
        live_data = self._log_request(1)
        seed_data = self._log_request(0)

        merged = {}
        for data in (live_data, seed_data):
            for record in data.get("lines") or []:
                seq = self._seq_of(record)
                if seq > 0 and seq not in merged:
                    merged[seq] = str(record.get("line", ""))

        batch = [merged[seq] for seq in sorted(merged) if seq > self.last_seq]
        if merged:
            newest = max(merged)
            if newest > self.last_seq:
                self.last_seq = newest
        if batch:
            self._emit(batch)

    def _handle_sequence_reset(self, next_seq: int) -> None:
        """The device restarted: sequence went backwards.  Re-learn boot state,
        mark the reboot, and re-seed."""
        old_boot = self.boot_count
        old_seq = self.last_seq
        try:
            info = self.fetch_version()
        except (ConnectionLost, RequestTimeout):
            # The reconnect path will pick it up.  Seed on the next connect.
            self.last_seq = 0
            raise
        new_boot = info.get("boot_count")
        new_version = str(info.get("version", "?"))
        self.boot_count = new_boot
        self.version = new_version
        self._emit([f"=== reboot detected {now_iso()}: boot_count "
                    f"{old_boot} -> {new_boot}, version {new_version}, "
                    f"sequence {old_seq} -> {next_seq}; reseeding ==="])
        self.last_seq = 0
        self.set_mask()
        self._seed()
        self.take_snapshot()

    def _poll_logs(self):
        """Fetch live lines after the cursor.

        Returns (progressed, saw_alert).  Gap markers are written in place so
        the file shows exactly where the device live buffer lost lines.
        """
        if self.last_seq == 0:
            # Still at the start of a boot.  A since=0 poll would return only
            # the warning/error cache, so keep merging the live window until
            # the cursor advances.
            self._seed()
            return self.last_seq != 0, False

        old_last = self.last_seq
        data = self._log_request(self.last_seq)
        next_seq = self._int(data.get("next"), self.last_seq)
        truncated = bool(data.get("truncated")) or bool(data.get("gap"))

        if next_seq < self.last_seq:
            self._handle_sequence_reset(next_seq)
            return True, False

        records = data.get("lines") or []
        expected = self.last_seq + 1
        batch = []
        saw_alert = False
        gap_written = False

        for record in sorted(records, key=self._seq_of):
            seq = self._seq_of(record)
            if seq <= self.last_seq:
                continue
            if seq > expected:
                batch.append(f"[gap: lost sequence {expected}..{seq - 1}]")
                gap_written = True
            text = str(record.get("line", ""))
            batch.append(text)
            self.last_seq = seq
            if self._line_level(text) in ("E", "W"):
                saw_alert = True
            expected = seq + 1

        if truncated and next_seq > self.last_seq and not gap_written:
            batch.append(f"[gap: lost sequence {self.last_seq + 1}..{next_seq}]")
            gap_written = True

        if next_seq > self.last_seq:
            self.last_seq = next_seq

        if batch:
            self._emit(batch)

        progressed = bool(batch) or self.last_seq != old_last
        return progressed, saw_alert

    # ------------------------------------------------------------- snapshots

    def take_snapshot(self) -> bool:
        """Capture every snapshot endpoint as one JSONL record.

        A per-endpoint timeout/404 is recorded and the snapshot continues.  A
        lost connection discards the partial record and propagates so the
        reconnect path runs and a fresh snapshot is taken afterwards.
        """
        self.last_snapshot_time = time.monotonic()
        endpoints = {}
        for path in SNAPSHOT_ENDPOINTS:
            try:
                status, payload = self._request(
                    "GET", path, timeout=min(self.timeout, SNAPSHOT_TIMEOUT))
            except RequestTimeout as exc:
                endpoints[path] = {"error": f"timeout: {exc}"}
                continue
            if status != 200:
                entry = {"error": f"HTTP {status}"}
                raw = payload.decode("utf-8", "replace") if payload else ""
                if raw:
                    entry["raw"] = raw
                endpoints[path] = entry
                continue
            raw = payload.decode("utf-8", "surrogateescape")
            try:
                endpoints[path] = json.loads(raw)
            except ValueError as exc:
                endpoints[path] = {
                    "error": f"invalid JSON: {exc}",
                    "raw": raw,
                }

        payload_obj = {
            "host": self.host_label,
            "version": self.version,
            "boot_count": self.boot_count,
            "endpoints": endpoints,
        }
        signature = json.dumps(payload_obj, sort_keys=True,
                               separators=(",", ":"), ensure_ascii=True)
        if signature == self.last_snapshot_signature:
            return False
        record = {"ts": now_iso()}
        record.update(payload_obj)
        line = json.dumps(record, ensure_ascii=True, separators=(",", ":"))
        self.snapshot_fp.write(line + "\n")
        self.snapshot_fp.flush()
        self.last_snapshot_signature = signature
        return True

    # -------------------------------------------------------------- lifecycle

    def _handle_connect(self, info) -> None:
        version = str(info.get("version", "?"))
        boot_count = info.get("boot_count")
        uptime = info.get("uptime")
        ts = now_iso()

        self._emit([f"=== device-log {ts} host={self.host_label} "
                    f"version={version} boot_count={boot_count} "
                    f"uptime={uptime}s ==="])

        if self.boot_count is None:
            previous_boot, resume_seq = self._recover_cursor(boot_count)
            if resume_seq is not None:
                self.last_seq = resume_seq
                sys.stderr.write(
                    f"[{ts}] resuming from sequence {resume_seq} "
                    f"(boot_count {boot_count})\n")
                sys.stderr.flush()
            else:
                if previous_boot is not None and previous_boot != boot_count:
                    self._emit([f"=== reboot detected {ts}: boot_count "
                                f"{previous_boot} -> {boot_count}, version "
                                f"{version}; reseeding ==="])
                self.last_seq = 0
        elif boot_count != self.boot_count:
            self._emit([f"=== reboot detected {ts}: boot_count "
                        f"{self.boot_count} -> {boot_count}, version "
                        f"{version}; reseeding ==="])
            self.last_seq = 0
        # else: reconnect in the same boot, keep the in-memory cursor.

        self.boot_count = boot_count
        self.version = version
        self.set_mask()
        if self.last_seq == 0:
            self._seed()

        # Full snapshot on every connect.  Identical payloads are skipped.
        self.take_snapshot()
        self.last_version_check = time.monotonic()

    def connect(self) -> bool:
        self._close_conn()
        attempt = 0
        info = None
        while self.running:
            attempt_started = time.monotonic()
            try:
                info = self.fetch_version(
                    timeout=min(self.timeout, RECONNECT_DELAY))
                break
            except (ConnectionLost, RequestTimeout) as exc:
                attempt += 1
                sys.stderr.write(
                    f"[{now_iso()}] device {self.host_label} unreachable "
                    f"({exc}); retry {attempt} in {RECONNECT_DELAY:.0f}s\n")
                sys.stderr.flush()
                self._close_conn()
                elapsed = time.monotonic() - attempt_started
                if not self._wait(max(0.1, RECONNECT_DELAY - elapsed)):
                    return False
        if info is None or not self.running:
            return False
        try:
            self._handle_connect(info)
        except (ConnectionLost, RequestTimeout) as exc:
            sys.stderr.write(
                f"[{now_iso()}] connected to {self.host_label}, but setup "
                f"failed ({exc}); reconnecting\n")
            sys.stderr.flush()
            self._close_conn()
            self._wait(RECONNECT_DELAY)
            return False
        self.primed = True
        return True

    def _disconnect(self, message: str) -> None:
        sys.stderr.write(f"[{now_iso()}] {message}; reconnecting\n")
        sys.stderr.flush()
        self._close_conn()
        self.primed = False
        self.pending_alert_snapshot = False

    def _check_version(self) -> None:
        info = self.fetch_version()
        new_boot = info.get("boot_count")
        new_version = str(info.get("version", "?"))
        if self.boot_count is not None and new_boot != self.boot_count:
            old_boot = self.boot_count
            old_seq = self.last_seq
            self.boot_count = new_boot
            self.version = new_version
            self._emit([f"=== reboot detected {now_iso()}: boot_count "
                        f"{old_boot} -> {new_boot}, version {new_version}, "
                        f"sequence reset from {old_seq}; reseeding ==="])
            self.last_seq = 0
            self.set_mask()
            self._seed()
            self.take_snapshot()
        else:
            self.boot_count = new_boot
            self.version = new_version

    def run(self) -> None:
        self._open_files()
        while self.running:
            if not self.primed:
                if not self.connect():
                    if not self.running:
                        break
                    continue

            now = time.monotonic()
            if now - self.last_version_check >= VERSION_INTERVAL:
                try:
                    self._check_version()
                except (ConnectionLost, RequestTimeout) as exc:
                    self._disconnect(f"version check failed: {exc}")
                    continue
                self.last_version_check = time.monotonic()

            now = time.monotonic()
            snapshot_due = now - self.last_snapshot_time >= self.snapshot_interval
            alert_due = (self.pending_alert_snapshot and
                         now - self.last_snapshot_time >= ALERT_SNAPSHOT_DEBOUNCE)
            if snapshot_due or alert_due:
                self.pending_alert_snapshot = False
                try:
                    self.take_snapshot()
                except (ConnectionLost, RequestTimeout) as exc:
                    self._disconnect(f"snapshot failed: {exc}")
                    continue

            try:
                progressed, saw_alert = self._poll_logs()
            except (ConnectionLost, RequestTimeout) as exc:
                self._disconnect(f"log poll failed: {exc}")
                continue

            if saw_alert:
                if time.monotonic() - self.last_snapshot_time >= \
                        ALERT_SNAPSHOT_DEBOUNCE:
                    try:
                        self.take_snapshot()
                    except (ConnectionLost, RequestTimeout) as exc:
                        self._disconnect(f"alert snapshot failed: {exc}")
                        continue
                else:
                    self.pending_alert_snapshot = True

            if not progressed:
                if not self._wait(IDLE_SLEEP):
                    break


def parse_host(value: str, default_port: int):
    raw = value.strip()
    if "://" not in raw:
        raw = "http://" + raw
    parts = urlsplit(raw)
    if parts.scheme not in ("http", ""):
        raise ValueError("only plain HTTP is supported (the device API is http)")
    host = parts.hostname
    if not host:
        raise ValueError("no host given")
    port = parts.port if parts.port is not None else default_port
    return host, port


def read_pin_file(path: str) -> str:
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            pin = line.strip()
            if pin:
                return pin
    return ""


def build_parser(script_dir: str) -> argparse.ArgumentParser:
    default_log = os.path.join(script_dir, DEFAULT_LOG_NAME)
    default_snapshots = os.path.join(script_dir, DEFAULT_SNAPSHOT_NAME)
    parser = argparse.ArgumentParser(
        description=("Continuously capture the Vulpdex device log at debug "
                     "level and periodic debug snapshots."),
        epilog=(
            "Output files (defaults, next to this script):\n"
            f"  device log (device lines, exact text): {default_log}\n"
            f"  debug snapshots (JSON Lines):          {default_snapshots}\n"
            "\n"
            "Examples:\n"
            "  device_log_tail.py\n"
            "  device_log_tail.py --host vulpdex.local --pin 1234\n"
            "  device_log_tail.py --host 192.168.1.50:8080 "
            "--log-file /tmp/device.log\n"
            "\n"
            "mDNS names (.local) work when the operating system has an mDNS "
            "resolver (avahi/nss-mdns). No external packages are needed."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--host", default=DEFAULT_HOST,
        help=(f"device host/IP or mDNS name, optionally with :port or an "
              f"http:// prefix (default: {DEFAULT_HOST})"))
    parser.add_argument(
        "--port", type=int, default=DEFAULT_PORT,
        help=f"device HTTP port (default: {DEFAULT_PORT})")
    parser.add_argument(
        "--pin", default=None,
        help="device web PIN (sent as X-Vulpdex-Pin)")
    parser.add_argument(
        "--pin-file", default=None, metavar="PATH",
        help="read the web PIN from the first non-empty line of PATH")
    parser.add_argument(
        "--log-file", default=default_log, metavar="PATH",
        help=f"append device log lines here (default: {default_log})")
    parser.add_argument(
        "--snapshot-file", default=default_snapshots, metavar="PATH",
        help=f"append JSONL debug snapshots here (default: {default_snapshots})")
    parser.add_argument(
        "--timeout", type=float, default=DEFAULT_TIMEOUT, metavar="SECONDS",
        help=f"HTTP timeout per request (default: {DEFAULT_TIMEOUT:.0f})")
    parser.add_argument(
        "--snapshot-interval", type=float, default=SNAPSHOT_INTERVAL,
        metavar="SECONDS",
        help=(f"seconds between periodic snapshots "
              f"(default: {SNAPSHOT_INTERVAL:.0f})"))
    return parser


def main(argv=None) -> int:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    parser = build_parser(script_dir)
    args = parser.parse_args(argv)

    if args.pin and args.pin_file:
        parser.error("use either --pin or --pin-file, not both")
    if args.pin_file:
        try:
            args.pin = read_pin_file(args.pin_file)
        except OSError as exc:
            parser.error(f"cannot read --pin-file: {exc}")
        if not args.pin:
            parser.error("--pin-file contains no PIN")

    try:
        args.host, args.port = parse_host(args.host, args.port)
    except ValueError as exc:
        parser.error(str(exc))

    tailer = DeviceLogTailer(args)

    def on_signal(signum, frame):
        tailer.stop()

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    exit_code = 0
    try:
        tailer.run()
    except PinError as exc:
        sys.stderr.write(f"[{now_iso()}] {pin_hint(exc)}\n")
        sys.stderr.flush()
        exit_code = 2
    except KeyboardInterrupt:
        tailer.stop()
    except OSError as exc:
        sys.stderr.write(f"[{now_iso()}] I/O error: {exc}\n")
        sys.stderr.flush()
        exit_code = 1
    finally:
        tailer.close()
        sys.stderr.write(
            f"[{now_iso()}] stopped; log={tailer.log_path} "
            f"snapshots={tailer.snapshot_path}\n")
        sys.stderr.flush()
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
