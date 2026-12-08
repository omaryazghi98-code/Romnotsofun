#!/usr/bin/env python3
"""Smoke test for the host dashboard server.

Covers the read-only routes plus the in-app download engine:
plain HTTP, redirects, chunked encoding, cancellation, queue conflicts,
filename sanitisation, and (when the binary reports HTTPS support)
certificate verification behaviour against a local TLS origin.
"""

from __future__ import annotations

import io
import base64
import json
import os
import select
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PAYLOAD = bytes(range(256)) * 40  # 10240 deterministic bytes
SLOW_TOTAL = 5_000_000
RANGES: list[tuple[str, str | None]] = []
RANGES_LOCK = threading.Lock()
PROXY_SEEN: list[tuple[str, str]] = []
PROXY_LOCK = threading.Lock()
PROXY_CREDENTIALS = base64.b64encode(b"testuser:testpass").decode("ascii")
NO_PROXY_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
_archive_buffer = io.BytesIO()
with zipfile.ZipFile(_archive_buffer, "w", compression=zipfile.ZIP_DEFLATED) as _archive:
    _archive.writestr("from-download/extracted.txt", "download-to-extract works")
ARCHIVE_PAYLOAD = _archive_buffer.getvalue()


class OriginHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):  # noqa: D102 - silence the origin server
        pass

    def handle_error(self, *_args):  # noqa: D102 - client cancels mid-stream
        pass

    def _send_body(self, status: int, body: bytes, extra: list[tuple[str, str]]) -> None:
        self.send_response(status)
        for key, value in extra:
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _range_start(self, total: int) -> int:
        """Return the first byte requested by a `Range: bytes=N-` header."""
        header = self.headers.get("Range")
        if not header or not header.startswith("bytes="):
            return 0
        first = header[len("bytes="):].split("-", 1)[0]
        if not first.isdigit():
            return 0
        start = int(first)
        return start if start < total else total

    def _send_ranged(self, body: bytes, content_type: str) -> None:
        total = len(body)
        start = self._range_start(total)
        if start >= total:
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{total}")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        piece = body[start:]
        if start:
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{total - 1}/{total}")
        else:
            self.send_response(200)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(piece)))
        self.end_headers()
        self.wfile.write(piece)

    def do_GET(self) -> None:  # noqa: N802 - stdlib naming
        try:
            with RANGES_LOCK:
                RANGES.append((self.path, self.headers.get("Range")))
            route = self.path.split("?", 1)[0]
            if route == "/file.bin":
                self._send_ranged(PAYLOAD, "application/octet-stream")
            elif route == "/archive.zip":
                self._send_body(200, ARCHIVE_PAYLOAD, [("Content-Type", "application/zip")])
            elif route == "/redirect":
                self._send_body(302, b"", [("Location", "/file.bin")])
            elif route == "/listing":
                # A stable listing page with a decoy and a signed file link.
                port = self.server.server_address[1]
                body = (
                    "<html><body>"
                    '<a href="https://romsfun.com/download/decoy/1">decoy</a>'
                    f'<a href="http://127.0.0.1:{port}/file.bin?e=1&amp;s=abc">dl</a>'
                    "</body></html>"
                ).encode()
                self._send_body(200, body, [("Content-Type", "text/html")])
            elif route == "/expiring":
                # The first link is stale (403); the next fetch hands out a
                # working one, which is what a re-resolved signature looks like.
                port = self.server.server_address[1]
                with RANGES_LOCK:
                    seen = sum(1 for path, _ in RANGES if path == "/expiring")
                target = "/stale.bin" if seen == 1 else "/file.bin"
                body = f'<a href="http://127.0.0.1:{port}{target}">dl</a>'.encode()
                self._send_body(200, body, [("Content-Type", "text/html")])
            elif route == "/stale.bin":
                self._send_body(403, b"Sorry, your request is invalid.",
                                [("Content-Type", "text/plain")])
            elif route == "/forbidden":
                # A stale signed link is refused with 403 by the file host.
                self._send_body(403, b"request is invalid\n", [("Content-Type", "text/plain")])
            elif route == "/chunked":
                self.send_response(200)
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Content-Type", "application/octet-stream")
                self.end_headers()
                for start in range(0, len(PAYLOAD), 3500):
                    piece = PAYLOAD[start:start + 3500]
                    self.wfile.write(b"%X\r\n" % len(piece) + piece + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
            elif route == "/slow":
                total = SLOW_TOTAL
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(total))
                self.end_headers()
                sent = 0
                chunk = bytes(65536)
                while sent < total:
                    piece = min(len(chunk), total - sent)
                    self.wfile.write(chunk[:piece])
                    sent += piece
                    time.sleep(0.05)
            elif route == "/slow-range":
                # Range-capable slow transfer used to kill the payload mid-flight.
                start = self._range_start(SLOW_TOTAL)
                remaining = SLOW_TOTAL - start
                if start:
                    self.send_response(206)
                    self.send_header(
                        "Content-Range", f"bytes {start}-{SLOW_TOTAL - 1}/{SLOW_TOTAL}"
                    )
                else:
                    self.send_response(200)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(remaining))
                self.end_headers()
                sent = 0
                chunk = bytes(65536)
                while sent < remaining:
                    piece = min(len(chunk), remaining - sent)
                    self.wfile.write(chunk[:piece])
                    self.wfile.flush()
                    sent += piece
                    time.sleep(0.02)
            else:
                self._send_body(404, b"not found\n", [])
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass


