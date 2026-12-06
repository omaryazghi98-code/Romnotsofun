# Architecture

## Current shape

```text
PS5 ELF payload
  └── small HTTP server (C11, port 7070)
        ├── GET /             embedded dashboard HTML
        └── GET /api/health   service/version status

Browser on the same LAN
  └── HTML + CSS + vanilla JavaScript
```

The dashboard is embedded into the ELF at build time. This keeps deployment to a single payload and avoids depending on a particular current working directory or separately mounted web-root.

## Planned separation of concerns

1. **Presentation:** browser UI, navigation, search, filters, and accessible status feedback.
2. **HTTP/API:** small allow-listed routes, request validation, bounded responses, and explicit error codes.
3. **Library core:** platform-neutral title metadata, collection records, and scan results.
4. **Storage adapters:** enumerate configured roots and attached volumes; initially read-only.
5. **Integrity:** streaming SHA-256, size checks, and verification history.
6. **PS5 adapter:** SDK/firmware-specific filesystem and console integrations kept outside the portable library core.

## Design constraints

- Local-first: no account, cloud service, or remote database is required.
- Content-neutral: the catalogue stores metadata and paths; it does not ship or host game content.
- User-selected roots: a scanner must never recursively walk the whole console filesystem by default.
- Read-only first: scanning and hashing precede any operation that changes files.
- Safe paths: canonicalize selected roots, reject traversal, and do not follow symlinks outside approved roots.
- Bounded work: stream large files in fixed-size chunks; never load a multi-gigabyte image into memory.
- Explicit confirmation: any future move, delete, restore, mount, or install operation needs a preview and confirmation step.
- Firmware-aware: platform calls are isolated behind adapters and report unsupported operations rather than silently guessing.

## HTTP boundary

The initial server accepts only `GET`, serves two exact UI paths, and exposes one exact health route. It has no generic filesystem path, proxy, or download endpoint. Keep the service on a trusted LAN; do not expose it through router port forwarding.
