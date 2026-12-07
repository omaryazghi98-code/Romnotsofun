# Storage scanning and local Downloads inventory

The storage scanner is read-only. It inspects only paths visible to the payload and never mounts images, installs packages, deletes files or changes existing content.

## Downloads priority

The configured downloads directory is scanned before the other storage roots. This gives application-managed files first claim on the bounded result list rather than allowing a large unrelated data tree to fill the inventory first.

Every regular file below the configured Downloads directory is indexed, even if its extension is unknown. Recognized formats receive a format label (ZIP, RAR, 7-Zip, TAR, gzip, XZ, PKG, ISO, CHD and PS5 container formats); other files are labelled `file`. Traversal there is allowed to reach depth 8. Other storage roots retain the conservative depth-4 policy.

The inventory is capped at 2,048 entries and 20,000 visited directories. Hidden/system directories are skipped, symbolic links are not followed, and nested filesystems are not traversed. When the cap is reached, later files are not included; this is an index limit, not a claim that the directory contains no more files.

## API

- `GET /api/library` returns the latest inventory and scan status.
- `POST /api/library/scan` starts a new scan.
- `POST /api/library/cancel` requests cancellation.
- `GET /api/storage` returns accessible volume information.

The Downloads view filters the inventory to the exact configured Downloads root and provides filename/path/format search. The “Scan downloads” action runs the shared storage scan, so results are consistent with the Library view.

## Console path caveat

The default candidate roots are `/data`, `/mnt/ext0`, `/mnt/ext1`, and `/mnt/usb0` through `/mnt/usb7`. Actual mount visibility depends on the payload environment and firmware. The scanner does not have privileged access to protected title databases and cannot guarantee that every installed game is visible.
