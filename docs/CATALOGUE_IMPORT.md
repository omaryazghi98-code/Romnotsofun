# Catalogue import

RomNotSoFun can build a metadata-only Store catalogue from RomsFun listing URLs
or HTML pages that you have saved manually in a browser.

## Import modes

The offline importer below accepts URL lists and HTML pages saved manually in a
browser. A separate live importer is available in
[ROMSFUN_SCRAPER.md](ROMSFUN_SCRAPER.md). It reads the site's public WordPress
REST API, which works even though the site's sitemaps are blocked. Live mode
requires an explicit permission acknowledgement and an accessible robots.txt
policy that allows the API requests. Confirm the current terms for the exact
domain before using it. It stops on HTTP 403/429 and never bypasses Cloudflare,
solves challenges, uses browser cookies, resolves file-host URLs or fetches
files. If permission or robots access is unclear, use the offline mode.

## Quick start

Create a text file named romsfun-links.txt, with one RomsFun listing URL per
line. Blank lines and lines beginning with # are ignored.

    https://romsfun.com/example-game/
    https://romsfun.com/another-game/

Run:

    python3 tools/catalogue_builder.py romsfun-links.txt --platform PS5 --region USA --output catalog.json

This creates stable metadata records using each URL slug as a fallback title.
For richer metadata, save individual listing pages as HTML in your browser,
then import the saved files or their containing directory:

    python3 tools/catalogue_builder.py ./saved-romsfun-pages --platform PS5 --output catalog.json

The parser reads canonical URL, Open Graph/Twitter metadata, the page title,
and supported JSON-LD VideoGame fields. It ignores non-RomsFun canonical hosts.
It makes no network requests.

By default, new records merge into an existing output catalogue by canonical
listing URL. Pass --replace to rebuild it from scratch. Output is written
atomically through a temporary file.

## Catalogue records

Imported entries contain source_url and metadata, but deliberately do not
contain a direct-download url. They appear in the Store as reference-only cards
with a View listing link. The Store only shows a Download action when you
separately add a direct file URL that you are authorized to use.

ownership_verified always starts as false. A catalogue listing is not proof
that you own a game or have permission to download it.

## Install on the PS5

Copy the generated catalog.json to the console's catalogue path (by default
/data/RomNotSoFun/catalog.json, alongside the downloads directory), or set
RNSF_CATALOG_FILE to its location. Reload the Store tab.
