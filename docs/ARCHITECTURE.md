# Architecture

## Current shape

```text
PS5 ELF payload (or host binary)
  └── small HTTP server (C11, port 7070)
        ├── GET  /                     embedded dashboard HTML
        ├── GET  /api/health           service/version/capability status
        ├── GET  /api/catalog          raw catalog.json for the Store tab
        ├── GET  /api/downloads        job list + download root
        ├── POST /api/downloads        queue a new download
        ├── POST /api/downloads/<id>/cancel
        └── DELETE /api/downloads/<id> remove a finished job
              │
              └── download engine (background pthread)
                    ├── URL parse → DNS → connect (15 s timeout)
                    ├── optional TLS (mbedTLS) with verification policy
                    ├── HTTP/1.1 GET, bounded redirects, chunked or
                    │   Content-Length body decoding
                    └── <root>/<filename>.part → fsync → rename → final file

Browser on the same LAN (or the console's own browser)
  └── HTML + CSS + vanilla JavaScript, polls the API once per second
        └── Store tab renders metadata references and authorized file entries;
            only entries with an explicit direct-file URL can be queued
```

The dashboard is embedded into the ELF at build time. This keeps deployment to
a single payload and avoids depending on a particular current working directory
or separately mounted web-root. Downloads never touch the browser: the engine
runs inside the payload, opens its own outbound connections, and writes to
console storage directly, so the console needs no PC or side server.

## Download engine

- **Queue:** up to 32 job records in memory; one worker thread drains the
  oldest queued job at a time. Progress, state and cancellation flags are
  guarded by a single mutex; no blocking I/O happens while the lock is held.
- **Transfers:** `http://` always available, `https://` when the build links
  mbedTLS (`make deps`). Redirects up to 5 hops (absolute, scheme-relative,
  absolute-path and relative Locations). Bodies are streamed in 16 KiB chunks —
  multi-gigabyte files never sit in memory.
- **Atomicity:** data is written to `<name>.part` and renamed only after a
  complete, verified-length transfer. Cancels and errors delete the partial
  file. Existing files are never overwritten — a ` (1)` style suffix is added.
- **TLS policy:** verify against `RNSF_CA_BUNDLE`, else a list of common host
  CA paths plus `/data/RomNotSoFun/ca-bundle.pem`; if no bundle exists the
  connection proceeds unverified and records an explicit `tls_note` shown in
  the UI. `RNSF_TLS_INSECURE=1` forces the unverified path for testing.
- **Timeouts:** 15 s connect (non-blocking + poll), 15 s per read/write via
  `SO_RCVTIMEO`/`SO_SNDTIMEO`.

## Planned separation of concerns

1. **Presentation:** browser UI, navigation, search, filters, and accessible status feedback.
2. **HTTP/API:** small allow-listed routes, request validation, bounded responses, and explicit error codes.
3. **Library core:** platform-neutral title metadata, collection records, and scan results.
4. **Storage adapters:** enumerate configured roots and attached volumes; initially read-only.
5. **Integrity:** streaming SHA-256, size checks, and verification history.
6. **PS5 adapter:** SDK/firmware-specific filesystem and console integrations kept outside the portable library core.

## Design constraints

- Local-first: no account, cloud service, or remote database is required.
- Content-neutral: the catalogue stores metadata and paths; it does not ship or host game content, and it downloads only user-supplied URLs.
- User-selected roots: a scanner must never recursively walk the whole console filesystem by default.
- Safe paths: canonicalize selected roots, reject traversal, and do not follow symlinks outside approved roots.
- Bounded work: stream large files in fixed-size chunks; never load a multi-gigabyte image into memory.
- Explicit confirmation: any future move, delete, restore, mount, or install operation needs a preview and confirmation step.
- Firmware-aware: platform calls are isolated behind adapters and report unsupported operations rather than silently guessing.

## Store catalog

The catalog is a plain `catalog.json` the user maintains — the server never
fetches it from the network and never rewrites it. Resolution order:
`RNSF_CATALOG_FILE`, then `<download root>/../catalog.json` (console-friendly),
then `./catalog.json`. Responses are capped at 2 MB, must look like JSON, and
are passed through byte-for-byte; item filtering (title present) happens in the browser. Metadata-only records
may include source_url, cover, description, platform, region and publisher.
They render a View listing link, not a download action. A separate direct-file
url is optional and only enables Download when the user has supplied a URL they
are authorized to use. Cover images are loaded by the browser directly.

## Metadata catalogue import

The Python catalogue builder is a separate offline tool. It accepts a text list
of RomsFun listing URLs or HTML pages manually saved by the user, extracts
canonical URL and available page metadata, and writes a versioned JSON file.
It does not crawl RomsFun, request download pages, resolve file-hosting URLs,
or bypass anti-bot controls. This keeps the PS5 payload free of a third-party
scraper and keeps metadata import outside the console's request loop.

## HTTP boundary

The server accepts `GET`, `POST` and `DELETE` on an explicit allow-list of
paths. Request bodies are capped at 4 KiB, responses are built in bounded
buffers, and there is no generic filesystem path, proxy, or file-serving
endpoint — completed downloads are only visible as names and metadata through
the API, never re-served. Keep the service on a trusted LAN; do not expose it
through router port forwarding.
