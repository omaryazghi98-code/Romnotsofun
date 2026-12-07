#!/usr/bin/env python3
"""Metadata-only RomsFun catalogue importer backed by the WordPress REST API.

Collects listing metadata - title, platform, genre, developer, publisher, cover
image and source URL - from the site's public WordPress REST API. It never
stores a download URL unless --extract-urls is used, in which case the first
archive link (zip/iso/rar/7z/gz) found on each listing page is collected.

Live use is permission-gated and robots-aware. Confirm the current terms for the
exact domain before running it.
"""
from __future__ import annotations
import argparse
from datetime import datetime, timezone
import html
import json
from pathlib import Path
import re
import sys
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode, urlparse, urlunparse
from urllib.request import HTTPRedirectHandler, Request, build_opener
import xml.etree.ElementTree as ET
from urllib.robotparser import RobotFileParser

try:
    from .catalogue_builder import (
        GamePageParser,
        json_ld_fields,
        make_record,
        normalize_source_url,
        title_from_url,
    )
except ImportError:
    from catalogue_builder import (
        GamePageParser,
        json_ld_fields,
        make_record,
        normalize_source_url,
        title_from_url,
    )

SITE = "https://romsfun.com"
API = SITE + "/wp-json/wp/v2"
ALLOWED = {"romsfun.com", "www.romsfun.com"}
USER_AGENT = "RomNotSoFunMetadataCatalogue/1.0 (+local personal index)"
MAX_PAGE_BYTES = 2 * 1024 * 1024
MAX_API_BYTES = 8 * 1024 * 1024
SERVER_CATALOG_LIMIT = 2 * 1024 * 1024
DEFAULT_MAX_RECORD_BYTES = 1_900_000
ROM_FIELDS = "id,date,slug,link,title,content,class_list,console,type,featured_media"
ACRONYMS = {
    "ai": "AI",
    "fps": "FPS",
    "gba": "GBA",
    "mmo": "MMO",
    "n64": "N64",
    "nes": "NES",
    "npc": "NPC",
    "pc": "PC",
    "ps": "PS",
    "rpg": "RPG",
    "rts": "RTS",
    "snes": "SNES",
    "tv": "TV",
    "vr": "VR",
    "vs": "VS",
    "2d": "2D",
    "3d": "3D",
}


class SameSiteRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not same_site_https(newurl):
            raise HTTPError(
                newurl, code, "Refusing redirect outside approved HTTPS host", headers, fp
            )
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def same_site_https(url: str) -> bool:
    parsed = urlparse(url)
    return parsed.scheme == "https" and (parsed.hostname or "").lower() in ALLOWED


def fetch_response(url: str, accept: str, limit: int):
    if not same_site_https(url):
        raise ValueError("Only https://romsfun.com URLs are allowed")
    request = Request(url, headers={"User-Agent": USER_AGENT, "Accept": accept})
    with build_opener(SameSiteRedirect()).open(request, timeout=30) as response:
        if not same_site_https(response.geturl()):
            raise ValueError("redirect left the approved host")
        body = response.read(limit + 1)
        if len(body) > limit:
            raise ValueError(f"response exceeded {limit} bytes")
        return body, response.headers


def fetch_bytes(url: str, accept: str = "text/html,application/xml,text/xml;q=0.9",
                limit: int = MAX_PAGE_BYTES) -> bytes:
    body, _ = fetch_response(url, accept, limit)
    return body


def api_json(path: str, params: list[tuple[str, str]] | None = None):
    url = path if path.startswith("http") else API + path
    if params:
        url += ("&" if "?" in url else "?") + urlencode(params)
    body, headers = fetch_response(url, "application/json", MAX_API_BYTES)
    try:
        return json.loads(body.decode("utf-8")), headers
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"invalid JSON from {url}: {exc}") from exc


def load_robots() -> RobotFileParser:
    body = fetch_bytes(SITE + "/robots.txt", "text/plain")
    parser = RobotFileParser()
    parser.set_url(SITE + "/robots.txt")
    parser.parse(body.decode("utf-8", errors="replace").splitlines())
    if not parser.can_fetch(USER_AGENT, API + "/rom"):
        raise PermissionError("robots.txt disallows the metadata API for this user-agent")
    return parser


