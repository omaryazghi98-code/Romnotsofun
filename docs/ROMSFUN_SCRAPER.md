# RomsFun metadata scraper

`tools/romsfun_scraper.py` builds a Store catalogue from RomsFun's public
WordPress REST API (`/wp-json/wp/v2/rom`). It collects title, platform, genre,
developer, publisher, cover image, listing URL and — when run with
`--extract-urls` — the first archive download URL found on the listing.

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
- never uses browser cookies, solves CAPTCHAs or bypasses Cloudflare challenges;
- with `--extract-urls`, only follows same-site `/download/...` links and then
  the first absolute file-host archive URL (`.zip`, `.iso`, `.rar`, `.7z`, `.tar`,
  `.gz`, `.xz`, `.bz2`, `.chd`) found on the follow-up page.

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
| `--extract-urls` | resolve the first archive download URL per listing and store it in the record `url` field; requires `--confirm-site-permission` |

Records are fetched newest first, so a bounded scrape keeps the most recent
additions. Without `--replace`, new records merge into an existing catalogue by
listing URL and refresh their metadata.

## Download URLs and archive extraction

With `--extract-urls`, for each listing the scraper:

1. fetches the listing page and takes the first same-site `/download/...` link;
2. follows the `/download/<slug>-<id>/1` page and reads the first absolute
   file-host archive URL (for example a `.zip`, `.7z`, `.rar` or `.chd` on
   `sto.romsfast.com`, `cdn.psgamedl.com` or `sto2.romsforever.co`);
3. stores that URL in the record's `url` field.

Those file-host URLs are signed and time-limited (the `e=` query parameter is
the expiry as a Unix timestamp). Once a link expires the host refuses it with
HTTP 401/403 and the body `Sorry, your request is invalid.`, and re-sending
headers for the old link does not help.

The payload refreshes the signature itself: a job URL that is a RomsFun page or
contains `/download/` is fetched before the transfer, its first archive link is
used, and if the host then refuses that link the page is resolved again and the
transfer retried (at most twice, keeping any staged bytes for a Range resume).
Storing the `/download/...` page URL in the record's `url` field instead of the
direct file link therefore keeps a catalogue usable indefinitely.

The resulting catalogue carries `url` only for records where a download link
was found; everything else keeps metadata-only entries. The PS5 payload then
shows a **Download** button for those records and, after the download
completes, offers **Extract** for `.zip` archives (and reports the detected
type for `.rar`/`.7z`/`.iso` — extraction for those is not implemented yet).

## Output and the 2 MB cap

The PS5 server rejects catalogues larger than 2 MB. Most records are roughly
250-500 bytes, so about 4,000-6,000 fit. The scraper stops adding records at
`--max-bytes` (default 1.9 MB) and prints how many older records were omitted.
If the final file still exceeds 2 MB, narrow the filters or lower `--max-items`.

Records contain `source_url` and metadata only unless `url` was extracted:

- `title`, `platform`, `genre`, `developer`, `publisher`, `description`, `cover`
- `source: "romsfun.com"` and `source_url`
- `ownership_verified: false`
- `notes` plus `edition` for hacks, fan translations, homebrew, repacks and so on
- `url` (only with `--extract-urls`) when a direct archive link was resolved

The Store renders these as reference cards with a **View listing** link and,
when a `url` exists, a **Download** button. After a `.zip` download the console
shows an **Extract** action that unpacks into a `<name>_extracted` subfolder.

## Install on the PS5

Copy the generated `catalog.json` to `/data/RomNotSoFun/catalog.json` (next to
the downloads directory) or set `RNSF_CATALOG_FILE` to its location, then reload
the Store tab. The payload serves the file unchanged and never fetches the
catalogue itself; cover images load directly in your browser.

See [Catalogue import](CATALOGUE_IMPORT.md) for the record schema and the
offline importer.
