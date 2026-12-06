# Roadmap

## 0.1 — dashboard and service foundation

- [x] PS5 ELF payload entry point using the public PS5 Payload SDK build convention
- [x] Embedded local-network dashboard
- [x] Read-only health API
- [x] Host build and HTTP smoke test
- [ ] Verify the exact payload build and launch on the target PS5 setup

## 0.2 — local library index

- [ ] Configurable library roots (internal storage and user-attached USB volumes)
- [ ] Non-destructive, bounded folder scanner
- [ ] Versioned local metadata store
- [ ] Search, sort, platform filters, and file details
- [ ] Ignore rules and scan cancellation

## 0.3 — archive integrity

- [ ] Streaming SHA-256 implementation or pinned, auditable dependency
- [ ] Per-item verification state and timestamp
- [ ] Re-check and compare a second local copy
- [ ] Resumable verification queue with progress and cancellation

## 0.4 — preservation workflows

- [ ] Backup destination selection
- [ ] Copy with temporary destination name, verify, then promote
- [ ] Backup history and storage-space estimates
- [ ] Export/import the metadata catalogue

## Later, only after the read-only layers are reliable

- [ ] Optional console-specific integrations behind an adapter
- [ ] Optional emulator metadata and launch integration where the target runtime supports it
- [ ] Native-title packaging evaluation, separate from this payload edition

Every milestone should include host tests and explicit firmware/runtime validation before being marked complete.