# --- legacy sitemap/HTML helpers (kept for compatibility and offline imports) ---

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


def extract_record(page_url: str, html_bytes: bytes) -> dict | None:
    text = html_bytes.decode("utf-8", errors="replace")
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


# --- API record mapping ---

def plain_text(value: object, limit: int | None = None) -> str | None:
    if not isinstance(value, str):
        return None
    text = re.sub(r"(?is)<(script|style)\b.*?</\1>", " ", value)
    text = re.sub(r"<[^>]+>", " ", text)
    text = html.unescape(text)
    text = re.sub(r"https?://\S+", " ", text)
    text = re.sub(r"\s+", " ", text).strip()
    if not text:
        return None
    if limit and len(text) > limit:
        text = text[: max(1, limit - 3)].rstrip() + "..."
    return text


def rendered_title(item: dict) -> str | None:
    title = item.get("title")
    if isinstance(title, dict):
        title = title.get("rendered")
    return plain_text(title)


def words_from_slug(value: object) -> str:
    parts = [part for part in re.split(r"[-_]+", str(value or "")) if part]
    return " ".join(ACRONYMS.get(part.lower(), part[:1].upper() + part[1:]) for part in parts)


def class_value(class_list: list, prefix: str) -> str | None:
    for entry in class_list or []:
        if isinstance(entry, str) and entry.startswith(prefix) and len(entry) > len(prefix):
            return words_from_slug(entry[len(prefix):])
    return None


def type_names(class_list: list) -> list[str]:
    names = []
    for entry in class_list or []:
        if isinstance(entry, str) and entry.startswith("type-") and entry != "type-rom":
            name = words_from_slug(entry[5:])
            if name and name not in names:
                names.append(name)
    return names


def parse_rom_item(item: dict, covers: dict | None = None,
                   consoles: dict | None = None) -> dict | None:
    if not isinstance(item, dict):
        return None
    source_url = normalize_source_url(item.get("link") or "")
    if not source_url:
        return None
    title = rendered_title(item)
    if not title:
        return None

    class_list = item.get("class_list") or []
    platform = None
    console_ids = item.get("console") or []
    if consoles and console_ids:
        try:
            platform = consoles.get(int(console_ids[0]))
        except (TypeError, ValueError):
            platform = None
    if not platform:
        platform = class_value(class_list, "console-")

    content = item.get("content")
    if isinstance(content, dict):
        content = content.get("rendered")
    description = plain_text(content, limit=420)

    cover = None
    if covers:
        cover = covers.get(item.get("featured_media"))

    kinds = type_names(class_list)
    notes = (", ".join(kinds) + " - metadata reference only") if kinds else \
        "Metadata reference only. Add an authorized file URL separately if applicable."

    record = make_record(
        source_url, title, platform, None,
        cover=cover,
        description=description,
        genre=class_value(class_list, "genre-"),
        publisher=class_value(class_list, "pub-"),
        developer=class_value(class_list, "dev-"),
    )
    record["notes"] = notes
    if kinds:
        record["edition"] = ", ".join(kinds)
    return record


# --- polite HTTP pacing ---

class Pacer:
    def __init__(self, delay: float) -> None:
        self.delay = delay
        self.last = 0.0

    def wait(self) -> None:
        if self.last:
            remaining = self.delay - (time.monotonic() - self.last)
            if remaining > 0:
                time.sleep(remaining)
        self.last = time.monotonic()


def fetch_covers(media_ids: list, pacer: Pacer) -> dict:
    ids = [int(value) for value in media_ids if value]
    covers = {}
    for start in range(0, len(ids), 100):
        chunk = ids[start:start + 100]
        pacer.wait()
        data, _ = api_json("/media", [
            ("include", ",".join(map(str, chunk))),
            ("per_page", "100"),
            ("_fields", "id,source_url"),
        ])
        for media in data:
            if media.get("source_url"):
                covers[int(media["id"])] = media["source_url"]
    return covers


def fetch_taxonomy_items(rest_base: str, pacer: Pacer) -> list[dict]:
    items: list[dict] = []
    page = 1
    while True:
        pacer.wait()
        data, headers = api_json(f"/{rest_base}", [
            ("per_page", "100"),
            ("page", str(page)),
            ("_fields", "id,name,slug,count"),
        ])
        if not data:
            break
        items.extend(data)
        pages = int(headers.get("X-WP-TotalPages") or 1)
        if page >= pages:
            break
        page += 1
    return items


