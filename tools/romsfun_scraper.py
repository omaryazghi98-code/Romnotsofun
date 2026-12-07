#!/usr/bin/env python3
"""Permission-gated, metadata-only RomsFun sitemap importer.

Never follows download hosts, uses cookies, bypasses challenges or fetches game
files. It requires a user permission acknowledgement and an allowed robots.txt.
"""
from __future__ import annotations
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import sys
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlparse
from urllib.request import HTTPRedirectHandler, Request, build_opener
import xml.etree.ElementTree as ET
from urllib.robotparser import RobotFileParser

try:
    from .catalogue_builder import GamePageParser, json_ld_fields, make_record, normalize_source_url, title_from_url
except ImportError:
    from catalogue_builder import GamePageParser, json_ld_fields, make_record, normalize_source_url, title_from_url

SITE = "https://romsfun.com"
ALLOWED = {"romsfun.com", "www.romsfun.com"}
USER_AGENT = "RomNotSoFunMetadataCatalogue/1.0 (+local personal index)"
MAX_BYTES = 2 * 1024 * 1024

class SameSiteRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not same_site_https(newurl):
            raise HTTPError(newurl, code, "Refusing redirect outside approved HTTPS host", headers, fp)
        return super().redirect_request(req, fp, code, msg, headers, newurl)

def same_site_https(url: str) -> bool:
    parsed = urlparse(url)
    return parsed.scheme == "https" and (parsed.hostname or "").lower() in ALLOWED

def fetch_bytes(url: str) -> bytes:
    if not same_site_https(url):
        raise ValueError("Only https://romsfun.com listing URLs are allowed")
    request = Request(url, headers={
        "User-Agent": USER_AGENT,
        "Accept": "text/html,application/xml,text/xml;q=0.9",
    })
    with build_opener(SameSiteRedirect()).open(request, timeout=15) as response:
        if not same_site_https(response.geturl()):
            raise ValueError("redirect left the approved host")
        body = response.read(MAX_BYTES + 1)
        if len(body) > MAX_BYTES:
            raise ValueError("response exceeded 2 MiB")
        return body

def load_robots() -> tuple[RobotFileParser, list[str]]:
    body = fetch_bytes(SITE + "/robots.txt")
    parser = RobotFileParser()
    parser.set_url(SITE + "/robots.txt")
    parser.parse(body.decode("utf-8", errors="replace").splitlines())
    if not parser.can_fetch(USER_AGENT, SITE + "/"):
        raise PermissionError("robots.txt disallows this user-agent at the site root")
    maps = [u for u in (parser.site_maps() or [])
            if same_site_https(u) and parser.can_fetch(USER_AGENT, u)]
    return parser, maps

def parse_sitemap(data: bytes) -> tuple[str, list[str]]:
    try:
        root = ET.fromstring(data)
    except ET.ParseError as exc:
        raise ValueError(f"invalid sitemap XML: {exc}") from exc
    kind = root.tag.rsplit("}", 1)[-1].lower()
    if kind not in {"urlset", "sitemapindex"}:
        raise ValueError(f"unsupported sitemap root: {kind}")
    urls = []
    for elem in root.iter():
        if elem.tag.rsplit("}", 1)[-1].lower() == "loc" and elem.text:
            value = elem.text.strip()
            if same_site_https(value):
                urls.append(value)
    return kind, urls

def extract_record(page_url: str, html: bytes) -> dict | None:
    text = html.decode("utf-8", errors="replace")
    lowered = text.lower()
    if "cf-chl-" in lowered or "just a moment..." in lowered or "verify you are human" in lowered:
        raise PermissionError("Cloudflare/challenge page detected; stopping without bypass")
    parser = GamePageParser()
    parser.feed(text)
    parser.close()
    candidate = parser.canonical or parser.meta.get("og:url") or page_url
    from urllib.parse import urljoin
    canonical = normalize_source_url(urljoin(page_url, candidate))
    if not canonical:
        return None
    fields = json_ld_fields(parser)
    title = (parser.meta.get("og:title") or parser.meta.get("twitter:title")
             or fields.get("title") or " ".join(parser.title_parts).strip()
             or title_from_url(canonical))
    title = re.sub(r"\s*[|–—-]\s*RomsFun.*$", "", title, flags=re.I).strip()
    if not title:
        return None
    return make_record(
        canonical, title, fields.get("platform"), None,
        cover=parser.meta.get("og:image") or parser.meta.get("twitter:image") or fields.get("cover"),
        description=parser.meta.get("og:description") or parser.meta.get("description") or fields.get("description"),
        release_date=fields.get("release_date"), genre=fields.get("genre"),
        publisher=fields.get("publisher"), developer=fields.get("developer"))

