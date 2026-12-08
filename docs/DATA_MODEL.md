# Proposed library data model

The initial service does not persist catalogue records yet. This document defines the shape to use when the local index is added.

## Store catalog item (`catalog.json`,0.3)

The Store reads this file directly; the server passes it through untouched.

| Field | Type | Purpose |
| --- | --- | --- |
| `name` | string? | collection display name shown in the Store toolbar |
| `version` | integer? | format version, currently `1` |
| `items` | array | catalog entries |
| `items[].title` | string | **required** display title |
| `items[].url` | string? | optional direct file URL, or a RomsFun listing/download page the engine resolves to a fresh file link; only present for user-authorized downloads |
| `items[].source_url` | string? | source listing/reference URL for metadata-only cards |
| `items[].source` | string? | metadata provider label |
| `items[].ownership_verified` | boolean? | user-maintained ownership flag; imported records default to `false` |
| `items[].description` | string? | short game description |
| `items[].release_date` | string? | release date when available |
| `items[].publisher` | string? | publisher when available |
| `items[].developer` | string? | developer when available |
| `items[].platform` | string? | platform chip (`PS5`, `PS4`, …) |
| `items[].genre` | string? | genre chip, also searchable |
| `items[].size` | integer? | expected size in bytes (shown via `fmtBytes`) |
| `items[].cover` | string? | cover image URL loaded by the browser |
| `items[].file` | string? | suggested filename passed to the download engine |
| `items[].notes` | string? | short free-text line on the card |

Items missing `title` are skipped by the UI. An item with `source_url` but no
`url` is metadata-only and renders a View listing action. Only an explicit
`url` field renders a Download action. The server enforces a 2 MB file cap and
a JSON-shaped payload, nothing more — see the two examples in `examples/`.

## Local library item (in-memory scan result, 0.4)

| Field | Type | Purpose |
| --- | --- | --- |
| `id` | integer | scan-local sequential identifier |
| `title` | string | title from folder metadata or filename fallback |
| `title_id` | string? | title ID read from `sce_sys/param.json` or inferred from path |
| `format` | string | `folder`, `ffpfsc`, `ffpfs`, `ffpkg`, `exfat`, `pkg`, `archive` |
| `storage` | string | user-facing source volume label |
| `path` | string | full path visible to the payload |
| `size_bytes` | integer | file size; folder size is not measured in this milestone |
| `is_directory` | boolean | folder candidate vs file container |

## Storage volume (in-memory scan result, 0.4)

| Field | Type | Purpose |
| --- | --- | --- |
| `mount` | string | mounted path such as `/data` or `/mnt/usb0` |
| `label` | string | Internal SSD, USB storage, Extended storage |
| `kind` | string | `internal`, `usb`, `extended` |
| `total_bytes` | integer | total filesystem capacity where available |
| `available_bytes` | integer | currently available space |
| `present` | boolean | volume was accessible at last scan |

Scan results are in memory and are rebuilt on demand/startup; they are not a
persistent ownership database.

## Download job (in-memory, 0.2)

Download jobs live only in process memory and disappear on restart. The API
represents them as:

| Field | Type | Purpose |
| --- | --- | --- |
| `id` | integer | monotonically increasing job id |
| `state` | enum | `queued`, `running`, `done`, `error`, or `canceled` |
| `url` | string | the URL exactly as submitted |
| `filename` | string | final on-disk name under the download root (sanitised; reflects collision renaming) |
| `bytes_done` | integer | bytes written so far |
| `bytes_total` | integer | `-1` until `Content-Length` is known, then fixed; set to `bytes_done` after completion when unknown |
| `resumed_from` | integer | bytes already on disk when a `Range` resume began; `0` for a fresh transfer |
| `tls` | bool? | `null` for plain HTTP, `false` for unverified HTTPS, `true` for verified HTTPS |
| `tls_note` | string? | present when verification was skipped (explains why) |
| `error` | string? | failure message when `state` is `error` |
| `created_at` | integer | Unix seconds when queued |
| `finished_at` | integer? | Unix seconds when the job left `running` |

The list endpoint also reports `root` (the download directory) and `https`
(whether the build supports TLS).

## Download job journal (`download-jobs.json`)

Jobs are in-memory records backed by a small versioned JSON file at
`<download root>/../download-jobs.json` (or `RNSF_JOB_JOURNAL`). It is written
after every queue/state change through a temp file and atomic rename, and read
before the worker thread starts. Fields:

| Field | Type | Purpose |
| --- | --- | --- |
| `version` | integer | journal format version, currently `1` |
| `next_id` | integer | next job id, so ids are not reused after a restart |
| `jobs[].id` | integer | job id |
| `jobs[].state` | string | `queued`, `running`, `done`, `error`, `canceled`; `running` is restored as `queued` |
| `jobs[].url` | string | requested URL |
| `jobs[].filename` | string | sanitised destination name |
| `jobs[].part` | string | staged `.part` name, used for the `Range` resume |
| `jobs[].bytes_done` | integer | last known progress (the staged file size is authoritative on resume) |
| `jobs[].bytes_total` | integer | `-1` when unknown |
| `jobs[].resumed_from` | integer | resume offset in effect |
| `jobs[].tls` | integer | `-1` plain, `0` unverified, `1` verified |
| `jobs[].created_at` / `finished_at` | integer | Unix seconds (`0` when unfinished) |
| `jobs[].tls_note` / `error` | string | optional notes, empty when unused |

A journal that fails to parse is ignored rather than fatal; individual records
with an invalid id, URL or state are skipped.

## Archive item

| Field | Type | Purpose |
| --- | --- | --- |
| `id` | string | Stable generated identifier |
| `title` | string | Display title entered by the user or supplied by trusted metadata |
| `platform` | string | Console/platform family |
| `region` | string? | Region label when known |
| `revision` | string? | Revision or edition when known |
| `serial` | string? | Product/title identifier when known |
| `relative_path` | string | Path beneath a configured library root |
| `format` | string | File/folder/container format |
| `size_bytes` | integer | Size measured during scan |
| `sha256` | string? | Hash from the latest completed verification |
| `verification` | enum | `unknown`, `verified`, `mismatch`, or `error` |
| `added_at` | ISO-8601 string | When the record was created |
| `verified_at` | ISO-8601 string? | When the hash was last calculated |
| `notes` | string? | User-maintained notes |

## Storage root

A configured root should record an identifier, user-facing label, platform path, filesystem/volume identifier where available, removable status, and last-seen time. Paths must be stored relative to the root wherever possible so that a USB drive can be reconnected under a different mount point.

## Backup copy

A backup record should reference an archive item and capture the destination root, relative path, byte count, SHA-256, completion time, and verification result. A backup is only considered verified after the destination is re-read and its digest matches the source digest.

## Persistence format

Start with versioned JSON files under an application-owned data directory. Add schema versioning and write-to-temp + atomic rename before adding a database dependency. The data model should remain independent from the PS5-specific filesystem adapter.
