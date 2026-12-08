# RomNotSoFun

A PS5 homebrew personal game-archive dashboard with **in-app downloads**. The
project is being built as a local-first preservation tool: it fetches files you
ask for directly onto the console, catalogues content you already keep, and indexes accessible local archive files without modifying them.

**Current development line: 0.5 — priority Downloads inventory and archive-engine rebuild.** The app runs as an
ELF payload on the console: its dashboard, its store and its downloads all
happen on the PS5 itself. No PC and no side-serving web server is required —
open the dashboard from any browser on your LAN (including the console's own
browser) and fetched files are written straight to console storage.

## What exists now

- A C11 HTTP service for the PS5 payload SDK (port `7070`).
- A responsive dashboard with Overview, Library, **Downloads** and Storage.
- A **Store** tab that browses a `catalog.json` you control (covers, search,
  sort), including metadata-only game references and authorized file entries:
  - download actions appear only when an entry has a direct file URL you are authorized to use
  - metadata-only entries link to their source listing and never become download links automatically
  - see [`examples/catalog.sample.json`](examples/catalog.sample.json) and [`examples/catalog.metadata.sample.json`](examples/catalog.metadata.sample.json)
- A download engine that runs **on the console**:
  - `http://` and `https://` URLs (HTTPS via mbedTLS when built with `make deps`)
  - background worker thread with a job queue, progress and cancellation
  - redirects (up to 5), `Content-Length` and chunked transfer decoding
  - safe filename derivation, collision avoidance, `.part` staging
  - **optional HTTP proxy pool** for downloads: authenticated `http://` proxies,
    `CONNECT` for HTTPS, up to 8 entries pinned per download and persisted
    locally; see [Download proxy](docs/DOWNLOAD_PROXY.md)
  - **resumable transfers**: an interrupted download continues from the staged
    `.part` with an HTTP `Range` request instead of starting over
  - **durable job journal**: the queue and each job's staged file name are
    written to `download-jobs.json` (temp file + atomic rename), so jobs and
    their progress survive a payload restart; jobs that were in flight are
    re-queued and resumed automatically
- Read-only library and storage scanner for accessible internal `/data`, USB `/mnt/usb0`–`usb7`, and extended `/mnt/ext0`–`ext1` mounts. It identifies folder games through `sce_sys/param.json` + `eboot.bin`, prioritizes the configured Downloads folder, and indexes every regular file there (including unfamiliar extensions).
- Background libarchive extraction for ZIP/DEFLATE, RAR/RAR5, 7-Zip, TAR, gzip, XZ, bzip2 and Zstandard, with a staging directory, cancellation, path traversal/link rejection and strict entry/expanded-size limits. Original archives are retained.
- Port-based single-instance enforcement plus loopback-only payload handover. The payload binds port 7070 before any storage or scanner work, so a running process always has a reachable dashboard. If the port is busy it identifies the occupant with a timeout-bounded loopback probe; a newer ELF asks the running copy to exit cleanly, and the handover is refused while downloads are active. A 0.3.x build predates the endpoint, so the first 0.4.x update needs a full restart or a manual unload; the waiting payload takes the port as soon as the old one is gone. Startup diagnostics go to `/data/RomNotSoFun/startup.log`.
- Build version and commit exposed through `/api/health` and displayed in the dashboard header.
- A JSON API: health, storage volumes, library scan/list/cancel, download list/start/cancel/remove, archive queue/progress/cancel, and local payload replacement.
- A host build and a smoke test that exercises plain HTTP **and** HTTPS
  (strict verification failure, insecure mode, missing-CA behaviour, and a
  trusted-CA success case) before anything is tried on the console.

## How to use it without a PC

1. Build and deploy the payload to your console (`make deploy`, see below).
2. Open `http://<console-ip>:7070` from any browser on the same network — the
   PS5's own built-in browser works, so the console is self-sufficient.
3. In the **Downloads** tab, paste a direct file URL. The console itself fetches
   the file and stores it under its download root (printed at startup, e.g.
   `/data/RomNotSoFun/downloads` on the console, `./downloads` on a host build).

Nothing is uploaded anywhere; the app only pulls the URLs you give it. Only
download content you have the right to use.

## Build a metadata catalogue

Two importers are available:

