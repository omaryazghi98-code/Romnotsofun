# RomsFun metadata scraper

The live sitemap importer is in `tools/romsfun_scraper.py`. It collects only
listing-page metadata (title, cover, description, release date, genre,
publisher, developer, source URL). It never resolves external file-host URLs or
stores a game-download URL.

## Before live use

Check the current terms and permissions for the exact domain, `romsfun.com`.
Live mode requires the explicit `--confirm-site-permission` acknowledgement,
a readable `robots.txt`, an allowed robots policy, and an advertised or
explicitly supplied same-site HTTPS sitemap. The importer uses a slow request
interval (minimum three seconds), bounds the number of pages, and stops on
HTTP 403/429 or challenges. It does not use browser cookies, solve CAPTCHAs,
bypass Cloudflare, rotate identities, or retry blocked pages.

If the site does not permit automated extraction, do not run live mode. Use
the offline importer in `tools/catalogue_builder.py` with URLs or HTML pages
you have permission to use, or obtain a metadata export / written permission
from the site's operator first.

## Run

From the repository root, after confirming permission:

```powershell
py tools/romsfun_scraper.py --confirm-site-permission --output catalog.json --max-pages 100 --delay 3
```

If the site's robots.txt advertises no sitemap, the tool stops rather than
guessing or crawling site navigation. An approved sitemap can be supplied:

```powershell
py tools/romsfun_scraper.py --confirm-site-permission --sitemap-url https://romsfun.com/approved-sitemap.xml --output catalog.json
```

Imported entries contain `source_url` and metadata only. Their
`ownership_verified` flag remains `false`; a listing is not proof of ownership.
The Store shows a View listing link and no Download button until a separate
authorized direct-file URL is supplied by the user.
