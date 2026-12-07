#!/usr/bin/env python3
"""Build a local RomNotSoFun metadata catalogue from saved HTML or URL lists.

This tool deliberately does not crawl RomsFun, resolve download links, bypass
Cloudflare, or fetch game files. Supply pages saved manually in a browser or a
text file containing listing URLs. The resulting entries are metadata-only.
"""
from __future__ import annotations
import argparse
from datetime import datetime, timezone
from html.parser import HTMLParser
import hashlib
import json
from pathlib import Path
import re
import sys
from urllib.parse import urlparse, urlunparse

ALLOWED_HOSTS = {"romsfun.com", "www.romsfun.com"}
TEXT_SUFFIXES = {".txt", ".urls"}
HTML_SUFFIXES = {".html", ".htm"}

def normalize_source_url(value: str) -> str | None:
    parsed = urlparse((value or "").strip())
    host = (parsed.hostname or "").lower()
    if parsed.scheme not in {"http", "https"} or host not in ALLOWED_HOSTS:
        return None
    clean = parsed._replace(scheme="https", netloc="romsfun.com", fragment="", query="")
    path = clean.path or "/"
    last_segment = path.rstrip("/").rsplit("/", 1)[-1]
    if path != "/" and not path.endswith("/") and "." not in last_segment:
        path += "/"
    return urlunparse(clean._replace(path=path))

def title_from_url(url: str) -> str:
    slug = urlparse(url).path.rstrip("/").split("/")[-1]
    title = re.sub(r"[-_]+", " ", slug)
    title = re.sub(r"\s+", " ", title).strip()
    return title.title() if title else "Untitled game"

def clean_text(value: object) -> str | None:
    if not isinstance(value, str):
        return None
    value = re.sub(r"\s+", " ", value).strip()
    return value or None

def first_value(value: object) -> str | None:
    if isinstance(value, list):
        for item in value:
            result = first_value(item)
            if result:
                return result
        return None
    if isinstance(value, dict):
        return clean_text(value.get("url") or value.get("name"))
    return clean_text(value)