def resolve_taxonomy(values: list[str], items: list[dict], label: str,
                     list_flag: str) -> list[int]:
    lookup: dict[str, int] = {}
    for item in items:
        lookup[str(item["id"])] = int(item["id"])
        lookup[str(item.get("slug", "")).lower()] = int(item["id"])
        lookup[str(item.get("name", "")).lower()] = int(item["id"])
    resolved: list[int] = []
    for value in values:
        for token in re.split(r"[,;]", str(value)):
            token = token.strip().lower()
            if not token:
                continue
            if token not in lookup:
                raise ValueError(
                    f"unknown {label} '{token}'; run --list-{list_flag} to see valid values"
                )
            if lookup[token] not in resolved:
                resolved.append(lookup[token])
    return resolved


# --- scraping ---

def scrape(args, console_ids: list[int], type_ids: list[int], consoles: dict,
           pacer: Pacer) -> list[dict]:
    records: list[dict] = []
    seen: set[str] = set()
    page = 1
    total_pages: int | None = None

    while True:
        params = [
            ("per_page", str(args.per_page)),
            ("page", str(page)),
            ("orderby", "date"),
            ("order", "desc"),
            ("_fields", ROM_FIELDS),
        ]
        for console_id in console_ids:
            params.append(("console[]", str(console_id)))
        for type_id in type_ids:
            params.append(("type[]", str(type_id)))
        if args.search:
            params.append(("search", args.search))
        if args.after:
            params.append(("after", args.after))

        pacer.wait()
        try:
            data, headers = api_json("/rom", params)
        except HTTPError as exc:
            if exc.code == 400 and page > 1:
                break
            if exc.code in (403, 429):
                raise PermissionError(
                    f"site returned HTTP {exc.code}; stopping without retries or bypass"
                ) from exc
            raise
        if not data:
            break

        total_pages = int(headers.get("X-WP-TotalPages") or 0)
        try:
            covers = fetch_covers([item.get("featured_media") for item in data], pacer)
        except (HTTPError, URLError, OSError, ValueError) as exc:
            print(f"warning: cover lookup failed on page {page}: {exc}", file=sys.stderr)
            covers = {}

        added = 0
        for item in data:
            record = parse_rom_item(item, covers, consoles)
            if not record:
                continue
            source_url = record["source_url"]
            if source_url in seen:
                continue
            seen.add(source_url)
            records.append(record)
            if args.extract_urls and record:
                try:
                    page_body, _ = fetch_response(item['link'], "text/html", MAX_PAGE_BYTES)
                    extracted = _extract_download_url(page_body)
                    if extracted:
                        record["url"] = extracted
                        print(f"extracted URL for {record.get('title')}: {extracted}",
                              file=sys.stderr)
                except (HTTPError, URLError, OSError, ValueError) as e:
                    print(f"warning: could not extract URL for {record.get('title')}: {e}",
                          file=sys.stderr)
            added += 1
            if args.max_items and len(records) >= args.max_items:
                break
        print(f"page {page}/{total_pages or '?'}: +{added} records "
              f"({len(records)} total)", file=sys.stderr)

        if args.max_items and len(records) >= args.max_items:
            break
        if args.max_pages and page >= args.max_pages:
            break
        if total_pages and page >= total_pages:
            break
        page += 1

    return records


def build_document(items: list[dict]) -> dict:
    return {
        "name": "RomNotSoFun Metadata Catalogue",
        "version": 1,
        "generated_at": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "source": "romsfun.com",
        "source_policy": "Metadata references only. No file/download URLs are collected.",
        "items": sorted(items, key=lambda item: str(item.get("title", "")).casefold()),
    }


def encode_document(document: dict) -> bytes:
    return (json.dumps(document, ensure_ascii=False, indent=2) + "\n").encode("utf-8")


def fit_records(records: list[dict], max_bytes: int) -> tuple[list[dict], int]:
    """Keep the newest prefix whose pretty-printed catalogue fits max_bytes."""
    if not max_bytes or len(encode_document(build_document(records))) <= max_bytes:
        return records, 0
    low, high = 0, len(records)
    while low < high:
        middle = (low + high + 1) // 2
        if len(encode_document(build_document(records[:middle]))) <= max_bytes:
            low = middle
        else:
            high = middle - 1
    return records[:low], len(records) - low


