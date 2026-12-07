# Downloads and archive extraction engine

RomNotSoFun treats network transfers, local files and extraction as separate operations.

## Existing Downloads inventory

The read-only scanner indexes every regular file below the configured Downloads directory, including files from older payload builds and files copied to the console. It prioritizes that directory before other storage roots, scans it to depth 8, and labels recognized formats. The inventory is capped at 2,048 entries and 20,000 visited directories. Scanning never changes, deletes or renames files.

## Archive support

The extraction engine uses the statically linked libarchive library. It supports common ZIP (including DEFLATE), RAR/RAR5, 7-Zip, TAR, gzip, XZ, bzip2 and Zstandard formats when the corresponding format and filter are present in the linked library. Multi-volume archives are not assembled automatically; password-protected archives are not supported.

The engine is marked ready during normal payload startup, but it does not create its worker thread then. The single archive worker is created lazily when the first extraction is queued. Later requests are serialized through that worker. This keeps archive-thread creation out of the PS5 dashboard startup path. The /api/health endpoint reports archive_worker=false until the first extraction request, while /api/archive/jobs reports the same state as worker_started.

Queue an extraction for an existing file inside Downloads:

```http
POST /api/archive/extract
Content-Type: application/json

{"path":"/data/RomNotSoFun/downloads/example.zip"}
```

The response contains a job ID. Read progress and results with `GET /api/archive/jobs`; cancel a queued or running job with `POST /api/archive/jobs/{id}/cancel`. Completed download cards also expose an Extract action through `POST /api/downloads/{id}/extract`, which queues the same archive job without requiring a separate inventory scan.

The archive remains in place. Extraction writes into a private staging directory under Downloads, then atomically renames that directory to `{archive-name}_extracted` after a successful read. An existing destination is never overwritten.

## Safety limits

- Source files must be regular files beneath the configured Downloads directory; every path component is checked with `lstat` and symbolic links are rejected.
- Archive member names with absolute paths, parent traversal, backslashes, drive separators or control characters are rejected; harmless `.` components such as the common TAR `./folder/file` prefix are normalized.
- Symlinks, hard links, device nodes, FIFOs and other special entries are rejected.
- Output files are created exclusively; no archive entry can overwrite an existing file.
- File permissions are reduced to conservative owner/group/world read/execute bits; group/world write permissions are removed.
- A job is limited to 50,000 entries and 64 GiB of expanded data.
- Extraction runs in a single background worker with eight retained jobs; cancellation and failure remove the staging tree.
- The source archive is never deleted or rewritten. PKG/FPKG files are not installed and ISO/CHD images are not mounted.

This is a file extractor, not a package installer or game launcher. Hardware testing on the PS5 remains necessary to validate filesystem mount behavior and performance.
