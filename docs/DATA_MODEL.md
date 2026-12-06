# Proposed library data model

The initial service does not persist catalogue records yet. This document defines the shape to use when the local index is added.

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
| `tls` | bool? | `null` for plain HTTP, `false` for unverified HTTPS, `true` for verified HTTPS |
| `tls_note` | string? | present when verification was skipped (explains why) |
| `error` | string? | failure message when `state` is `error` |
| `created_at` | integer | Unix seconds when queued |
| `finished_at` | integer? | Unix seconds when the job left `running` |

The list endpoint also reports `root` (the download directory) and `https`
(whether the build supports TLS). A durable download journal, if wanted later,
should follow the same versioned-JSON conventions as the catalogue below.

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
