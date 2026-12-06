<!-- SPDX-FileCopyrightText: (C) 2026 Orbit Contributors -->
<!-- SPDX-License-Identifier: MIT -->

# Bulk Data Channel, Lossless Clipboard & Adaptive Transfer Design (Protocol 1.16)

## Background & Goals

Prior to protocol 1.16, Orbit multiplexed keyboard/mouse events, clipboard transfers (`DCLP`), and file drag-and-drop chunks (`DGDT`) over a single TCP/TLS connection:
- macOS clipboard images were converted by the OS to uncompressed 32-bit `com.microsoft.bmp`, losing original color profiles/metadata and inflating Retina screenshots to 20–40 MiB.
- Large file drags prefetched unbounded data before drop, potentially wasting Wi-Fi bandwidth on cancelled drags.
- Bulk traffic shared the same TCP stream and OS socket priority as interactive pointer/keyboard events, risking head-of-line blocking under Wi-Fi packet loss or AP bufferbloat.

Protocol 1.16 addresses these while keeping **100% bit-exact lossless source data** and full backward compatibility with peers < 1.16.

### Protocol 1.16 & Two-Connection Architecture
- **Why Protocol 1.16**: Orbit negotiates capabilities via `kProtocolMajorVersion.kProtocolMinorVersion` (`1.15` → `1.16`). Peers ≥ 1.16 enable the dedicated data channel (`routeMode = 2` / `DCRD`), Zstd drag chunks (`DGDZ`), drop notifications (`DGDP`), and Zstd-wrapped raw `Png`/`Tiff` clipboard payloads; older peers (≤ 1.15) automatically fall back to legacy behavior without disconnecting.
- **Two TLS connections**:
  - **Control connection** (`NET_SERVICE_TYPE_VI` low-latency QoS): keyboard/mouse input, keep-alives, screen switching, and lightweight drag signaling (`DGBN`, `DGPR`, `DGFM`, `DGAK`, `DGDP`, `DGCN`).
  - **Shared bulk data channel** (`NET_SERVICE_TYPE_BK` background QoS): carries **both** file drag chunks (`DGDT`, `DGDZ`, `DGFE`) and clipboard payloads (`DCLP`, 64 KiB chunks) on the same secondary TLS connection, completely isolating interactive input.

---

## 1. Lossless Clipboard Passthrough + Zstd Link Compression

### Raw Image Passthrough (Zero Re-encoding)
- `IClipboard::Format` (`src/lib/deskflow/IClipboard.h`) adds:
  - `Format::Png` (`public.png`)
  - `Format::Tiff` (`public.tiff`)
- `OSXClipboard` (`src/lib/platform/OSXClipboard.cpp`) inspects **explicitly declared** pasteboard flavors (`PasteboardCopyItemFlavors`):
  - If `public.png` or `public.tiff` is explicitly present, it is read and written verbatim without any macOS transcoding, and `Format::Bitmap` (`com.microsoft.bmp`) is skipped to avoid duplicate or re-encoded payloads.
  - `Format::Bitmap` remains as a fallback when an app only supplies `com.microsoft.bmp` or when talking to non-macOS peers.
  - When a single pasteboard item combines `public.file-url` / `NSFilenamesPboardType` with an explicit image flavor (e.g. WeChat, screenshot tools), `ReadPolicy::ImageOnly` allows image transfer while still suppressing `Text`/`HTML` and skipping cloud/mounted paths (`/Library/Mobile Documents/`, `/Library/CloudStorage/`, `/Volumes/`).
  - Unshareable pasteboards (e.g. Handoff `com.apple.is-remote-clipboard`) or empty snapshots return `std::nullopt` in `OSXClipboardMonitor` (`src/lib/platform/OSXClipboardMonitor.cpp`) so they never steal clipboard ownership or wipe the peer's clipboard.
- Default clipboard size limit (`server/clipboardSize`) is configurable in `Orbit.conf` with a default of **100 MiB** (`src/lib/common/Settings.cpp`, `src/lib/server/Config.cpp`).

### Link-Layer Zstd Compression (`DCLP`)
- Implemented in `src/lib/deskflow/ZstdCodec.{h,cpp}`, statically linked against `libzstd.a` (no extra runtime `.dylib` in `Orbit.app`).
- Size-tiered Zstd levels (`selectLevelForSize()`):
  - **Clipboard (`DCLP`)**: `< 16 KiB` uncompressed; `16 KiB – 8 MiB` Zstd **level 3** (balanced); `> 8 MiB` Zstd **level 1** (speed-first).
  - **File drag (`DGDZ`)**: `< 4 KiB` uncompressed; `4 KiB – 16 MiB` Zstd **level 3** (balanced); `> 16 MiB` Zstd **level 1** (speed-first, ~400+ MB/s).
- On send (`ClientProxy1_6::setClipboard`, `ServerProxy::onClipboardChanged`) for peers ≥ 1.16:
  - If compression saves ≥ 10%, the payload is wrapped as `"ZSTD"` + Zstd frame.
  - Otherwise it is sent raw (normal marshalled payloads start with big-endian `numFormats ≤ 5`, so `"ZSTD"` cannot collide).
- `StreamChunker::sendClipboard()` chunks clipboard payloads into **64 KiB** pieces (aligned with file drag `kChunkSize`), keeping interactive input responsive even if a transfer falls back to the control connection.
- On receive: `"ZSTD"` frames are decompressed with an explicit upper bound (`maxClipboardSizeBytes`) before `unmarshall()`.

---

## 2. Adaptive Zstd Compression for File Drag