class ProxyHandler(BaseHTTPRequestHandler):
    """Minimal authenticated HTTP proxy: absolute-form GET + CONNECT tunnel."""

    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):  # noqa: D102 - silence the test proxy
        pass

    def _authorized(self) -> bool:
        header = self.headers.get("Proxy-Authorization", "")
        return header == "Basic " + PROXY_CREDENTIALS

    def _reject(self, status: int, reason: str) -> None:
        self.send_response(status, reason)
        if status == 407:
            self.send_header("Proxy-Authenticate", 'Basic realm="rnsf-test"')
        body = reason.encode("ascii")
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self) -> None:  # noqa: N802 - stdlib naming
        if not self._authorized():
            self._reject(407, "proxy authentication required")
            return
        with PROXY_LOCK:
            PROXY_SEEN.append(("GET", self.path))
        if not self.path.startswith("http://"):
            self._reject(400, "proxy expects an absolute http:// URL")
            return
        try:
            with NO_PROXY_OPENER.open(self.path, timeout=15) as upstream:
                body = upstream.read()
                self.send_response(upstream.status)
                for key, value in upstream.headers.items():
                    if key.lower() not in ("transfer-encoding", "connection",
                                           "content-length"):
                        self.send_header(key, value)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)
        except Exception:  # noqa: BLE001 - test helper reports a plain 502
            try:
                self._reject(502, "upstream fetch failed")
            except OSError:
                pass
            return
        self.close_connection = True

    def do_CONNECT(self) -> None:  # noqa: N802 - stdlib naming
        if not self._authorized():
            self._reject(407, "proxy authentication required")
            return
        with PROXY_LOCK:
            PROXY_SEEN.append(("CONNECT", self.path))
        host, _, port_text = self.path.rpartition(":")
        try:
            upstream = socket.create_connection((host, int(port_text)), timeout=15)
        except (OSError, ValueError):
            self._reject(502, "cannot reach tunnel target")
            return
        try:
            self.send_response(200, "Connection Established")
            self.send_header("Proxy-Agent", "rnsf-test-proxy")
            self.end_headers()
            self.wfile.flush()
            sockets = [self.connection, upstream]
            while True:
                ready, _, _ = select.select(sockets, [], [], 30)
                if not ready:
                    return
                for current in ready:
                    chunk = current.recv(65536)
                    if not chunk:
                        return
                    target = upstream if current is self.connection else self.connection
                    target.sendall(chunk)
        except OSError:
            pass
        finally:
            upstream.close()
            self.close_connection = True


