#!/usr/bin/env python3
"""Smoke test for the host dashboard server.

Covers the read-only routes plus the in-app download engine:
plain HTTP, redirects, chunked encoding, cancellation, queue conflicts,
filename sanitisation, and (when the binary reports HTTPS support)
certificate verification behaviour against a local TLS origin.
"""

from __future__ import annotations

import io
import json
import os
import shutil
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

    def do_GET(self) -> None:  # noqa: N802 - stdlib naming
        try:
            if self.path == "/file.bin":
                self._send_body(200, PAYLOAD, [("Content-Type", "application/octet-stream")])
            elif self.path == "/archive.zip":
                self._send_body(200, ARCHIVE_PAYLOAD, [("Content-Type", "application/zip")])
            elif self.path == "/redirect":
                self._send_body(302, b"", [("Location", "/file.bin")])
            elif self.path == "/chunked":
                self.send_response(200)
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Content-Type", "application/octet-stream")
                self.end_headers()
                for start in range(0, len(PAYLOAD), 3500):
                    piece = PAYLOAD[start:start + 3500]
                    self.wfile.write(b"%X\r\n" % len(piece) + piece + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
            elif self.path == "/slow":
                total = 5_000_000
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
            else:
                self._send_body(404, b"not found\n", [])
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass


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


def main() -> int:
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host")
    if not binary.is_file():
        print(f"binary not found: {binary}", file=sys.stderr)
        return 1

    origin_handle, http_port, https_port, cert_dir = start_origin()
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

        print("Host smoke test passed.")
        return 0
    finally:
        origin_handle.shutdown()
        shutil.rmtree(download_root, ignore_errors=True)
        shutil.rmtree(catalog_dir, ignore_errors=True)
        shutil.rmtree(scan_root, ignore_errors=True)
        if cert_dir is not None:
            shutil.rmtree(cert_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