- New protocol message: `kMsgDFileDragDataZstd = "DGDZ%4i%4i%s"` (`transferId`, `entryIndex`, Zstd frame), enabled for peers ≥ 1.16.
- Compression runs on the `FileDragSender` worker thread (`src/lib/deskflow/FileDragSender.cpp`), never blocking the event thread:
  1. **Extension skip-list**: already-compressed extensions (`.zip`, `.gz`, `.zst`, `.xz`, `.7z`, `.rar`, `.jpg`, `.jpeg`, `.png`, `.webp`, `.heic`, `.mp4`, `.mov`, `.mkv`, `.mp3`, `.aac`, `.flac`, `.dmg`, etc.) bypass compression immediately.
  2. **First-chunk compressibility probe**: for other files (chunks ≥ 1 KiB), the first chunk is compressed at Zstd level 1. If it saves < 10%, compression is disabled for all remaining chunks of that entry.
- Receiver (`ClientProxy1_9` / `ServerProxy1_9`) decompresses `DGDZ` frames (bounded to `kChunkSize * 2`) and feeds raw bytes into `FileDragReceiver::data()`.

---

## 3. Bounded Prefetch for Large File Drags (3 MiB)

- Constant: `kPrefetchLimitBytes = 3 * 1024 * 1024` (`src/lib/deskflow/FileDrag.h`).
- New protocol message: `kMsgDFileDragDrop = "DGDP%4i"` (`transferId`), enabled for peers ≥ 1.16.
- Behavior:
  - Manifests (`DGBN` / `DGPR` / `DGFM`) are always sent immediately so native macOS file-promise drag starts without delay.
  - Before the user drops, `FileDragSender::pump()` caps outgoing data per transfer at **3 MiB** of uncompressed bytes (small files still arrive instantly before release).
  - When the user releases on a drop target (`FileDragReceiver::handleEnded(accepted = true)`), the receiver sends `DGDP`.
  - `FileDragSender::markDropped()` lifts the cap and immediately resumes full-speed streaming under `WindowControl`.

---

## 4. Dedicated Background TLS Data Channel, QoS & Route Priority

### Socket Service-Type QoS (macOS)
- Added `IArchNetwork::SocketServiceType` (`Default`, `LowLatency`, `Background`) in `src/lib/arch/IArchNetwork.h` and `ArchNetworkBSD::setServiceTypeOnSocket()` using macOS `SO_NET_SERVICE_TYPE`:
  - **Main control socket**: defaults to `NET_SERVICE_TYPE_VI` (low-latency interactive WMM priority).
  - **Bulk data socket**: explicitly set to `NET_SERVICE_TYPE_BK` (background WMM priority) on both client and server.

### Dedicated TLS Data Channel (`routeMode = 2`)
- Reuses port `24800` and the existing mutual TLS peer-certificate fingerprint verification (`SecurityLevel::PeerAuth` / `setRouteCandidatePin`), avoiding extra ports or firewall rules.
- Handshake (`src/lib/client/Client.cpp`, `src/lib/server/ClientProxyUnknown.cpp`, `src/lib/server/Server.cpp`):
  1. Client opens a secondary TLS connection marked `SocketServiceType::Background`.
  2. Server sends `kMsgHello`; client replies with `kMsgHelloBack` (version `1.16`, `routeMode = 2`).
  3. Server verifies the client name and peer certificate fingerprint against the active `ClientProxy1_9`, marks the accepted socket `Background`, sends `kMsgDataChannelReady` (`DCRD%1i = 1`), and transfers stream ownership to `ClientProxy1_9::attachDataChannel()`.
  4. Both sides route bulk file drag chunks (`DGDT`, `DGDZ`, `DGFE`) and clipboard transfers (`DCLP`) over the data channel while keeping interactive input, heartbeats, and drag control messages (`DGBN`, `DGPR`, `DGFM`, `DGAK`, `DGDP`, `DGCN`) on the low-latency control channel.
  5. `WindowControl` delay-based adaptive windowing remains active on file drag transfers to prevent Wi-Fi AP bufferbloat.
  6. **Automatic fallback**: if the data channel fails, disconnects, or is unsupported by the peer, both sides immediately detach and fall back seamlessly to the control channel without interrupting the session.

### Data-Channel Route Priority
- `MainWindow::publishDataRoutes()` (`src/lib/gui/MainWindow.cpp`) collects all discovered/active endpoints for the connected server and sorts them in strict data-transfer priority:
  1. **Thunderbolt** (bridge interfaces / link-local & bridge subnets)
  2. **AWDL** (peer-to-peer via `orbit-ble-relay` `[::1]:24822` when available)
  3. **LAN** (Ethernet / Wi-Fi)
  4. **Bluetooth** (last-resort fallback via `127.0.0.1:24820`)
- Sent to `orbit-core` over IPC (`dataRoutes=<csv>` → `EventTypes::ClientDataRoutes`).
- `Client` connects to the highest-priority reachable candidate, fails over down the list on error, and automatically switches up if a higher-priority link (e.g. Thunderbolt) becomes available.
- **On-demand AWDL wakeup on stable Wi-Fi**: while idle on stable Wi-Fi (or on Thunderbolt / Ethernet), AWDL browsing stays off to prevent Wi-Fi channel-hopping jitter. When a file drag with total size ≥ **20 MiB** starts on Wi-Fi, `orbit-core` notifies the GUI (`bulkTransferActive=1`) to temporarily enable AWDL discovery and bring up the AWDL data channel; after the transfer finishes, a **30-second cooldown** timer shuts AWDL back down cleanly.