def start_proxy() -> tuple[ThreadingHTTPServer, int]:
    server = ThreadingHTTPServer(("127.0.0.1", 0), ProxyHandler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, server.server_address[1]


def start_origin() -> tuple[ThreadingHTTPServer, int, int, Path | None]:
    """Start the plain-HTTP origin plus a TLS origin with a self-signed cert."""
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), OriginHandler)
    httpd.daemon_threads = True
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    cert_dir = Path(tempfile.mkdtemp(prefix="rnsf-cert-"))
    ca_cert = cert_dir / "ca.pem"
    ca_key = cert_dir / "ca.key"
    leaf_cert = cert_dir / "leaf.pem"
    leaf_key = cert_dir / "leaf.key"
    tls_enabled = True
    try:
        subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048",
                "-nodes", "-keyout", str(ca_key), "-out", str(ca_cert),
                "-days", "2", "-subj", "/CN=RNSF-Test-CA",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        subprocess.run(
            [
                "openssl", "req", "-newkey", "rsa:2048", "-nodes",
                "-keyout", str(leaf_key), "-out", str(cert_dir / "leaf.csr"),
                "-subj", "/CN=127.0.0.1",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        ext_file = cert_dir / "ext.cnf"
        ext_file.write_text("subjectAltName=IP:127.0.0.1\n", encoding="utf-8")
        subprocess.run(
            [
                "openssl", "x509", "-req",
                "-in", str(cert_dir / "leaf.csr"),
                "-CA", str(ca_cert), "-CAkey", str(ca_key),
                "-CAcreateserial", "-days", "2",
                "-out", str(leaf_cert), "-extfile", str(ext_file),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(leaf_cert), str(leaf_key))
        httpsd = ThreadingHTTPServer(("127.0.0.1", 0), OriginHandler)
        httpsd.daemon_threads = True
        httpsd.socket = context.wrap_socket(httpsd.socket, server_side=True)
        threading.Thread(target=httpsd.serve_forever, daemon=True).start()
        https_port = httpsd.server_address[1]
    except (OSError, subprocess.CalledProcessError, FileNotFoundError):
        tls_enabled = False
        https_port = 0
        httpsd = None  # type: ignore[assignment]

    return (
        httpsd if tls_enabled else httpd,  # keep a handle alive
        httpd.server_address[1],
        https_port,
        cert_dir if tls_enabled else None,
    )


def request_json(url: str, method: str = "GET", body: dict | None = None,
                 timeout: float = 5.0):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(request, timeout=timeout) as response:
        raw = response.read()
        if not raw:
            return response.status, None
        return response.status, json.loads(raw.decode("utf-8"))


def expect_error(url: str, method: str = "GET", body: dict | None = None) -> int:
    try:
        request_json(url, method=method, body=body)
    except urllib.error.HTTPError as error:
        return error.code
    raise AssertionError(f"{method} {url} unexpectedly succeeded")


class AppProcess:
    def __init__(self, env_extra: dict[str, str], download_dir: Path):
        env = dict(os.environ)
        env["RNSF_DOWNLOAD_DIR"] = str(download_dir)
        env["RNSF_STARTUP_LOG"] = str(download_dir / "startup.log")
        env["RNSF_JOB_JOURNAL"] = str(download_dir / "state" / "download-jobs.json")
        env.update(env_extra)
        self.process = subprocess.Popen(
            [sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        self.base = "http://127.0.0.1:7070"
        self.download_dir = download_dir
        self._wait_ready()

    def _wait_ready(self) -> None:
        for _ in range(60):
            if self.process.poll() is not None:
                raise RuntimeError("server process exited early")
            try:
                with urllib.request.urlopen(self.base + "/api/health", timeout=0.5) as response:
                    if response.status == 200:
                        return
            except (OSError, urllib.error.URLError):
                time.sleep(0.1)
        raise RuntimeError("server did not become ready")

    def stop(self) -> None:
        if self.process.poll() is not None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=3)

    def kill(self) -> None:
        """SIGKILL so no cleanup runs, simulating an abrupt payload exit."""
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=5)


def wait_for_archive_job(base: str, job_id: int, states: set[str],
                         timeout: float = 15.0) -> dict:
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        _, data = request_json(base + "/api/archive/jobs")
        for job in data["jobs"]:
            if job["id"] == job_id:
                last = job
                if job["state"] in states:
                    return job
        time.sleep(0.1)
    raise AssertionError(f"archive job {job_id} never reached {states}; last={last}")


def wait_for_job(job_id: int, states: set[str], timeout: float = 15.0) -> dict:
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        _, data = request_json(f"http://127.0.0.1:7070/api/downloads")
        for job in data["jobs"]:
            if job["id"] == job_id:
                last = job
                if job["state"] in states:
                    return job
        time.sleep(0.1)
    raise AssertionError(f"job {job_id} never reached {states}; last={last}")


def start_download(base: str, url: str, filename: str | None = None) -> dict:
    body: dict = {"url": url}
    if filename is not None:
        body["filename"] = filename
    status, data = request_json(base + "/api/downloads", method="POST", body=body)
    assert status == 201, status
    return data["job"]


def assert_payload(path: Path) -> None:
    assert path.is_file(), f"missing {path}"
    assert path.read_bytes() == PAYLOAD, f"content mismatch in {path}"


def phase_basic(app: AppProcess, http_port: int, https_port: int,
                tls_capable: bool) -> None:
    base = app.base

    # Health and dashboard.
    _, health = request_json(base + "/api/health")
    assert health["name"] == "RomNotSoFun"
    assert health["status"] == "ok"
    assert health["version"] and isinstance(health["version"], str), health
    assert health["downloads"] is True, health
    assert health["https"] is tls_capable
    assert health["archive_engine"] is True, health
    assert health["archive_worker"] is False, health
    assert health["build_commit"]

    # Library scanning is on-demand so HTTP becomes available before storage traversal.
    status, _ = request_json(base + "/api/library/scan", method="POST")
    assert status == 202, status

    # Read-only scanner sees the test volume, folder metadata and image formats.
    deadline = time.time() + 8
    library = None
    while time.time() < deadline:
        _, library = request_json(base + "/api/library")
        if not library["status"]["running"]:
            break
        time.sleep(0.05)
    assert library is not None and library["status"]["running"] is False, library
    assert library["status"]["item_count"] >= 2, library
    found = {item["format"]: item for item in library["items"]}
    assert found["folder"]["title"] == "Test Game", found
    assert found["folder"]["title_id"] == "CUSA12345", found
    assert "ffpfsc" in found, found
    download_formats = {item["format"] for item in library["items"]
                        if item["path"].startswith(str(app.download_dir) + "/")}
    assert "zip" in download_formats, download_formats
    assert "file" in download_formats, download_formats
    assert (app.download_dir / "pre-existing.zip").read_bytes() == b"old archive must remain untouched"
    _, storage = request_json(base + "/api/storage")
    assert storage["count"] == 1, storage
    assert storage["volumes"][0]["kind"] == "test", storage

    # A deliberate second scan is accepted and returns a consistent snapshot.
    status, _ = request_json(base + "/api/library/scan", method="POST")
    assert status == 202, status

    with urllib.request.urlopen(base + "/", timeout=2) as response:
        html = response.read().decode("utf-8")
    assert "RomNotSoFun" in html
    assert 'id="app-version"' in html
    assert 'id="library-scan"' in html
    assert 'id="storage-grid"' in html
    assert "Downloads" in html
    assert "Store" in html

    # Method and route discipline.
    assert expect_error(base + "/", method="POST") == 405
    assert expect_error(base + "/nope") == 404
    assert expect_error(base + "/api/health", method="DELETE") == 405
    assert expect_error(base + "/api/catalog", method="POST") == 405

    # List starts empty and reports the configured root.
    _, listing = request_json(base + "/api/downloads")
    assert listing["available"] is True, listing
    assert listing["root"] == str(app.download_dir), listing["root"]
    assert listing["https"] is tls_capable
    assert listing["jobs"] == []

    # Catalog endpoint serves the configured file.
    with urllib.request.urlopen(base + "/api/catalog", timeout=2) as response:
        catalog = json.loads(response.read().decode("utf-8"))
    assert catalog["name"] == "Test Catalog", catalog
    # The server passes the file through unmodified (the UI filters items).
    assert len(catalog["items"]) == 3, catalog

    # The store path: take an item from the catalog and download it.
    item = catalog["items"][0]
    job = start_download(base, item["url"], filename=item.get("file"))
    job = wait_for_job(job["id"], {"done"})
    assert job["filename"] == "store-copy.bin", job["filename"]
    assert_payload(app.download_dir / "store-copy.bin")

    # Request validation.
    assert expect_error(base + "/api/downloads", method="POST", body={}) == 400
    assert expect_error(
        base + "/api/downloads", method="POST", body={"url": "ftp://x/y"}
    ) == 400

    origin = f"http://127.0.0.1:{http_port}"

    # Plain download with automatic filename derivation.
    job = start_download(base, origin + "/file.bin")
    job = wait_for_job(job["id"], {"done"})
    assert job["bytes_done"] == len(PAYLOAD)
    assert job["bytes_total"] == len(PAYLOAD)
    assert job["filename"] == "file.bin"
    assert job["tls"] is None
    assert_payload(app.download_dir / "file.bin")

    # A completed download can be sent directly to the multi-format extractor
    # without first rescanning the Downloads inventory.
    archive_download = start_download(base, origin + "/archive.zip",
                                      filename="archive-from-download.zip")
    archive_download = wait_for_job(archive_download["id"], {"done"})
    status, extraction = request_json(
        base + f"/api/downloads/{archive_download['id']}/extract", method="POST"
    )
    assert status == 202, extraction
    archive_job = wait_for_archive_job(base, extraction["archive_job_id"], {"done"})
    assert archive_job["state"] == "done", archive_job
    assert (app.download_dir / "archive-from-download_extracted" /
            "from-download" / "extracted.txt").read_text() == "download-to-extract works"

    # Redirect following.
    job = start_download(base, origin + "/redirect")
    job = wait_for_job(job["id"], {"done"})
    assert job["bytes_done"] == len(PAYLOAD)
    assert_payload(app.download_dir / job["filename"])

    # Chunked transfer encoding.
    job = start_download(base, origin + "/chunked")
    job = wait_for_job(job["id"], {"done"})
    assert job["bytes_done"] == len(PAYLOAD)
    assert job["filename"] == "chunked", job["filename"]
    assert_payload(app.download_dir / "chunked")

    # A refused link reports the status and says a fresh link is needed.
    job = start_download(base, origin + "/forbidden")
    job = wait_for_job(job["id"], {"error"}, timeout=15)
    assert job["error"] and "403" in job["error"] and "re-resolve" in job["error"], job
    status, _ = request_json(base + f"/api/downloads/{job['id']}", method="DELETE")
    assert status == 204

    # Filename sanitisation: path traversal is stripped.
    job = start_download(base, origin + "/file.bin", filename="../evil.txt")
    job = wait_for_job(job["id"], {"done"})
    assert job["filename"] == "evil.txt", job["filename"]
    assert_payload(app.download_dir / "evil.txt")

    # A second copy of file.bin must not clobber the first.
    assert_payload(app.download_dir / "file.bin")

    # Cancellation of a slow transfer, with conflict checks while active.
    slow = start_download(base, origin + "/slow")
    wait_for_job(slow["id"], {"running"}, timeout=5)
    assert expect_error(
        base + f"/api/downloads/{slow['id']}/extract", method="POST"
    ) == 409
    assert expect_error(base + "/api/replace", method="POST") == 409
    assert expect_error(
        base + f"/api/downloads/{slow['id']}", method="DELETE"
    ) == 409
    status, _ = request_json(
        base + f"/api/downloads/{slow['id']}/cancel", method="POST"
    )
    assert status == 200
    job = wait_for_job(slow["id"], {"canceled"}, timeout=10)
    assert job["error"] is None
    assert not any(p.suffix == ".part" for p in app.download_dir.iterdir()), \
        "partial file left behind after cancel"
    status, _ = request_json(
        base + f"/api/downloads/{slow['id']}", method="DELETE"
    )
    assert status == 204
    _, listing = request_json(base + "/api/downloads")
    assert all(item["id"] != slow["id"] for item in listing["jobs"])

    # Unknown download id.
    assert expect_error(
        base + "/api/downloads/999999/cancel", method="POST"
    ) == 404

    if tls_capable and https_port:
        # A self-signed origin must fail strict verification.
        job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin")
        job = wait_for_job(job["id"], {"error"}, timeout=15)
        assert "verif" in job["error"].lower(), job["error"]
        assert job["tls"] is False
    elif not tls_capable:
        # Builds without mbedTLS must refuse https URLs up front.
        assert expect_error(
            base + "/api/downloads", method="POST",
            body={"url": "https://example.com/file.bin"},
        ) == 400


def phase_insecure_https(app: AppProcess, https_port: int, tls_capable: bool) -> None:
    if not (tls_capable and https_port):
        return
    base = app.base
    job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin")
    job = wait_for_job(job["id"], {"done"}, timeout=15)
    assert job["tls"] is False
    assert job["tls_note"] and "INSECURE" in job["tls_note"], job["tls_note"]
    assert job["bytes_done"] == len(PAYLOAD)
    assert_payload(app.download_dir / job["filename"])


def phase_no_ca(app: AppProcess, https_port: int, tls_capable: bool) -> None:
    base = app.base
    # No RNSF_CATALOG_FILE and no catalog.json on disk -> honest404.
    assert expect_error(base + "/api/catalog") == 404
    if not (tls_capable and https_port):
        return
    job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin")
    job = wait_for_job(job["id"], {"done"}, timeout=15)
    assert job["tls"] is False
    assert job["tls_note"] and "RNSF_CA_BUNDLE=none" in job["tls_note"], \
        job["tls_note"]
    assert_payload(app.download_dir / job["filename"])


def phase_verified_https(app: AppProcess, https_port: int,
                         cert_dir: Path | None, tls_capable: bool) -> None:
    if not (tls_capable and https_port and cert_dir is not None):
        return
    base = app.base
    ca_cert = cert_dir / "ca.pem"
    job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin")
    job = wait_for_job(job["id"], {"done"}, timeout=15)
    assert job["tls"] is True, job
    assert not job["tls_note"], job["tls_note"]
    assert job["bytes_done"] == len(PAYLOAD)
    assert_payload(app.download_dir / job["filename"])


def phase_listing_page(download_root: Path, http_port: int) -> None:
    """A listing page is resolved to its file link, and re-resolved when stale."""
    base = "http://127.0.0.1:7070"
    origin = f"http://127.0.0.1:{http_port}"
    app = AppProcess({"RNSF_LINK_PAGE_HOSTS": "127.0.0.1"}, download_root)
    try:
        RANGES.clear()
        job = start_download(base, origin + "/listing", filename="from-listing.bin")
        job = wait_for_job(job["id"], {"done"}, timeout=20)
        assert job["bytes_done"] == len(PAYLOAD), job
        assert_payload(download_root / "from-listing.bin")
        with RANGES_LOCK:
            paths = [path for path, _ in RANGES]
        assert any(path.startswith("/file.bin?e=1&s=abc") for path in paths), paths

        # A refused (expired) link is resolved again from the page and retried.
        RANGES.clear()
        job = start_download(base, origin + "/expiring", filename="refreshed.bin")
        job = wait_for_job(job["id"], {"done"}, timeout=20)
        assert job["error"] is None, job
        assert_payload(download_root / "refreshed.bin")
        with RANGES_LOCK:
            paths = [path for path, _ in RANGES]
        assert paths.count("/expiring") >= 2, paths
        assert "/stale.bin" in paths, paths
    finally:
        app.stop()


def phase_journal_resume(download_root: Path, http_port: int) -> None:
    """A pre-seeded journal plus `.part` must resume with HTTP Range."""
    base = "http://127.0.0.1:7070"
    origin = f"http://127.0.0.1:{http_port}"
    offset = 4096
    journal = download_root / "state" / "download-jobs.json"
    journal.parent.mkdir(parents=True, exist_ok=True)
    (download_root / "resumed.bin.part").write_bytes(PAYLOAD[:offset])
    journal.write_text(
        json.dumps({
            "version": 1,
            "next_id": 8,
            "jobs": [{
                "id": 7,
                "state": "queued",
                "url": origin + "/file.bin",
                "filename": "resumed.bin",
                "part": "resumed.bin.part",
                "bytes_done": offset,
                "bytes_total": len(PAYLOAD),
                "tls": -1,
                "resumed_from": 0,
                "created_at": 1700000000,
                "finished_at": 0,
                "tls_note": "",
                "error": "",
            }],
        }),
        encoding="utf-8",
    )
    RANGES.clear()

    app = AppProcess({}, download_root)
    try:
        job = wait_for_job(7, {"done"}, timeout=20)
        assert job["resumed_from"] == offset, job
        assert job["bytes_done"] == len(PAYLOAD), job
        assert job["bytes_total"] == len(PAYLOAD), job
        assert (download_root / "resumed.bin").read_bytes() == PAYLOAD
        assert not (download_root / "resumed.bin.part").exists()
        with RANGES_LOCK:
            ranges = list(RANGES)
        assert ("/file.bin", f"bytes={offset}-") in ranges, ranges
    finally:
        app.stop()

    # The finished job is still on disk after another payload restart.
    app = AppProcess({}, download_root)
    try:
        _, listing = request_json(base + "/api/downloads")
        restored = [item for item in listing["jobs"] if item["id"] == 7]
        assert restored and restored[0]["state"] == "done", listing
    finally:
        app.stop()


def phase_complete_partial(download_root: Path, http_port: int) -> None:
    """A `.part` that already holds every byte is promoted via 416, not refetched."""
    origin = f"http://127.0.0.1:{http_port}"
    journal = download_root / "state" / "download-jobs.json"
    (download_root / "complete.bin.part").write_bytes(PAYLOAD)
    journal.write_text(
        json.dumps({
            "version": 1,
            "next_id": 12,
            "jobs": [{
                "id": 11,
                "state": "running",
                "url": origin + "/file.bin",
                "filename": "complete.bin",
                "part": "complete.bin.part",
                "bytes_done": len(PAYLOAD),
                "bytes_total": len(PAYLOAD),
                "tls": -1,
                "resumed_from": 0,
                "created_at": 1700000000,
                "finished_at": 0,
                "tls_note": "",
                "error": "",
            }],
        }),
        encoding="utf-8",
    )
    RANGES.clear()

    app = AppProcess({}, download_root)
    try:
        job = wait_for_job(11, {"done"}, timeout=20)
        assert job["resumed_from"] == len(PAYLOAD), job
        assert job["bytes_done"] == len(PAYLOAD), job
        assert (download_root / "complete.bin").read_bytes() == PAYLOAD
        assert not (download_root / "complete.bin.part").exists()
        with RANGES_LOCK:
            ranges = list(RANGES)
        assert ("/file.bin", f"bytes={len(PAYLOAD)}-") in ranges, ranges
    finally:
        app.stop()


def phase_kill_resume(download_root: Path, http_port: int) -> None:
    """SIGKILL mid-transfer; the restarted payload resumes from the `.part`."""
    base = "http://127.0.0.1:7070"
    origin = f"http://127.0.0.1:{http_port}"
    part = download_root / "slow-range.part"
    final = download_root / "slow-range"
    RANGES.clear()

    app = AppProcess({}, download_root)
    try:
        job_id = start_download(base, origin + "/slow-range")["id"]
        deadline = time.time() + 15
        while time.time() < deadline:
            if part.is_file() and part.stat().st_size > 0:
                break
            time.sleep(0.02)
        else:
            raise AssertionError("slow download never staged a partial file")
        app.kill()
        offset = part.stat().st_size
        assert 0 < offset < SLOW_TOTAL, offset
    finally:
        app.stop()

    app = AppProcess({}, download_root)
    try:
        job = wait_for_job(job_id, {"done"}, timeout=45)
        assert job["resumed_from"] == offset, (job, offset)
        assert job["bytes_done"] == SLOW_TOTAL, job
        assert job["bytes_total"] == SLOW_TOTAL, job
        assert final.is_file() and final.stat().st_size == SLOW_TOTAL
        assert not part.exists()
        with RANGES_LOCK:
            ranges = list(RANGES)
        assert any(path == "/slow-range" and header == f"bytes={offset}-"
                   for path, header in ranges), (ranges, offset)
    finally:
        app.stop()


def phase_proxy(http_port: int, https_port: int, cert_dir: Path | None,
                tls_capable: bool, proxy_port: int) -> None:
    """Downloads use an authenticated HTTP proxy (GET and CONNECT) and persist."""
    base = "http://127.0.0.1:7070"
    origin = f"http://127.0.0.1:{http_port}"
    download_root = Path(tempfile.mkdtemp(prefix="rnsf-proxy-dl-"))
    env = ({"RNSF_CA_BUNDLE": str(cert_dir / "ca.pem")}
           if tls_capable and cert_dir is not None else {})
    spec = f"http://testuser:testpass@127.0.0.1:{proxy_port}"
    app = AppProcess(env, download_root)
    try:
        status, info = request_json(base + "/api/downloads/proxy",
                                    method="POST", body={"proxy": spec})
        assert status == 200, info
        assert info["count"] == 1, info
        assert info["proxies"][0]["host"] == "127.0.0.1", info
        assert info["proxies"][0]["port"] == str(proxy_port), info
        assert info["proxies"][0]["auth"] is True, info

        # Unsupported or malformed specs are rejected without changing the pool.
        assert expect_error(base + "/api/downloads/proxy", method="POST",
                            body={"proxy": "socks5://127.0.0.1:1080"}) == 400
        assert expect_error(base + "/api/downloads/proxy", method="POST",
                            body={"proxy": "not-a-proxy"}) == 400
        _, info = request_json(base + "/api/downloads/proxy")
        assert info["count"] == 1, info

        # Plain HTTP is forwarded in absolute-form with Proxy-Authorization.
        with PROXY_LOCK:
            PROXY_SEEN.clear()
        job = start_download(base, origin + "/file.bin", filename="proxy-plain.bin")
        job = wait_for_job(job["id"], {"done"}, timeout=20)
        assert job["error"] is None, job
        assert_payload(download_root / "proxy-plain.bin")
        with PROXY_LOCK:
            seen = list(PROXY_SEEN)
        assert ("GET", f"http://127.0.0.1:{http_port}/file.bin") in seen, seen

        # HTTPS is tunnelled through CONNECT, keeping certificate verification.
        if tls_capable and https_port and cert_dir is not None:
            with PROXY_LOCK:
                PROXY_SEEN.clear()
            job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin",
                                 filename="proxy-tls.bin")
            job = wait_for_job(job["id"], {"done"}, timeout=20)
            assert job["tls"] is True, job
            assert_payload(download_root / "proxy-tls.bin")
            with PROXY_LOCK:
                seen = list(PROXY_SEEN)
            assert ("CONNECT", f"127.0.0.1:{https_port}") in seen, seen

            # A proxy that demands auth rejects an unauthenticated pool entry.
            status, _ = request_json(
                base + "/api/downloads/proxy", method="POST",
                body={"proxy": f"127.0.0.1:{proxy_port}"},
            )
            assert status == 200
            job = start_download(base, f"https://127.0.0.1:{https_port}/file.bin",
                                 filename="proxy-noauth.bin")
            job = wait_for_job(job["id"], {"error"}, timeout=20)
            assert job["error"] and "407" in job["error"], job

            # Restore the authenticated entry so the persistence check sees it.
            status, info = request_json(base + "/api/downloads/proxy",
                                        method="POST", body={"proxy": spec})
            assert status == 200 and info["count"] == 1, info
    finally:
        app.stop()

    # The proxy setting survives a payload restart.
    app = AppProcess(env, download_root)
    try:
        _, info = request_json(base + "/api/downloads/proxy")
        assert info["count"] == 1 and info["proxies"][0]["auth"] is True, info
        status, info = request_json(base + "/api/downloads/proxy",
                                    method="POST", body={"proxy": "direct"})
        assert status == 200 and info["count"] == 0, info
    finally:
        app.stop()
        shutil.rmtree(download_root, ignore_errors=True)


def main() -> int:
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host")
    if not binary.is_file():
        print(f"binary not found: {binary}", file=sys.stderr)
        return 1

    origin_handle, http_port, https_port, cert_dir = start_origin()
    proxy_handle, proxy_port = start_proxy()
    download_root = Path(tempfile.mkdtemp(prefix="rnsf-dl-"))
    (download_root / "pre-existing.zip").write_bytes(b"old archive must remain untouched")
    nested_downloads = download_root / "nested" / "folder"
    nested_downloads.mkdir(parents=True)
    (nested_downloads / "mystery.dat").write_bytes(b"unknown extension indexed from Downloads")
    catalog_dir = Path(tempfile.mkdtemp(prefix="rnsf-cat-"))
    catalog_path = catalog_dir / "catalog.json"
    catalog_path.write_text(
        json.dumps({
            "name": "Test Catalog",
            "version": 1,
            "items": [
                {
                    "title": "Store Item One",
                    "url": f"http://127.0.0.1:{http_port}/file.bin",
                    "platform": "PS5",
                    "genre": "Test",
                    "size": len(PAYLOAD),
                    "cover": "",
                    "file": "store-copy.bin",
                },
                {
                    "title": "Store Item Two",
                    "url": f"http://127.0.0.1:{http_port}/chunked",
                    "platform": "PS4",
                    "genre": "Test",
                    "size": len(PAYLOAD),
                },
                {"url": "http://127.0.0.1:%d/missing" % http_port},
            ],
        }),
        encoding="utf-8",
    )
    scan_root = Path(tempfile.mkdtemp(prefix="rnsf-scan-"))
    game_dir = scan_root / "Test Game"
    (game_dir / "sce_sys").mkdir(parents=True)
    (game_dir / "sce_sys" / "param.json").write_text(
        json.dumps({"titleId": "CUSA12345", "titleName": "Test Game"}),
        encoding="utf-8",
    )
    (game_dir / "eboot.bin").write_bytes(b"test")
    (scan_root / "backup.ffpfsc").write_bytes(b"read-only-test-container")

    tls_capable = False

    try:
        # Phase A: strict TLS verification, all plain-HTTP behaviour.
        print("phase A: dashboard + plain HTTP + strict TLS checks")
        app = AppProcess({"RNSF_CATALOG_FILE": str(catalog_path),
                          "RNSF_SCAN_ROOTS": str(scan_root)},
                         download_root)
        try:
            _, health = request_json(app.base + "/api/health")
            tls_capable = bool(health["https"])
            if tls_capable and not https_port:
                print("warning: binary supports HTTPS but the TLS origin "
                      "(openssl) was unavailable; TLS checks skipped")
            phase_basic(app, http_port, https_port, tls_capable)

            # Sending a second ELF replaces the running instance instead of
            # leaving two processes competing for port 7070.
            old_app = app
            app = AppProcess({"RNSF_SCAN_ROOTS": str(scan_root)}, download_root)
            old_app.process.wait(timeout=5)
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    _, new_health = request_json(app.base + "/api/health")
                    if new_health["name"] == "RomNotSoFun":
                        break
                except (OSError, urllib.error.URLError):
                    time.sleep(0.1)
            else:
                raise AssertionError("new payload did not take over port 7070")
            assert old_app.process.poll() is not None
        finally:
            app.stop()

        # Phase B: RNSF_TLS_INSECURE=1 allows the self-signed origin.
        if tls_capable:
            print("phase B: HTTPS with RNSF_TLS_INSECURE=1")
            app = AppProcess({"RNSF_TLS_INSECURE": "1"}, download_root)
            try:
                phase_insecure_https(app, https_port, tls_capable)
            finally:
                app.stop()

            # Phase C: no CA bundle at all -> allowed with an explicit note.
            print("phase C: HTTPS with no CA bundle")
            app = AppProcess({"RNSF_CA_BUNDLE": "none"}, download_root)
            try:
                phase_no_ca(app, https_port, tls_capable)
            finally:
                app.stop()

            # Phase D: a trusted CA bundle verifies the chain successfully.
            if cert_dir is not None:
                print("phase D: HTTPS with a trusted CA bundle")
                app = AppProcess(
                    {"RNSF_CA_BUNDLE": str(cert_dir / "ca.pem")}, download_root
                )
                try:
                    phase_verified_https(app, https_port, cert_dir, tls_capable)
                finally:
                    app.stop()

        # Catalog validation: non-JSON content is rejected with400.
        print("phase E: malformed catalog rejected")
        bad_catalog = catalog_dir / "bad.json"
        bad_catalog.write_text("definitely not json", encoding="utf-8")
        app = AppProcess({"RNSF_CATALOG_FILE": str(bad_catalog)}, download_root)
        try:
            assert expect_error(app.base + "/api/catalog") == 400
        finally:
            app.stop()

        # Durable job journal: queued/running jobs survive a restart and
        # continue an interrupted transfer with HTTP Range.
        print("phase F: journal restore + Range resume")
        phase_journal_resume(download_root, http_port)

        print("phase G: fully staged .part promoted via 416")
        phase_complete_partial(download_root, http_port)

        print("phase H: SIGKILL mid-transfer, resume after restart")
        phase_kill_resume(download_root, http_port)

        print("phase I: listing page resolves a fresh file link")
        phase_listing_page(download_root, http_port)

        print("phase J: authenticated download proxy (GET + CONNECT) and persistence")
        phase_proxy(http_port, https_port, cert_dir, tls_capable, proxy_port)

        print("Host smoke test passed.")
        return 0
    finally:
        origin_handle.shutdown()
        proxy_handle.shutdown()
        shutil.rmtree(download_root, ignore_errors=True)
        shutil.rmtree(catalog_dir, ignore_errors=True)
        shutil.rmtree(scan_root, ignore_errors=True)
        if cert_dir is not None:
            shutil.rmtree(cert_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