class GamePageParser(HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.meta: dict[str, str] = {}
        self.canonical: str | None = None
        self.title_parts: list[str] = []
        self.in_title = False
        self.in_json_ld = False
        self.json_buffer = ""
        self.json_ld: list[object] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        values = {key.lower(): value for key, value in attrs if value is not None}
        if tag.lower() == "title":
            self.in_title = True
        if tag.lower() == "meta":
            key = (values.get("property") or values.get("name") or values.get("itemprop") or "").lower()
            content = values.get("content")
            if key and content:
                self.meta[key] = content.strip()
        if tag.lower() == "link" and "canonical" in (values.get("rel") or "").lower().split():
            self.canonical = values.get("href")
        if tag.lower() == "script" and "ld+json" in (values.get("type") or "").lower():
            self.in_json_ld = True
            self.json_buffer = ""

    def handle_endtag(self, tag: str) -> None:
        if tag.lower() == "title":
            self.in_title = False
        if tag.lower() == "script" and self.in_json_ld:
            self.in_json_ld = False
            try:
                decoded = json.loads(self.json_buffer.strip())
                self.json_ld.extend(decoded if isinstance(decoded, list) else [decoded])
            except json.JSONDecodeError:
                pass

    def handle_data(self, data: str) -> None:
        if self.in_title:
            self.title_parts.append(data)
        if self.in_json_ld:
            self.json_buffer += data

    def handle_startendtag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        self.handle_starttag(tag, attrs)
        self.handle_endtag(tag)


def walk_json_ld(value: object):
    if isinstance(value, dict):
        yield value
        if "@graph" in value:
            yield from walk_json_ld(value["@graph"])
    elif isinstance(value, list):
        for item in value:
            yield from walk_json_ld(item)

def json_ld_fields(parser: GamePageParser) -> dict[str, str]:
    result: dict[str, str] = {}
    for root in parser.json_ld:
        for item in walk_json_ld(root):
            if not isinstance(item, dict):
                continue
            kinds = item.get("@type", [])
            if isinstance(kinds, str):
                kinds = [kinds]
            if not any(str(kind).lower() in {"video game", "videogame", "product", "software application"} for kind in kinds):
                continue
            mapping = {
                "title": first_value(item.get("name")),
                "description": first_value(item.get("description")),
                "cover": first_value(item.get("image")),
                "release_date": first_value(item.get("datePublished")),
                "genre": first_value(item.get("genre")),
                "publisher": first_value(item.get("publisher")),
                "developer": first_value(item.get("author") or item.get("creator")),
                "platform": first_value(item.get("gamePlatform") or item.get("operatingSystem")),
            }
            for key, value in mapping.items():
                if value and key not in result:
                    result[key] = value
    return result

def make_record(source_url: str, title: str, platform: str | None, region: str | None, **metadata: str | None) -> dict:
    stable = hashlib.sha256(source_url.encode("utf-8")).hexdigest()[:16]
    record = {
        "id": f"romsfun-{stable}",
        "title": title,
        "platform": platform or "Unknown",
        "region": region,
        "genre": metadata.get("genre"),
        "release_date": metadata.get("release_date"),
        "publisher": metadata.get("publisher"),
        "developer": metadata.get("developer"),
        "description": metadata.get("description"),
        "cover": metadata.get("cover"),
        "source": "romsfun.com",
        "source_url": source_url,
        "ownership_verified": False,
        "notes": "Metadata reference only. Add an authorized file URL separately if applicable.",
    }
    return {key: value for key, value in record.items() if value is not None}

def record_from_html(path: Path, platform: str | None, region: str | None) -> dict | None:
    parser = GamePageParser()
    try:
        parser.feed(path.read_text(encoding="utf-8", errors="replace"))
        parser.close()
    except Exception as exc:
        print(f"warning: could not parse {path}: {exc}", file=sys.stderr)
        return None
    canonical = normalize_source_url(parser.canonical or parser.meta.get("og:url", ""))
    if not canonical:
        print(f"skip: {path} has no canonical RomsFun URL", file=sys.stderr)
        return None
    fields = json_ld_fields(parser)
    title = (parser.meta.get("og:title") or parser.meta.get("twitter:title") or
             fields.get("title") or clean_text(" ".join(parser.title_parts)) or title_from_url(canonical))
    title = re.sub(r"\s*[|–—-]\s*RomsFun.*$", "", title, flags=re.IGNORECASE).strip()
    return make_record(
        canonical, title, platform or fields.get("platform"), region,
        cover=parser.meta.get("og:image") or parser.meta.get("twitter:image") or fields.get("cover"),
        description=parser.meta.get("og:description") or parser.meta.get("description") or fields.get("description"),
        release_date=fields.get("release_date"), genre=fields.get("genre"),
        publisher=fields.get("publisher"), developer=fields.get("developer"))

def records_from_url_list(path: Path, platform: str | None, region: str | None) -> list[dict]:
    records = []
    for line_number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        value = line.strip()
        if not value or value.startswith("#"):
            continue
        source_url = normalize_source_url(value)
        if not source_url:
            print(f"skip: {path}:{line_number} is not an allowed RomsFun listing URL", file=sys.stderr)
            continue
        records.append(make_record(source_url, title_from_url(source_url), platform, region))
    return records

def collect_inputs(inputs: list[Path], platform: str | None, region: str | None) -> list[dict]:
    records: list[dict] = []
    for item in inputs:
        paths = sorted(item.rglob("*")) if item.is_dir() else [item]
        for path in paths:
            if not path.is_file():
                continue
            if path.suffix.lower() in HTML_SUFFIXES:
                record = record_from_html(path, platform, region)
                if record:
                    records.append(record)
            elif path.suffix.lower() in TEXT_SUFFIXES:
                records.extend(records_from_url_list(path, platform, region))
    return records

def main() -> int:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("inputs", nargs="+", type=Path, help="saved HTML pages, a directory of pages, or a text URL list")
    cli.add_argument("-o", "--output", type=Path, default=Path("catalog.json"))
    cli.add_argument("--platform", help="platform label if page metadata does not provide one")
    cli.add_argument("--region", help="region label for imported entries")
    cli.add_argument("--replace", action="store_true", help="replace rather than merge the existing output")
    args = cli.parse_args()
    imported = collect_inputs(args.inputs, args.platform, args.region)
    existing: list[dict] = []
    if args.output.exists() and not args.replace:
        try:
            current = json.loads(args.output.read_text(encoding="utf-8"))
            values = current.get("items", []) if isinstance(current, dict) else current
            existing = [item for item in values if isinstance(item, dict)] if isinstance(values, list) else []
        except (OSError, json.JSONDecodeError):
            print(f"error: existing output is not valid JSON: {args.output}", file=sys.stderr)
            return 2
    merged: dict[str, dict] = {}
    for item in existing + imported:
        source_url = normalize_source_url(str(item.get("source_url") or ""))
        if not source_url or not item.get("title"):
            continue
        item = dict(item)
        item["id"] = f"romsfun-{hashlib.sha256(source_url.encode('utf-8')).hexdigest()[:16]}"
        item["source"] = "romsfun.com"
        item["source_url"] = source_url
        item.setdefault("ownership_verified", False)
        merged[source_url] = item
    document = {
        "name": "RomNotSoFun Metadata Catalogue",
        "version": 1,
        "generated_at": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "source_policy": "Metadata references only; no download links are collected.",
        "items": sorted(merged.values(), key=lambda item: str(item.get("title", "")).casefold()),
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temporary = args.output.with_suffix(args.output.suffix + ".tmp")
    temporary.write_text(json.dumps(document, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(args.output)
    print(f"Imported {len(imported)} record(s); catalogue contains {len(document['items'])}: {args.output}")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
