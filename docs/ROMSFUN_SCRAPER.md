# RomsFun metadata scraper

`tools/romsfun_scraper.py` builds a metadata-only Store catalogue from
RomsFun's public WordPress REST API (`/wp-json/wp/v2/rom`). It collects title,
platform, genre, developer, publisher, cover image and the listing URL. It never
stores a download URL and never follows a file host.

Sitemaps on this site are blocked by Cloudflare (HTTP 403) even though
`robots.txt` allows ordinary crawlers, so the old sitemap importer could not
work. The REST API is the intended machine interface and is reachable without
cookies or challenge bypasses.

## Permission and politeness

Live mode requires the explicit `--confirm-site-permission` flag. Check the
current terms for the exact domain before running it. The importer:

- reads `robots.txt` and refuses if the API is disallowed for its user-agent;
- waits at least `--delay` seconds between requests (default 1.0, minimum 0.5);
- stops on HTTP 403/429 instead of retrying, rotating identities or bypassing;
- never uses browser cookies, solves CAPTCHAs or follows external download hosts.

If the site does not permit automated extraction, use the offline importer in
`tools/catalogue_builder.py` with pages or URLs you have permission to use.

## Quick start

From the repository root:

```powershell
python tools/romsfun_scraper.py --list-consoles
python tools/romsfun_scraper.py --list-types

python tools/romsfun_scraper.py --confirm-site-permission --console ps2 `
    --max-items 500 --output catalog.json
```

The first two commands print the available console and type filters with record
counts. Filters accept an id, slug or display name, and repeat or comma-separate:

```powershell
python tools/romsfun_scraper.py --confirm-site-permission `
    --console ps2,psp --type homebrew,fan-translation `
    --max-items 1000 --output catalog.json
```

Other useful options:

| Option | Meaning |
| --- | --- |
| `--search TEXT` | WordPress search query, e.g. `--search "final fantasy"` |
| `--after DATE` | only items published after an ISO-8601 date |
| `--per-page N` | records per request (1-100, default 100) |
| `--max-items N` | stop after N records (default 1000) |
| `--max-pages N` | optional hard page limit |
| `--max-bytes N` | stop adding records at N bytes (default 1,900,000; `0` = unlimited) |
| `--delay SECONDS` | minimum delay between requests (default 1.0) |
| `--replace` | ignore the existing output file instead of merging into it |

Records are fetched newest first, so a bounded scrape keeps the most recent
additions. Without `--replace`, new records merge into an existing catalogue by
listing URL and refresh their metadata.

## Output and the 2 MB cap

The PS5 server rejects catalogues larger than 2 MB. Most records are roughly
250-500 bytes, so about 4,000-6,000 fit. The scraper stops adding records at
`--max-bytes` (default 1.9 MB) and prints how many older records were omitted.
If the final file still exceeds 2 MB, narrow the filters or lower `--max-items`.

Records contain `source_url` and metadata only:

- `title`, `platform`, `genre`, `developer`, `publisher`, `description`, `cover`
- `source: "romsfun.com"` and `source_url`
- `ownership_verified: false`
- `notes` plus `edition` for hacks, fan translations, homebrew, repacks and so on
- no `url` / `download_url` field

The Store renders these as reference cards with a **View listing** link. A
Download button only appears when you separately add a direct file URL you are
authorized to use.

## Install on the PS5

Copy the generated `catalog.json` to `/data/RomNotSoFun/catalog.json` (next to
the downloads directory) or set `RNSF_CATALOG_FILE` to its location, then reload
the Store tab. The payload serves the file unchanged and never fetches the
catalogue itself; cover images load directly in your browser.

See [Catalogue import](CATALOGUE_IMPORT.md) for the record schema and the
offline importer.
