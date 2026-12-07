#!/usr/bin/env python3
"""Exercise the startup singleton and payload-handover paths on the host.

The regular host smoke test starts one clean instance. This script covers the
cases that previously only happened on a real console:

* no instance on 7070 -> start normally and write the startup log;
* an unknown service on 7070 -> refuse to start;
* a compatible instance that accepts POST /api/replace -> take over;
* a pre-handover 0.3.x instance -> refuse, with an actionable log message.
"""

from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HOST = "127.0.0.1"
PORT = 7070
BASE = f"http://{HOST}:{PORT}"


def wait_port_free(timeout: float = 10.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection((HOST, PORT), timeout=0.2):
                pass
        except OSError:
            return
        time.sleep(0.1)
    raise RuntimeError(f"port {PORT} is still in use")


def wait_health(predicate, timeout: float = 10.0) -> dict:
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(BASE + "/api/health", timeout=0.5) as response:
                if response.status == 200:
                    data = json.loads(response.read())
                    if predicate(data):
                        return data
                    last = data
        except (OSError, urllib.error.URLError, json.JSONDecodeError):
            pass
        time.sleep(0.1)
    raise RuntimeError(f"health endpoint never matched; last={last!r}")


def start_app(binary: Path, work: Path, log: Path) -> subprocess.Popen:
    env = dict(os.environ)
    env["RNSF_DOWNLOAD_DIR"] = str(work / "downloads")
    env["RNSF_STARTUP_LOG"] = str(log)
    return subprocess.Popen(
        [str(binary)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        env=env,
    )


def stop_app(process: subprocess.Popen | None) -> None:
    if process is None or process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def read_log(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


class FakeState:
    def __init__(self, mode: str):
        self.mode = mode


class FakeHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def handle_error(self, *_args):
        pass

    def _send(self, code: int, body: str) -> None:
        data = body.encode("utf-8")
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        self.close_connection = True

    def do_GET(self) -> None:  # noqa: N802 - stdlib naming
        if self.path == "/api/health":
            if self.server.state.mode == "silent":
                time.sleep(3)
                self.close_connection = True
                return
            if self.server.state.mode == "other":
                self._send(200, '{"name":"SomeOtherService","status":"ok"}')
            else:
                self._send(200, '{"name":"RomNotSoFun","version":"0.3.0","status":"ok"}')
        else:
            self._send(404, '{"error":"not found"}')

    def do_POST(self) -> None:  # noqa: N802 - stdlib naming
        if self.path == "/api/replace" and self.server.state.mode == "handover":
            self._send(202, '{"status":"restarting"}')
            threading.Thread(target=self._stop_server, daemon=True).start()
            return
        self._send(404, '{"error":"not found"}')

    def _stop_server(self) -> None:
        self.server.shutdown()
        self.server.server_close()


class FakeServer:
    def __init__(self, mode: str):
        self.httpd = ThreadingHTTPServer((HOST, PORT), FakeHandler)
        self.httpd.state = FakeState(mode)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self) -> "FakeServer":
        self.thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=5)


def check_normal(binary: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="rnsf-singleton-") as raw:
        work = Path(raw)
        log = work / "startup.log"
        process = start_app(binary, work, log)
        try:
            health = wait_health(lambda data: bool(data.get("build_commit")))
            assert health["name"] == "RomNotSoFun", health
            assert health["version"] and isinstance(health["version"], str), health
            text = read_log(log)
            assert "bound port 7070" in text, text
            assert "listening on port 7070" in text, text
        finally:
            stop_app(process)


def check_unknown_service(binary: Path) -> None:
    with FakeServer("other"), tempfile.TemporaryDirectory(prefix="rnsf-singleton-") as raw:
        work = Path(raw)
        log = work / "startup.log"
        process = start_app(binary, work, log)
        try:
            code = process.wait(timeout=15)
            assert code == 2, code
            text = read_log(log)
            assert "owned by another service" in text, text
        finally:
            stop_app(process)


def check_handover(binary: Path) -> None:
    with FakeServer("handover"):
        with tempfile.TemporaryDirectory(prefix="rnsf-singleton-") as raw:
            work = Path(raw)
            log = work / "startup.log"
            process = start_app(binary, work, log)
            try:
                health = wait_health(lambda data: bool(data.get("build_commit")), timeout=15)
                assert health["name"] == "RomNotSoFun", health
                text = read_log(log)
                assert "accepted handover" in text, text
                assert "bound port 7070" in text, text
            finally:
                stop_app(process)


def check_legacy_refusal(binary: Path) -> None:
    with FakeServer("legacy"), tempfile.TemporaryDirectory(prefix="rnsf-singleton-") as raw:
        work = Path(raw)
        log = work / "startup.log"
        process = start_app(binary, work, log)
        try:
            code = process.wait(timeout=35)
            assert code == 2, code
            text = read_log(log)
            assert "predates safe handover" in text, text
            assert "did not become available" in text, text
        finally:
            stop_app(process)


def check_silent_listener(binary: Path) -> None:
    """A listener that accepts but never answers must not hang startup."""
    with FakeServer("silent"), tempfile.TemporaryDirectory(prefix="rnsf-singleton-") as raw:
        work = Path(raw)
        log = work / "startup.log"
        process = start_app(binary, work, log)
        try:
            code = process.wait(timeout=40)
            assert code == 2, code
            text = read_log(log)
            assert "did not answer a health check" in text, text
            assert "did not become available" in text, text
        finally:
            stop_app(process)


def main() -> int:
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host")
    if not binary.is_file():
        print(f"binary not found: {binary}", file=sys.stderr)
        return 1

    scenarios = [
        ("clean start", check_normal),
        ("unknown service on 7070", check_unknown_service),
        ("compatible handover", check_handover),
        ("pre-handover refusal", check_legacy_refusal),
        ("silent listener does not hang startup", check_silent_listener),
    ]

    for name, check in scenarios:
        print(f"singleton: {name}")
        wait_port_free()
        check(binary)

    print("Singleton/handover smoke test passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
