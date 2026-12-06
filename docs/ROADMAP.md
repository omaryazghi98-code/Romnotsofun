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
- [ ] Resume support for interrupted downloads

## 0.3 — local library index

- [ ] Configurable library roots (internal storage and user-attached USB volumes)
- [ ] Non-destructive, bounded folder scanner
- [ ] Versioned local metadata store
- [ ] Search, sort, platform filters, and file details
- [ ] Ignore rules and scan cancellation

## 0.4 — archive integrity

- [ ] Streaming SHA-256 implementation or pinned, auditable dependency
- [ ] Per-item verification state and timestamp
- [ ] Re-check and compare a second local copy
- [ ] Resumable verification queue with progress and cancellation

## 0.5 — preservation workflows

- [ ] Backup destination selection
- [ ] Copy with temporary destination name, verify, then promote
- [ ] Backup history and storage-space estimates
- [ ] Export/import the metadata catalogue

## Later, only after the read-only layers are reliable

- [ ] Optional console-specific integrations behind an adapter
- [ ] Optional emulator metadata and launch integration where the target runtime supports it
- [ ] Native-title packaging evaluation, separate from this payload edition

Every milestone should include host tests and explicit firmware/runtime validation before being marked complete.
