#!/usr/bin/env python3
"""Small smoke test for the host dashboard server."""

from __future__ import annotations

import json
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path


def main() -> int:
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else "build/romnotsofun-host")
    process = subprocess.Popen([str(binary)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    base = "http://127.0.0.1:7070"
    try:
        ready = False
        for _ in range(40):
            try:
                with urllib.request.urlopen(base + "/api/health", timeout=0.5) as response:
                    payload = json.loads(response.read().decode("utf-8"))
                    assert payload["name"] == "RomNotSoFun"
                    assert payload["status"] == "ok"
                ready = True
                break
            except (OSError, urllib.error.URLError):
                time.sleep(0.1)
        if not ready:
            raise RuntimeError("server did not become ready")

        with urllib.request.urlopen(base + "/", timeout=2) as response:
            html = response.read().decode("utf-8")
            assert "RomNotSoFun" in html
            assert "Your library starts here" in html

        request = urllib.request.Request(base + "/", method="POST")
        try:
            urllib.request.urlopen(request, timeout=2)
            raise AssertionError("POST unexpectedly succeeded")
        except urllib.error.HTTPError as error:
            assert error.code == 405

        print("Host smoke test passed.")
        return 0
    finally:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=2)


if __name__ == "__main__":
    raise SystemExit(main())
