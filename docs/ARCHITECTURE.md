# Architecture

## Current shape

```text
PS5 ELF payload (or host binary)
  └── small HTTP server (C11, port 7070)
        ├── GET  /                     embedded dashboard HTML
        ├── GET  /api/health           service/version/capability status
        ├── GET  /api/catalog          raw catalog.json for the Store tab
        ├── GET  /api/storage          detected mounted volumes
        ├── GET  /api/library          read-only index + scan status
        ├── POST /api/library/scan     start bounded scan
        ├── POST /api/library/cancel   cooperative cancellation
        ├── POST /api/replace          loopback-only clean handover
        ├── GET  /api/downloads        job list + download root
        ├── POST /api/downloads        queue a new download
        ├── POST /api/downloads/<id>/cancel
        └── DELETE /api/downloads/<id> remove a finished job
              │
              ├── download engine (background pthread)
              └── library scanner (detached pthread, bounded depth/items/dirs)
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
- **Resume:** when a job is restored with a staged `.part`, the transfer opens
  that file for append and sends `Range: bytes=<size>-`. A `206` response is
  validated against the reported `Content-Range`; a `200` (server ignored the
  range) restarts the file from zero; a `416` whose `Content-Range: bytes *\/TOTAL`
  equals the staged size promotes the file without transferring anything.
- **Journal:** the job table is serialized to a versioned `download-jobs.json`
  next to the download root (`RNSF_JOB_JOURNAL` overrides) on every state
  change, via a temporary file, `fsync` and atomic rename. On startup the
  journal is loaded before the worker thread starts; `running` entries become
  `queued` again so an interrupted transfer resumes, and the next id is
  restored so ids are not reused.
- **TLS policy:** verify against `RNSF_CA_BUNDLE`, else a list of common host
  CA paths plus `/data/RomNotSoFun/ca-bundle.pem`; if no bundle exists the
  connection proceeds unverified and records an explicit `tls_note` shown in
  the UI. `RNSF_TLS_INSECURE=1` forces the unverified path for testing.
- **Timeouts:** 15 s connect (non-blocking + poll), 15 s per read/write via
  `SO_RCVTIMEO`/`SO_SNDTIMEO`.

## Single-instance and payload handover

Port 7070 is the singleton: the first process that binds it serves. Binding
happens before download-storage setup and before the library scan starts, so a
payload that is alive is always listening (or is visibly waiting for the port).
Only when `bind()` returns `EADDRINUSE` does the payload probe loopback to
identify the occupant; that probe uses a non-blocking `connect()` with `poll()`
and a 750 ms ceiling, so an unresponsive listener cannot stall startup.

If the occupant is a compatible RomNotSoFun instance, the payload requests
`POST /api/replace`. The server accepts that route only from `127.0.0.1` and
refuses while a download is queued or active; after a 202 response it closes
the listener and exits. The new payload retries `bind()` every 250 ms until the
port is free. If the occupant is a legacy build without the handover endpoint
(HTTP 404), the new payload keeps retrying for up to 20 seconds so the old one
can be unloaded, then exits with an actionable message. An unknown process on
7070 is never terminated. Startup decisions are appended to
`/data/RomNotSoFun/startup.log` (fallback `/tmp`) so a launch that never
reaches the listener is diagnosable.

## Read-only storage and library scanner

The scanner detects `/data`, `/mnt/usb0`–`/mnt/usb7`, and `/mnt/ext0`–`/mnt/ext1`
when those paths are mounted and accessible. It walks the internal data volume
and external volume roots with a four-directory depth limit, a 20,000-directory
cap, and a 512-item cap. It never follows symlinks or crosses nested filesystems.
Folder-game candidates require `sce_sys/param.json` and `eboot.bin`; title name
and ID are read from the metadata file where present. Common containers and
archives are listed by extension only. No image is mounted or modified. The
results are an inventory of accessible files, not a claim to enumerate every
protected installed PS5 title.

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
are authorized to use. That url may also be a RomsFun page (any URL containing
`/download/`): the download engine resolves it to the archive link on the page
before transferring, and resolves it again if the host refuses the link with
401/403/404/410, so signed and expiring file links stay fresh. Cover images are
loaded by the browser directly.

## Metadata catalogue import

The offline Python builder accepts listing URL lists and browser-saved HTML.
The optional live importer reads the site's public WordPress REST API and runs
outside the PS5 payload. It requires an explicit permission acknowledgement and
a readable robots policy, uses a same-site HTTPS allowlist and slow bounded
requests, and stops on HTTP 403/429. It extracts listing metadata only; it does
not follow download buttons, resolve file hosts, use browser cookies, or bypass
Cloudflare/challenges. It writes metadata-only entries with
`ownership_verified: false` and `source_url`, never a file `url`. The PS5
payload itself does not crawl third-party sites.

## HTTP boundary

The server accepts `GET`, `POST` and `DELETE` on an explicit allow-list of
paths. Request bodies are capped at 4 KiB, responses are built in bounded
buffers, and there is no generic filesystem path, proxy, or file-serving
endpoint — completed downloads are only visible as names and metadata through
the API, never re-served. Keep the service on a trusted LAN; do not expose it
through router port forwarding.
