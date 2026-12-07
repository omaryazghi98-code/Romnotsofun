#!/usr/bin/env python3
"""Check required dashboard controls, unique IDs and inline JavaScript syntax."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
from collections import Counter
from html.parser import HTMLParser
from pathlib import Path

REQUIRED_IDS = {
    "app-version",
    "library-grid",
    "library-scan",
    "downloads-files-list",
    "downloads-files-search",
    "downloads-files-scan",
    "archive-engine-meta",
    "archive-jobs-list",
}


class DashboardParser(HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.ids: list[str] = []
        self.script_parts: list[str] = []
        self.in_inline_script = False
        self.inline_scripts = 0

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        attributes = dict(attrs)
        if attributes.get("id"):
            self.ids.append(attributes["id"] or "")
        if tag.lower() == "script" and not attributes.get("src"):
            self.in_inline_script = True
            self.inline_scripts += 1

    def handle_endtag(self, tag: str) -> None:
        if tag.lower() == "script":
            self.in_inline_script = False

    def handle_data(self, data: str) -> None:
        if self.in_inline_script:
            self.script_parts.append(data)


def main() -> int:
    import argparse

    parser = argparse.ArgumentParser()
    parser.add_argument("html", nargs="?", default="ui/index.html", type=Path)
    args = parser.parse_args()
    path = args.html.resolve()
    if not path.is_file():
        raise SystemExit(f"dashboard file not found: {path}")

    page = DashboardParser()
    page.feed(path.read_text(encoding="utf-8"))
    page.close()

    duplicates = sorted(key for key, count in Counter(page.ids).items() if count > 1)
    if duplicates:
        raise SystemExit("duplicate HTML IDs: " + ", ".join(duplicates))
    missing = sorted(REQUIRED_IDS.difference(page.ids))
    if missing:
        raise SystemExit("missing dashboard IDs: " + ", ".join(missing))
    if page.inline_scripts != 1:
        raise SystemExit(f"expected one inline script, found {page.inline_scripts}")

    node = shutil.which("node")
    if not node:
        raise SystemExit("Node.js is required for dashboard syntax validation")
    with tempfile.NamedTemporaryFile("w", suffix=".js", encoding="utf-8", delete=False) as handle:
        handle.write("".join(page.script_parts))
        script_path = Path(handle.name)
    try:
        result = subprocess.run([node, "--check", str(script_path)],
                                text=True, capture_output=True, check=False)
        if result.returncode:
            raise SystemExit(result.stderr.strip() or "invalid dashboard JavaScript")
    finally:
        script_path.unlink(missing_ok=True)

    print(f"dashboard smoke: {len(page.ids)} unique IDs; JavaScript syntax passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