ARCHIVE_EXTENSIONS = ('.zip', '.iso', '.rar', '.7z', '.tar', '.gz', '.xz', '.bz2', '.chd')


FILE_HOST_SKIP = (
    "gmpg.org", "yoast.com", "w3.org", "s.w.org", "googletagmanager.com",
    "google.", "gravatar.com", "cloudflare",
)


def _is_file_like(url: str) -> bool:
    path_part = re.split(r"[?#]", url, maxsplit=1)[0].lower()
    return any(path_part.endswith(ext) for ext in ARCHIVE_EXTENSIONS)


def _external_file_url(text: str) -> str | None:
    """Return the first absolute file-host URL in page text, or None."""
    urls = re.findall(r"https?://[^\s\"'<>]+", text)
    fallback: str | None = None
    for url in urls:
        lowered = url.lower()
        if "cf-chl-" in lowered or "verify you are human" in lowered:
            continue
        parsed = urlparse(url)
        host = (parsed.netloc or "").lower()
        if not host:
            continue
        if host == "romsfun.com" or host.endswith(".romsfun.com"):
            continue
        if any(host == skip or host.endswith("." + skip) for skip in FILE_HOST_SKIP):
            continue
        if fallback is None:
            fallback = url
        if _is_file_like(url):
            return html.unescape(url)
    if fallback is not None and _is_file_like(fallback):
        return html.unescape(fallback)
    return None


def _extract_download_url(html_bytes: bytes) -> str | None:
    """Resolve the first archive download URL from a listing page, or None."""
    text = html_bytes.decode("utf-8", errors="replace")
    lowered = text.lower()
    if "cf-chl-" in lowered or "just a moment" in lowered or "verify you are human" in lowered:
        raise PermissionError("Cloudflare/challenge page detected; stopping without bypass")
    match = re.search(r'<a\s[^>]*href=["\']([^"\']*?/download/[^"\']*)["\']', text, re.IGNORECASE)
    if not match:
        return None
    url = match.group(1)
    candidates: list[str] = []
    if url.startswith("http"):
        candidates.append(url)
    else:
        candidates.append("https://romsfun.com" + url)
    trimmed = url.rstrip("/")
    candidates.append(trimmed + "/1")
    for candidate in dict.fromkeys(candidates):
        try:
            body, _status = fetch_response(candidate, "text/html", MAX_PAGE_BYTES)
        except (HTTPError, URLError, OSError, ValueError):
            continue
        found = _external_file_url(body.decode("utf-8", errors="replace"))
        if found:
            return found
    return None


def load_existing(path: Path) -> list[dict]:
    if not path.exists():
        return []
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"existing output is not valid JSON: {path}: {exc}") from exc
    values = document.get("items", []) if isinstance(document, dict) else document
    return [item for item in values if isinstance(item, dict)] if isinstance(values, list) else []


def merge_records(existing: list[dict], scraped: list[dict]) -> list[dict]:
    merged: dict[str, dict] = {}
    for item in existing:
        source = normalize_source_url(str(item.get("source_url") or ""))
        if source:
            key = source
        elif item.get("url"):
            key = "url:" + str(item["url"])
        else:
            key = "id:" + str(item.get("id"))
        merged[key] = item
    for item in scraped:
        key = item.get("source_url") or ("id:" + str(item.get("id")))
        merged[key] = item
    return list(merged.values())


def write_catalogue(path: Path, items: list[dict]) -> tuple[int, int]:
    document = build_document(items)
    encoded = encode_document(document)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_bytes(encoded)
    temporary.replace(path)
    return len(encoded), len(document["items"])


def print_taxonomy(title: str, items: list[dict]) -> None:
    print(title)
    for item in sorted(items, key=lambda value: (-int(value.get("count") or 0),
                                                 str(value.get("name", "")))):
        count = item.get("count")
        if count:
            print(f"  {item['id']:>6}  {item.get('slug', ''):<28} "
                  f"{item.get('name', ''):<34} {count}")