- `tools/romsfun_scraper.py` reads the site's public WordPress REST API and is
  the recommended way to populate the Store. It supports console, type, search
  and date filters.
- `tools/catalogue_builder.py` works offline from a URL list or HTML pages you
  saved in a browser.

Live mode is permission-gated: it requires an explicit confirmation flag, an
accessible `robots.txt` that allows the API requests, and slow bounded requests.
It stops on HTTP 403/429 and never solves challenges, uses cookies, resolves
external download hosts, or fetches game files. Confirm the site's current
terms before using live mode.

```bash
# Discover filters
python3 tools/romsfun_scraper.py --list-consoles
python3 tools/romsfun_scraper.py --list-types

# Live: newest PS2 records, merged into catalog.json
python3 tools/romsfun_scraper.py --confirm-site-permission --console ps2 --max-items 500 --output catalog.json

# Offline: import listing URLs or browser-saved HTML
python3 tools/catalogue_builder.py romsfun-links.txt --platform PS5 --region USA --output catalog.json
python3 tools/catalogue_builder.py ./saved-romsfun-pages --platform PS5 --output catalog.json
```

Both importers merge by listing URL by default; use `--replace` to rebuild. The
PS5 server rejects catalogues over 2 MB, so the live scraper stops adding older
records at `--max-bytes` (default 1.9 MB) and reports how many it omitted. Copy
the resulting `catalog.json` to `/data/RomNotSoFun/catalog.json` on the PS5,
then reload the Store. See [Catalogue import](docs/CATALOGUE_IMPORT.md) for
details and limitations. Imported entries are references only and begin with
`ownership_verified: false`; they never contain a file-host link (the live
scraper's `--extract-urls` stores a stable RomsFun `/download/` page URL that
the payload resolves at download time). The live
importer is documented in [ROMSFUN_SCRAPER.md](docs/ROMSFUN_SCRAPER.md);
storage scanning is documented in [STORAGE_SCANNING.md](docs/STORAGE_SCANNING.md), and extraction behavior and limits are described in [ARCHIVE_ENGINE.md](docs/ARCHIVE_ENGINE.md).

## Build on Linux / WSL

Install the basic host tools:

```bash
sudo apt update
sudo apt install build-essential make python3 curl git openssl libarchive-dev
```

Build the host version and run it:

```bash
make host
./build/romnotsofun-host
```

The first `make host` fetches and builds mbedTLS automatically (you can also
run `make deps` yourself); this enables HTTPS downloads. Use
`HOST_TLS=0 make host` for an HTTP-only build — it refuses `https://` URLs and
reports `https: false` in the API. Open `http://127.0.0.1:7070` on the same
machine. Stop the process with `Ctrl+C`.

## Build for PS5

