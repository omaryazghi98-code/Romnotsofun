# RomNotSoFun

A PS5 homebrew personal game-archive dashboard. The project is being built as a local-first preservation tool: it will catalogue files already present on storage you control, keep metadata and checksums, and help you verify your own archive copies.

**Current stage: 0.1 — payload + dashboard foundation.** The PS5 build is a small ELF payload that serves its web UI to a browser on the same network. It is not yet a native Home screen title, ROM downloader, emulator, package installer, or mount manager.

## What exists now

- A C11 HTTP service for the PS5 payload SDK.
- A compact responsive dashboard served by the console.
- A read-only `/api/health` endpoint.
- A host build, so the UI/service can be smoke-tested on Linux before trying the console.
- A generated UI header, so the payload does not depend on a fragile working directory for its web assets.

## Product direction

The planned library is content-neutral and local-first. It will index user-selected folders or attached storage, store descriptive metadata, calculate SHA-256 hashes, and track verification/backup status. The app itself will not host game files or depend on a pre-populated third-party game catalogue.

The first milestone deliberately avoids destructive actions. Import, rename, delete, package installation, mounting, and emulator launching are not implemented in this foundation.

## Build on Linux / WSL

Install the basic host tools:

```bash
sudo apt update
sudo apt install build-essential make python3 curl
```

Build the host version and run it:

```bash
make host
./build/romnotsofun-host
```

Open `http://127.0.0.1:7070` on the same machine. Stop the process with `Ctrl+C`.

## Build for PS5

Install a current [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) release and set its location:

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make ps5
```

The output is `build/ps5/romnotsofun.elf`.

With a compatible ELF loader already running on the console, deploy it using the SDK helper:

```bash
make deploy PS5_HOST=192.168.1.100
```

Then open `http://192.168.1.100:7070` from a device on the same LAN. Replace the example IP with the console's LAN address. The HTTP service currently listens on port `7070`; the ELF loader's port is a separate setting (`PS5_PORT`, default `9021`).

Firmware, loader, and SDK compatibility are separate from whether the host build succeeds. Validate the resulting ELF with the exact homebrew environment on the target console; this repository does not bundle an exploit, loader, firmware, or console keys.

## Development commands

```bash
make help       # list project targets
make host       # build the PC smoke-test version
make ps5        # cross-compile the PS5 payload
make deploy     # build and send the payload to a reachable PS5 ELF loader
make clean      # remove generated outputs
```

To regenerate the embedded UI after editing `ui/index.html`:

```bash
python3 tools/embed_ui.py ui/index.html src/web_ui.h
```

## Project layout

```text
src/
  main.c            payload entry point
  http_server.c     small allow-listed HTTP server
  http_server.h
  web_ui.h          generated from ui/index.html
ui/
  index.html        dashboard UI (no external JS/CSS dependencies)
tools/
  embed_ui.py       embeds the UI into a C header
  host-smoke.py     host HTTP smoke test
docs/
  ARCHITECTURE.md
  DATA_MODEL.md
  ROADMAP.md
Makefile            host and PS5 build entry points
Makefile.ps5        PS5 Payload SDK build
```

## Network and data safety

The server binds to the console's network interfaces so another device on your LAN can open the dashboard. Keep it on a trusted local network and do not forward port `7070` to the public internet. The current service exposes only the dashboard and a health response; it has no file-write or remote-download API.

See [Architecture](docs/ARCHITECTURE.md), [Data model](docs/DATA_MODEL.md), and [Roadmap](docs/ROADMAP.md).

## License

The project code is licensed under the MIT License. The PS5 Payload SDK is a separate dependency with its own license and is not vendored here.