def polite_fetch(url: str, robots: RobotFileParser, delay: float,
                 state: dict[str, float]) -> bytes:
    if not robots.can_fetch(USER_AGENT, url):
        raise PermissionError(f"robots.txt disallows {url}")
    wait = delay - (time.monotonic() - state.get("last", 0.0))
    if state.get("last", 0.0) and wait > 0:
        time.sleep(wait)
    state["last"] = time.monotonic()
    try:
        return fetch_bytes(url)
    except HTTPError as exc:
        if exc.code in (403, 429):
            raise PermissionError(f"site returned HTTP {exc.code}; stopping without retries or bypass") from exc
        raise

def gather_pages(seed_maps: list[str], robots: RobotFileParser,
                 max_pages: int, delay: float) -> list[str]:
    pages: list[str] = []
    seen_maps: set[str] = set()
    seen_pages: set[str] = set()
    state = {"last": 0.0}

    def visit(url: str, depth: int) -> None:
        if depth > 4 or url in seen_maps or len(pages) >= max_pages:
            return
        seen_maps.add(url)
        kind, locs = parse_sitemap(polite_fetch(url, robots, delay, state))
        if kind == "sitemapindex":
            for child in locs:
                if len(pages) >= max_pages:
                    break
                visit(child, depth + 1)
        else:
            for location in locs:
                normalized = normalize_source_url(location)
                if normalized and normalized not in seen_pages and robots.can_fetch(USER_AGENT, normalized):
                    seen_pages.add(normalized)
                    pages.append(normalized)
                if len(pages) >= max_pages:
                    break
    for sitemap in seed_maps:
        visit(sitemap, 0)
        if len(pages) >= max_pages:
            break
    return pages

def main() -> int:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output", type=Path, default=Path("catalog.json"))
    cli.add_argument("--sitemap-url")
    cli.add_argument("--max-pages", type=int, default=100)
    cli.add_argument("--delay", type=float, default=3.0)
    cli.add_argument("--replace", action="store_true")
    cli.add_argument("--confirm-site-permission", action="store_true",
                     help="confirm you checked current terms and have permission for live metadata crawling")
    args = cli.parse_args()
    if not args.confirm_site_permission:
        raise PermissionError("live mode requires --confirm-site-permission after checking current site terms")
    if not 1 <= args.max_pages <= 500:
        raise ValueError("--max-pages must be between 1 and 500")
    if args.delay < 3:
        raise ValueError("--delay must be at least three seconds")

    robots, robots_maps = load_robots()
    robot_delay = robots.crawl_delay(USER_AGENT) or 0
    delay = max(args.delay, float(robot_delay))
    if args.sitemap_url:
        if not same_site_https(args.sitemap_url) or not robots.can_fetch(USER_AGENT, args.sitemap_url):
            raise PermissionError("supplied sitemap must be same-site HTTPS and allowed by robots.txt")
        sitemaps = [args.sitemap_url]
    else:
        sitemaps = robots_maps
    if not sitemaps:
        raise ValueError("robots.txt advertises no permitted sitemap; provide an approved --sitemap-url")

    pages = gather_pages(sitemaps, robots, args.max_pages, delay)
    if not pages:
        raise ValueError("no permitted listing pages were found")
    state = {"last": 0.0}
    items: dict[str, dict] = {}
    for index, url in enumerate(pages, 1):
        try:
            html = polite_fetch(url, robots, delay, state)
            record = extract_record(url, html)
        except PermissionError:
            raise
        except (URLError, OSError, ValueError, HTTPError) as exc:
            print(f"skip {url}: {exc}", file=sys.stderr)
            continue
        if record:
            items[record["source_url"]] = record
        if index % 10 == 0:
            print(f"processed {index}/{len(pages)} pages; {len(items)} metadata entries")

    existing = []
    if args.output.exists() and not args.replace:
        old = json.loads(args.output.read_text(encoding="utf-8"))
        old_items = old.get("items", []) if isinstance(old, dict) else old
        existing = [item for item in old_items if isinstance(item, dict)] if isinstance(old_items, list) else []
    for item in existing:
        source_url = normalize_source_url(str(item.get("source_url") or ""))
        if source_url:
            items.setdefault(source_url, item)

    document = {
        "name": "RomNotSoFun Metadata Catalogue",
        "version": 1,
        "generated_at": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "source": "romsfun.com",
        "source_policy": "Metadata references only. No file/download URLs are collected.",
        "items": sorted(items.values(), key=lambda item: str(item.get("title", "")).casefold()),
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    tmp = args.output.with_suffix(args.output.suffix + ".tmp")
    tmp.write_text(json.dumps(document, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(args.output)
    print(f"Wrote {len(document['items'])} metadata records to {args.output}")
    return 0

if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, PermissionError, URLError, HTTPError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(2)