Install a current [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk)
release and overlay the pinned [PacBrew v0.41.1 ports bundle](https://github.com/ps5-payload-dev/pacbrew-repo/releases/tag/v0.41.1)
to provide static libarchive, zlib, bzip2, liblzma and zstd libraries. The
release workflow verifies the bundle SHA-256 and extracts only the required
headers and static libraries. Then set the SDK location:

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make ps5
```

`make ps5` cross-compiles mbedTLS for the console first (same `make deps`
sources, built with the SDK toolchain) and then links it into the payload, so
HTTPS works on the console out of the box. The archive engine links against
the PacBrew static libraries. The output is
`build/ps5/romnotsofun.elf`.

With a compatible ELF loader already running on the console, deploy it using
the SDK helper:

```bash
make deploy PS5_HOST=192.168.1.100
```

Then open `http://192.168.1.100:7070` from a device on the same LAN (or the
console's own browser). Replace the example IP with the console's LAN address.
The HTTP service listens on port `7070`; the ELF loader's port is a separate
setting (`PS5_PORT`, default `9021`).

Firmware, loader, and SDK compatibility are separate from whether the host
build succeeds. Validate the resulting ELF with the exact homebrew environment
on the target console; this repository does not bundle an exploit, loader,
firmware, or console keys.

## HTTP API

| Method | Path | Purpose |
| --- | --- | --- |
| `GET` | `/` | embedded dashboard |
| `GET` | `/api/health` | name, version, status, `https` capability |
| `GET` | `/api/catalog` | raw `catalog.json` for the Store tab (≤ 2 MB) |
| `GET` | `/api/storage` | mounted internal, USB and extended volumes |
| `GET` | `/api/library` | current read-only scan status and indexed items |
| `POST` | `/api/library/scan` | start a bounded library scan |
| `POST` | `/api/library/cancel` | request scan cancellation |
| `POST` | `/api/replace` | loopback-only graceful payload handover (blocked during downloads, extraction or storage scans) |
| `GET` | `/api/downloads` | download root, capability, job list |
| `GET` | `/api/archive/jobs` | archive engine version and extraction jobs |
| `POST` | `/api/archive/extract` | queue extraction: `{"path":"..."}` |
| `POST` | `/api/archive/jobs/<id>/cancel` | cancel extraction |
| `POST` | `/api/downloads` | start a download: `{"url":"...","filename":"..."}` |
| `POST` | `/api/downloads/<id>/cancel` | cancel a queued/running job |
| `DELETE` | `/api/downloads/<id>` | remove a finished job |

Job states: `queued`, `running`, `done`, `error`, `canceled`. `tls` is `null`
for plain HTTP, `false` for an unverified HTTPS connection (with an explanatory
`tls_note`), and `true` for a verified one. `resumed_from` reports how many
bytes were already staged when a `Range` resume began (`0` for a fresh
transfer). Jobs restored from the journal keep their original `id`.

File hosts often hand out signed, time-limited links (a `?e=<unix-time>&s=<signature>`
suffix). A download URL that is a RomsFun page (or contains `/download/`) is
used as a listing page: the engine fetches it, takes the first archive link it
points at, and — when the host refuses that link with `401`/`403`/`404`/`410`
— resolves the page again and retries (twice at most). Storing the page URL in
the catalogue therefore keeps the signature fresh. A direct file URL cannot be
refreshed; when it expires the job fails with a "link refused" error and needs
a new URL.

## Environment variables

| Variable | Effect |
| --- | --- |
| `RNSF_DOWNLOAD_DIR` | override the download root (default: `/data/RomNotSoFun/downloads` on the console, `./downloads` on a host) |
| `RNSF_CATALOG_FILE` | path to the Store's `catalog.json` (default: `<download root>/../catalog.json`, then `./catalog.json`) |
| `RNSF_JOB_JOURNAL` | path to the durable download-job journal (default: `<download root>/../download-jobs.json`) |
| `RNSF_LINK_PAGE_HOSTS` | semicolon-separated extra hosts whose extension-less URLs are treated as listing pages (host testing aid) |
| `RNSF_CA_BUNDLE` | PEM bundle used to verify HTTPS peers; `none` disables verification with an explicit note |
| `RNSF_TLS_INSECURE` | set to `1` to skip certificate verification entirely (testing only) |
| `RNSF_STARTUP_LOG` | override the startup-log path (default: `/data/RomNotSoFun/startup.log`, then `/tmp/romnotsofun-startup.log`; mainly useful for host tests) |
| `RNSF_SCAN_ROOTS` | optional semicolon-separated scanner roots for host testing; not needed on PS5 |

Without any CA bundle, HTTPS still connects but is recorded as unverified and
the dashboard shows a warning badge — the console does not ship a host CA file,
so drop one at `/data/RomNotSoFun/ca-bundle.pem` or set `RNSF_CA_BUNDLE` to get
full verification.

## Store catalog format

The Store tab reads a single JSON file you write yourself. Copy
`examples/catalog.sample.json`, replace the placeholders with files you have
the right to download (your own rips, homebrew, freeware), and point
`RNSF_CATALOG_FILE` at it — or drop it next to the download root as
`catalog.json` (on the console: `/data/RomNotSoFun/catalog.json`).

```json
{
  "name": "My Collection",
  "items": [
    {
      "title": "Example Title",
      "url": "https://your-host.example/file.pkg",
      "platform": "PS5",
      "genre": "Homebrew",
      "size": 10485760,
      "cover": "https://your-host.example/cover.jpg",
      "file": "example.pkg",
      "notes": "optional"
    }
  ]
}
```

Every item needs `title`. The direct-download `url` is optional: without it,
a record can still appear as a metadata-only card with a `source_url` link.
Only entries with an explicitly supplied `url` show a Download action; it may be
a direct file URL or a RomsFun `/download/` page, which the engine resolves to a
fresh file link. The server passes the
catalogue through unchanged, rejects files over 2 MB or that are not JSON, and
never fetches the catalogue itself — covers are loaded directly by the browser.

## Development commands

```bash
make help       # list project targets
make deps       # fetch + build mbedTLS (HTTPS support)
make host       # build the PC smoke-test version
make ps5        # cross-compile the PS5 payload (with console mbedTLS)
make deploy     # build and send the payload to a reachable PS5 ELF loader
make ui         # regenerate the embedded dashboard header
make clean      # remove generated outputs
```

Run the host smoke test and catalogue importer tests:

```bash
make host && python3 tools/host-smoke.py build/romnotsofun-host
python3 -m unittest discover -s tests -p 'test_*.py'
```

## Project layout

```text
src/
  main.c            payload entry point
  http_server.c     allow-listed HTTP server + download API
  http_server.h
  downloads.c       background download engine (queue, HTTP client, storage)
  downloads.h
  library.c         bounded read-only internal/USB/extended storage scanner
  library.h
  singleton.c       port probe + local API handover to prevent duplicate servers
  singleton.h
  startup_log.c     persistent startup diagnostics (/data with /tmp fallback)
  startup_log.h
  notify.c          PS5 toast notifications + LAN IPv4 discovery
  notify.h
  build_info.h      compile-time version and source commit
  tls.h             optional TLS surface (stubbed out without mbedTLS)
  tls_mbedtls.c     mbedTLS backend
  web_ui.h          generated from ui/index.html
ui/
  index.html        dashboard UI (no external JS/CSS dependencies)
examples/
  catalog.sample.json  template for authorized direct-file entries
  catalog.metadata.sample.json  template for metadata-only references
tools/
  catalogue_builder.py  offline metadata catalogue importer
  romsfun_scraper.py    permission/robots-gated metadata-only REST API importer
  embed_ui.py       embeds the UI into a C header
  host-smoke.py     host HTTP + HTTPS smoke test
docs/
  ARCHITECTURE.md
  CATALOGUE_IMPORT.md
  ROMSFUN_SCRAPER.md
  STORAGE_SCANNING.md
  DATA_MODEL.md
  ROADMAP.md
deps/               cloned mbedTLS (gitignored)
Makefile            host and PS5 build entry points
Makefile.ps5        PS5 Payload SDK build
```

## Updating from 0.3.x

The first 0.4.x payload cannot take over from a 0.3.x build: 0.3.x has no
`POST /api/replace` endpoint. Fully restart the PS5 (not Rest Mode) or unload
the old payload before sending the new ELF. The new payload binds port 7070
first; if a legacy instance owns the port it waits up to 20 seconds for that
instance to disappear, then exits with an actionable message. You do not need
to resend the new ELF after unloading the old one: the waiting payload takes
the port as soon as it is free.

Check the running version at `http://<console-ip>:7070/api/health` (plain
HTTP, not HTTPS). The payload also shows a console notification with the exact
`http://<lan-ip>:7070` address once it is serving, and reports a failed bind or
a busy port. Every startup stage is appended to
`/data/RomNotSoFun/startup.log` (with `/tmp` as a fallback), so a launch that
never binds the port leaves a trace.

## Network and data safety

The server binds to the console's network interfaces so another device on your
LAN can open the dashboard. Keep it on a trusted local network and do not
forward port `7070` to the public internet. The service has no authentication:
anyone who can reach the port can queue downloads to the console's storage.
The download engine fetches only explicit URLs you supply, follows a bounded
number of redirects, and never serves arbitrary files back out of storage.
The scanner is read-only, depth-limited and excludes common system locations.
It can only see paths exposed to the payload; it is not a complete inventory of
protected PS5-installed titles. The service remains unauthenticated, so keep it
on a trusted LAN. The first update from a pre-handover ELF requires a full
restart or a manual unload; subsequent builds hand over cleanly. If a launch
fails before the port opens, read `/data/RomNotSoFun/startup.log`.

See [Architecture](docs/ARCHITECTURE.md), [Data model](docs/DATA_MODEL.md), and
[Roadmap](docs/ROADMAP.md).

## License

The project code is licensed under the MIT License. mbedTLS (used for HTTPS) is
a separate dependency under its own license and is not vendored here — it is
fetched at build time by `make deps`. The PS5 Payload SDK is a separate
dependency with its own license and is not vendored here.
