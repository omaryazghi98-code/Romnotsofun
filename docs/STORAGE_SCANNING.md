# Storage and library scanning

## Scope

The PS5 payload performs a read-only scan of paths exposed to its process:

- Internal data volume: `/data`
- Extended storage: `/mnt/ext0`, `/mnt/ext1`
- USB volumes: `/mnt/usb0` through `/mnt/usb7`

The scanner checks mounted volumes, available/free capacity via `statvfs`,
and looks to a bounded depth for folders containing both
`sce_sys/param.json` and `eboot.bin`. It also lists recognizable file
containers by extension (`.exfat`, `.ffpkg`, `.ffpfs`, `.ffpfsc`,
`.pkg`, and common archive formats). Title name and title ID are read from
folder metadata where available.

## Safety and limits

- Read-only: no delete, move, rename, mount, install or package operation.
- Does not follow symbolic links or traverse into nested filesystems.
- Skips common system/hidden folders.
- Maximum depth: 4 folders.
- Maximum directory visits per scan: 20,000.
- Maximum indexed items: 512.
- A scan can be cancelled from the dashboard.
- Container files are listed by filename only; their internal filesystem is
  not mounted or parsed in this milestone.
- PS5 protected system partitions / installed-title databases are not exposed
  by this generic folder scanner. It reports accessible files, not a guaranteed
  inventory of every installed game.

For host testing, set `RNSF_SCAN_ROOTS` to a semicolon-separated list of
temporary scan roots. This override is not needed on the PS5.
