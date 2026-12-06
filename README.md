<!-- SPDX-License-Identifier: MIT -->

<p align="center"><img src="src/apps/res/orbit-appicon.svg" width="128" alt="Orbit icon"></p>

# Orbit

One keyboard, mouse and trackpad for several Macs, with drag and drop of
files between them, like Universal Control.

Orbit is macOS only, forked from **[mmmago/orbit](https://github.com/mmmago/orbit)**
and based on [Deskflow](https://github.com/deskflow/deskflow) (GPL-2.0).

## Enhancements in this fork (Protocol 1.16)

- **Dedicated background TLS data channel**: separates bulk file drag chunks and
  clipboard transfers from low-latency keyboard/mouse control (`NET_SERVICE_TYPE_VI`
  vs `NET_SERVICE_TYPE_BK`), with route priority **Thunderbolt → AWDL → LAN → Bluetooth**
  and on-demand AWDL wakeup for ≥ 20 MiB transfers on Wi-Fi.
- **Lossless raw clipboard images + size-tiered Zstd**: passes `public.png` /
  `public.tiff` verbatim (zero re-encoding, preserves ICC profiles & metadata),
  configurable clipboard limit (default 50 MiB), and 64 KiB chunking.
- **Adaptive Zstd & 3 MiB bounded prefetch for file drag**: skips already-compressed
  formats and incompressible files automatically; caps pre-drop prefetch at 3 MiB
  and resumes full speed on drop (`DGDP`).
- **Power-saving reconnect & menu bar status**: event-driven reconnect wakeups on
  cable plug-in / Bonjour / Bluetooth, idle backoff, 2-minute disconnect AWDL cutoff,
  and live `Control / Data` route display in the menu bar panel.

See [docs/bulk-transfer-and-clipboard.md](docs/bulk-transfer-and-clipboard.md) and
[docs/connection-routing.md](docs/connection-routing.md) for design details.

## Features

- **Drag and drop**: drag files and folders from one Mac to the other and
  drop them anywhere. They show up at once with a Finder-style progress, and
  several transfers can run together.
- **Trackpad gestures**: swipes (Spaces, Mission Control), pinch, rotate,
  smooth scrolling and swiping between pages work on the other Mac, as does
  the Accessibility Zoom gesture.
- **Clipboard**: copy text, HTML or lossless images on one Mac, paste on the other.
- **Touch ID unlock**: unlock a locked client with Touch ID on the server.
- **Multi-route TLS**: automatic routing over Thunderbolt, AWDL, LAN, and Bluetooth.

## Install

From [Releases](https://github.com/lifegit/orbit/releases), use
`Orbit-macos-arm64.zip` for Apple Silicon or `Orbit-macos-x86_64.zip` for Intel
when available. Put `Orbit.app` in Applications on every Mac. Pick one Mac
as the server and use the others as clients.
macOS asks for **Accessibility** permission; if it blocks the first launch,
allow it in System Settings → Privacy & Security.

Orbit checks for new releases and asks before installing them (**About
Orbit**).

## Build on macOS

Use the Xcode toolchain, CMake, Ninja, Qt 6.7 or later (including Qt SVG,
Linguist tools and their dependencies, and translations), and OpenSSL 3 or
later. Use Qt and OpenSSL builds that support the target Mac's architecture.
On Intel, for example:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_PREFIX_PATH=/path/to/Qt \
  -DOPENSSL_ROOT_DIR=/path/to/openssl
cmake --build build
open build/bin/Orbit.app
```

Use a Qt build compatible with your active Xcode toolchain and SDK. Older
Qt builds that link AGL may require an older, matching Xcode and SDK.

To create a local Intel test ZIP, run
`tools/filedrag/package-macos.sh --dev build dist "<codesign identity>"`.
The script writes `dist/Orbit-macos-x86_64.zip`.

## Settings

The options are in the Orbit panel (menu bar icon): trackpad gestures, drag
and drop and clipboard on the server, scroll direction and Touch ID unlock on
the client. They are saved in `~/Library/Application Support/Orbit/Orbit.conf`.

## License

GNU General Public License, version 2 only, with the OpenSSL exception, as
Deskflow ([LICENSE](LICENSE), [LICENSES](LICENSES)). Each release includes
an architecture-matched source archive with the source of Orbit and its
bundled libraries ([source distribution](docs/source-distribution.md),
[third-party notices](THIRD_PARTY_NOTICES.md)). Changes from Deskflow are
listed in [NOTICE.md](NOTICE.md).