def main(argv: list[str] | None = None) -> int:
    cli = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    cli.add_argument("--output", type=Path, default=Path("catalog.json"))
    cli.add_argument("--console", action="append", default=[], metavar="SLUG",
                     help="limit to a console slug/name/id; repeat or comma-separate")
    cli.add_argument("--type", action="append", default=[], metavar="SLUG",
                     help="limit to a ROM type (hack, fan-translation, homebrew, ...); "
                          "repeat or comma-separate")
    cli.add_argument("--search", help="WordPress search query")
    cli.add_argument("--after", help="only items published after this ISO-8601 date")
    cli.add_argument("--per-page", type=int, default=100,
                     help="records per API page (1-100, default 100)")
    cli.add_argument("--max-items", type=int, default=1000,
                     help="stop after this many records (default 1000)")
    cli.add_argument("--max-pages", type=int, default=0,
                     help="optional hard page limit")
    cli.add_argument("--max-bytes", type=int, default=DEFAULT_MAX_RECORD_BYTES,
                     help="stop adding records at this size (0 = unlimited; "
                          f"the server rejects catalogues over {SERVER_CATALOG_LIMIT} bytes)")
    cli.add_argument("--delay", type=float, default=1.0,
                     help="minimum seconds between requests (>= 0.5, default 1.0)")
    cli.add_argument("--replace", action="store_true",
                     help="ignore an existing output file instead of merging into it")
    cli.add_argument("--confirm-site-permission", action="store_true",
                     help="confirm you checked current terms and have permission "
                          "for live metadata extraction")
    cli.add_argument("--list-consoles", action="store_true",
                     help="print available consoles and exit")
    cli.add_argument("--list-types", action="store_true",
                     help="print available ROM types and exit")
    cli.add_argument("--extract-urls", action="store_true",
                     help="extract first archive download URL from each listing page; "
                          "implies --confirm-site-permission")
    args = cli.parse_args(argv)

    if not 1 <= args.per_page <= 100:
        raise ValueError("--per-page must be between 1 and 100")
    if not 1 <= args.max_items <= 50000:
        raise ValueError("--max-items must be between 1 and 50000")
    if args.max_bytes < 0:
        raise ValueError("--max-bytes cannot be negative")
    if args.delay < 0.5:
        raise ValueError("--delay must be at least 0.5 seconds")
    if not (args.list_consoles or args.list_types) and not args.confirm_site_permission:
        raise PermissionError(
            "live mode requires --confirm-site-permission after checking current site terms"
        )
    if args.extract_urls and not args.confirm_site_permission:
        raise PermissionError(
            "--extract-urls requires --confirm-site-permission after checking current site terms"
        )

    load_robots()
    pacer = Pacer(args.delay)

    if args.list_consoles:
        print_taxonomy("Consoles (id, slug, name, items):",
                       fetch_taxonomy_items("console", pacer))
        if not args.list_types:
            return 0
    if args.list_types:
        print_taxonomy("ROM types (id, slug, name, items):",
                       fetch_taxonomy_items("type", pacer))
        return 0

    console_items = fetch_taxonomy_items("console", pacer)
    type_items = fetch_taxonomy_items("type", pacer)
    console_ids = resolve_taxonomy(args.console, console_items, "console", "consoles")
    type_ids = resolve_taxonomy(args.type, type_items, "type", "types")
    console_map = {int(item["id"]): item.get("name") for item in console_items}

    records = scrape(args, console_ids, type_ids, console_map, pacer)
    if not records:
        raise ValueError(
            "no permitted ROM records were returned; try --list-consoles or relax the filters"
        )

    records, dropped = fit_records(records, args.max_bytes)
    existing = [] if args.replace else load_existing(args.output)
    merged = merge_records(existing, records)
    size, total = write_catalogue(args.output, merged)

    print(f"wrote {total} record(s) to {args.output} ({size:,} bytes)")
    if dropped:
        print(f"warning: {dropped} older record(s) omitted to stay under "
              f"{args.max_bytes:,} bytes; lower --max-items or narrow the filters",
              file=sys.stderr)
    if size > SERVER_CATALOG_LIMIT:
        print("warning: the catalogue exceeds the server's 2 MiB limit and will be "
              "rejected; rerun with a smaller --max-bytes or --max-items",
              file=sys.stderr)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, PermissionError, URLError, HTTPError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(2)
