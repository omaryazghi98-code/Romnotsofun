# RomNotSoFun

A PS5 homebrew personal game-archive dashboard with **in-app downloads**. The
project is being built as a local-first preservation tool: it fetches files you
ask for directly onto the console, catalogues content you already keep, and
(eventually) tracks metadata and checksums for your own archive copies.

**Current stage: 0.3 — store catalog + in-app downloads.** The app runs as an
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
- A JSON API: health, download list, start, cancel and remove.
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

The offline importer accepts RomsFun listing URLs from a text file or HTML pages
that you saved manually in a browser. It extracts canonical URLs, Open Graph
metadata, page titles and supported JSON-LD fields. It does not crawl the site,
resolve file-hosting links, bypass anti-bot controls, or fetch game files.

```bash
python3 tools/catalogue_builder.py romsfun-links.txt --platform PS5 --region USA --output catalog.json
# Or parse a directory of browser-saved HTML pages:
python3 tools/catalogue_builder.py ./saved-romsfun-pages --platform PS5 --output catalog.json
```

The importer merges by canonical listing URL by default; use `--replace` to
rebuild. Copy the resulting `catalog.json` to `/data/RomNotSoFun/catalog.json`
on the PS5, then reload the Store. See [Catalogue import](docs/CATALOGUE_IMPORT.md)
for details and limitations. Imported entries are references only and begin
with `ownership_verified: false`.

## Build on Linux / WSL

Install the basic host tools:

```bash
sudo apt update
sudo apt install build-essential make python3 curl git openssl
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
release and set its location:

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make ps5
```

`make ps5` cross-compiles mbedTLS for the console first (same `make deps`
sources, built with the SDK toolchain) and then links it into the payload, so
HTTPS works on the console out of the box. The output is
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
| `GET` | `/api/downloads` | download root, capability, job list |
| `POST` | `/api/downloads` | start a download: `{"url":"...","filename":"..."}` |
| `POST` | `/api/downloads/<id>/cancel` | cancel a queued/running job |
| `DELETE` | `/api/downloads/<id>` | remove a finished job |

Job states: `queued`, `running`, `done`, `error`, `canceled`. `tls` is `null`
for plain HTTP, `false` for an unverified HTTPS connection (with an explanatory
`tls_note`), and `true` for a verified one.

## Environment variables

| Variable | Effect |
| --- | --- |
| `RNSF_DOWNLOAD_DIR` | override the download root (default: `/data/RomNotSoFun/downloads` on the console, `./downloads` on a host) |
| `RNSF_CATALOG_FILE` | path to the Store's `catalog.json` (default: `<download root>/../catalog.json`, then `./catalog.json`) |
| `RNSF_CA_BUNDLE` | PEM bundle used to verify HTTPS peers; `none` disables verification with an explicit note |
| `RNSF_TLS_INSECURE` | set to `1` to skip certificate verification entirely (testing only) |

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
Only entries with an explicitly supplied direct `url` show a Download action.
The importer never turns a listing page into a file URL. The server passes the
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
python3 -m unittest discover -s tests -p 'test_catalogue_builder.py'
```

## Project layout

```text
src/
  main.c            payload entry point
  http_server.c     allow-listed HTTP server + download API
  http_server.h
  downloads.c       background download engine (queue, HTTP client, storage)
  downloads.h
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
  embed_ui.py       embeds the UI into a C header
  host-smoke.py     host HTTP + HTTPS smoke test
docs/
  ARCHITECTURE.md
  DATA_MODEL.md
  ROADMAP.md
deps/               cloned mbedTLS (gitignored)
Makefile            host and PS5 build entry points
Makefile.ps5        PS5 Payload SDK build
```

## Network and data safety

The server binds to the console's network interfaces so another device on your
LAN can open the dashboard. Keep it on a trusted local network and do not
forward port `7070` to the public internet. The service has no authentication:
anyone who can reach the port can queue downloads to the console's storage.
The download engine fetches only what you ask it to, follows a bounded number
of redirects, and never serves arbitrary files back out of storage.

See [Architecture](docs/ARCHITECTURE.md), [Data model](docs/DATA_MODEL.md), and
[Roadmap](docs/ROADMAP.md).

## License

The project code is licensed under the MIT License. mbedTLS (used for HTTPS) is
a separate dependency under its own license and is not vendored here — it is
fetched at build time by `make deps`. The PS5 Payload SDK is a separate
dependency with its own license and is not vendored here.
