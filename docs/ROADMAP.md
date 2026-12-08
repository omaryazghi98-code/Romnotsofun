# Roadmap

## 0.1 — dashboard and service foundation

- [x] PS5 ELF payload entry point using the public PS5 Payload SDK build convention
- [x] Embedded local-network dashboard
- [x] Read-only health API
- [x] Host build and HTTP smoke test
- [ ] Verify the exact payload build and launch on the target PS5 setup

## 0.2 — in-app downloads

- [x] Background download worker with queue, progress and cancellation
- [x] Plain HTTP client: redirects, Content-Length, chunked encoding
- [x] Optional HTTPS via mbedTLS (`make deps` for host, cross-built for PS5)
- [x] TLS verification policy with explicit unverified-connection notes
- [x] Safe filename derivation, sanitisation, collision handling, `.part` staging
- [x] Download API: list / start / cancel / remove
- [x] Downloads tab in the dashboard with live progress
- [x] Host smoke tests for HTTP, cancellation and all four TLS behaviours
- [ ] Launch the payload on real hardware and fetch a file from the console's own browser
- [x] Resume support for interrupted downloads (HTTP `Range` from the staged `.part`)
- [x] Durable download-job journal so queued/running jobs survive a payload restart

## 0.3 — store catalog

- [x] `catalog.json` format (title/url/platform/genre/size/cover/file/notes)
- [x] `GET /api/catalog` endpoint with size cap, JSON sanity check and
      `RNSF_CATALOG_FILE` / console-path / cwd resolution
- [x] Store tab: cover grid, search, sort, one-click download into the engine
- [x] Sample catalog template and smoke-test coverage (serve, download,
     404 when missing,400 when malformed)
- [ ] Cover caching/proxy so the console does not depend on remote hotlinking
- [ ] Optional pagination for catalogs with thousands of items

## 0.4 — local library index and safe payload updates

- [x] Detect accessible internal `/data`, USB `/mnt/usb0`–`usb7`, and extended `/mnt/ext0`–`ext1` mounts
- [x] Non-destructive bounded scanner for game folders and recognized archive/container files
- [x] Folder-game title metadata from `sce_sys/param.json` + `eboot.bin`
- [x] Searchable library and storage-capacity dashboard
- [x] Scan progress and cooperative cancellation
- [x] Build version/commit shown in the dashboard and health API
- [x] Port-based single-instance enforcement, loopback-only graceful handover, legacy-instance wait window, and persistent startup diagnostics
- [x] Permission/robots-gated metadata-only REST API importer with console/type/search filters; stops on site blocks
- [ ] Validate scanning and update handover on physical PS5 firmware/loader combinations
- [ ] Persistent scan index, checksums and per-title ownership confirmation

## 0.5 — archive integrity

- [ ] Streaming SHA-256 implementation or pinned, auditable dependency
- [ ] Per-item verification state and timestamp
- [ ] Re-check and compare a second local copy
- [ ] Resumable verification queue with progress and cancellation

## 0.6 — preservation workflows

- [ ] Backup destination selection
- [ ] Copy with temporary destination name, verify, then promote
- [ ] Backup history and storage-space estimates
- [ ] Export/import the metadata catalogue

## Later, only after the read-only layers are reliable

- [ ] Optional console-specific integrations behind an adapter
- [ ] Optional emulator metadata and launch integration where the target runtime supports it
- [ ] Native-title packaging evaluation, separate from this payload edition

Every milestone should include host tests and explicit firmware/runtime validation before being marked complete.
