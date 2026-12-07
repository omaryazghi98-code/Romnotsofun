#!/usr/bin/env python3
"""Integration tests for safe background archive extraction."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path
import stat


def request_json(url: str, method: str = "GET", body: dict | None = None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"Content-Type": "application/json"} if body is not None else {}
    request = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(request, timeout=5) as response:
        raw = response.read()
        return response.status, json.loads(raw.decode("utf-8")) if raw else None


def wait_job(base: str, job_id: int, timeout: float = 15.0) -> dict:
    deadline = time.time() + timeout
    while time.time() < deadline:
        _, data = request_json(base + "/api/archive/jobs")
        for job in data["jobs"]:
            if job["id"] == job_id:
                if job["state"] in {"done", "error", "canceled"}:
                    return job
        time.sleep(0.1)
    raise AssertionError(f"archive job {job_id} did not finish")


def queue(base: str, path: Path) -> int:
    status, data = request_json(base + "/api/archive/extract", "POST", {"path": str(path)})
    assert status == 202, (status, data)
    return int(data["job_id"])


def main() -> int:
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host")
    if not binary.is_file():
        raise SystemExit(f"binary not found: {binary}")

    root = Path(tempfile.mkdtemp(prefix="rnsf-archive-"))
    outside = root.parent / (root.name + "-escape.txt")
    zip_path = root / "good.zip"
    tar_path = root / "bundle.tar.gz"
    traversal_path = root / "traversal.zip"
    nested_traversal_path = root / "nested-traversal.zip"
    symlink_path = root / "symlink.zip"

    try:
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("nested/rom.txt", "zip extraction works")
        with tarfile.open(tar_path, "w:gz") as archive:
            payload = b"tar extraction works"
            import io
            root_entry = tarfile.TarInfo("./")
            root_entry.type = tarfile.DIRTYPE
            archive.addfile(root_entry)
            item = tarfile.TarInfo("./folder/game.txt")
            item.size = len(payload)
            archive.addfile(item, io.BytesIO(payload))
        with zipfile.ZipFile(traversal_path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("../" + outside.name, "must never escape")
        with zipfile.ZipFile(nested_traversal_path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("safe/../" + outside.name, "nested traversal must be rejected")
        with zipfile.ZipFile(symlink_path, "w") as archive:
            item = zipfile.ZipInfo("link")
            item.create_system = 3
            item.external_attr = (stat.S_IFLNK | 0o777) << 16
            archive.writestr(item, "target")

        original_hashes = {p: p.read_bytes() for p in (zip_path, tar_path, traversal_path, nested_traversal_path, symlink_path)}
        env = dict(os.environ)
        env["RNSF_DOWNLOAD_DIR"] = str(root)
        env["RNSF_STARTUP_LOG"] = str(root / "startup.log")
        process = subprocess.Popen([str(binary.resolve())], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, env=env)
        base = "http://127.0.0.1:7070"
        try:
            for _ in range(80):
                if process.poll() is not None:
                    raise RuntimeError("host server exited before ready")
                try:
                    _, health = request_json(base + "/api/health")
                    if health["status"] == "ok":
                        break
                except (OSError, urllib.error.URLError):
                    time.sleep(0.1)
            else:
                raise RuntimeError("host server did not become ready")

            _, engine = request_json(base + "/api/archive/jobs")
            assert engine["available"] is True, engine
            assert engine["version"], engine
            assert engine["worker_started"] is False, engine

            job_id = queue(base, zip_path)
            job = wait_job(base, job_id)
            assert job["state"] == "done", job
            _, engine = request_json(base + "/api/archive/jobs")
            assert engine["worker_started"] is True, engine
            assert (root / "good_extracted" / "nested" / "rom.txt").read_text() == "zip extraction works"

            job = wait_job(base, queue(base, tar_path))
            assert job["state"] == "done", job
            assert (root / "bundle_extracted" / "folder" / "game.txt").read_text() == "tar extraction works"

            job = wait_job(base, queue(base, traversal_path))
            assert job["state"] == "error" and "unsafe" in (job["error"] or ""), job
            assert not outside.exists(), "ZIP path traversal escaped Downloads"

            job = wait_job(base, queue(base, nested_traversal_path))
            assert job["state"] == "error" and "unsafe" in (job["error"] or ""), job
            assert not outside.exists(), "nested ZIP path traversal escaped Downloads"

            job = wait_job(base, queue(base, symlink_path))
            assert job["state"] == "error" and "link" in (job["error"] or ""), job

            for path, content in original_hashes.items():
                assert path.read_bytes() == content, f"original archive was modified: {path}"

            assert not list(root.glob(".rnsf-extract-*.tmp")), "failed extraction left staging data"
            print("archive smoke: lazy worker, ZIP DEFLATE, TAR.GZ ./ normalization, traversal and symlink rejection passed")
            return 0
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=3)
    finally:
        shutil.rmtree(root, ignore_errors=True)
        try:
            outside.unlink()
        except FileNotFoundError:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
