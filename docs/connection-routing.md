## Orbit Automatic Route Selection

### Supported Transports

Supported transports: **Thunderbolt**, **BLE (Bluetooth)**, **LAN (Ethernet / Wi-Fi)**, and **AWDL**.

### Automatic Routing

1. **Startup route selection and fast-connect via last route.** On startup, Orbit probes discovered candidates in parallel (up to 3 seconds) and reads the persisted last-known endpoint (`~/Library/Application Support/Orbit/last-route.json`, bound to the server's full SHA-256 certificate fingerprint). When the fingerprint matches, Orbit probes the cached endpoint immediately without waiting for Bonjour resolution:
   - **Fast-connect on probe success**: skips the 3-second wait and connects immediately; if Bonjour or Bluetooth later discovers a better route (such as a newly plugged Thunderbolt cable), Orbit upgrades seamlessly via make-before-break handoff.
   - **Silent fallback**: if the cached endpoint is unreachable, it is ignored and parallel Bonjour / Bluetooth discovery takes over.
2. **Periodic re-probing and Thunderbolt quiet mode.** When connected over non-Thunderbolt transports (Ethernet / Wi-Fi / AWDL / Bluetooth), Orbit re-probes candidates every 15 seconds or on network topology changes (one round at a time, 5-second timeout). When connected over **Thunderbolt**, the 15-second periodic refresh is stopped and probing only resumes on disconnect or system network topology changes.
3. **Scoring.** Each route takes 5 RTT samples per round. Jitter is `max(RTT) - min(RTT)`. Routes whose jitter is within 5 ms of the lowest observed jitter are considered similarly stable, and among them the lowest median RTT wins. Timed-out or incomplete routes are excluded from that round. Logs record `median-rtt-ns` and `jitter-ns` in nanoseconds.
4. **Proactive route switching.** The active route must have a complete probe result, and a candidate whose jitter exceeds the active route by more than 5 ms is excluded.
   - **Immediate switch**: a newly verified candidate whose jitter is within 5 ms of the active route and whose worst-case RTT is still more than 5 ms lower than the active route's median RTT switches immediately in that round. Routes verified at startup count as known; a known route regains fast-switch eligibility only after being unverified/unavailable for at least 30 seconds.
   - **Three-round confirmation**: otherwise, the same candidate must lead for 3 consecutive rounds (jitter better by > 5 ms, or similar jitter with median RTT better by > 5 ms).
5. **Make-before-break handoff.** The new route authenticates and completes handshake in the background while input continues over the old route. Once ready, both peers commit the handoff point over the old connection and switch to the new transport before closing the old one, preserving focus, cursor position, and in-order queued messages.
6. **Unexpected disconnect & power-saving reconnect.**
   - When disconnected, `orbit-core` uses exponential backoff (up to 300s) to avoid unnecessary traffic while the server is away.
   - When no peer is visible on Bonjour or Bluetooth, the GUI stops `m_routeProbeTimer` completely (zero periodic wakeups). When a candidate is visible but unreachable, probing backs off `4s → 8s → 16s → 32s → 60s`.
   - As soon as a Thunderbolt cable is plugged in (`networkTopologyChanged`), Bonjour rediscovers the server (`serversChanged`), or Bluetooth detects the server nearby, backoff resets and any newly reachable endpoint (including the previous endpoint IP) immediately wakes `orbit-core` to reconnect.

### Discovery & Channel Policy

- **On-demand AWDL browsing**: Bonjour is split into always-on base browsing (Thunderbolt / LAN, without AWDL) and on-demand AWDL browsing (`kDNSServiceFlagsIncludeAWDL`).
  - While connected over **Thunderbolt**, **Ethernet**, or **stable Wi-Fi** (`jitter ≤ 5 ms` and `RTT ≤ 15 ms`), AWDL browsing and client `orbit-ble-relay awdl-connect` are disabled to avoid Wi-Fi channel-hopping jitter.
  - When disconnected for more than **2 minutes**, AWDL browsing automatically turns off to save power and prevent Wi-Fi jitter (re-enabled on network topology changes or reconnect).
  - When Wi-Fi becomes unstable (`jitter > 5 ms` or `RTT > 15 ms`), or during large file drags (`≥ 20 MiB` on Wi-Fi, with a 30-second cooldown after completion), AWDL is temporarily enabled so bulk transfers can bypass the Wi-Fi AP.
- **Dynamic Thunderbolt Bridge detection & IPv6 Link-Local**: Uses macOS `SystemConfiguration` to dynamically locate the `bridge*` interface corresponding to `Thunderbolt Bridge` (5-second cache, invalidated immediately on `networkTopologyChanged`, falling back to `bridge0`). `DNSServiceGetAddrInfo` permits `fe80::` link-local addresses (with interface scope) for both AWDL and Thunderbolt Bridge.
- **Bonjour certificate short-fingerprint matching**: The server publishes `fp=<first 8 bytes of server cert SHA-256 in 16-char hex>` in the `_orbit._tcp` TXT record. Clients match by trusted server fingerprint first, falling back to hostname / IP for older Orbit versions.

### Make-Before-Break Requirements

- Both peers must support protocol ≥ 1.15 and the server must enforce client certificate authentication. The server verifies that the candidate connection's client certificate fingerprint matches the active session.
- If authentication or handshake fails before commit, the existing route stays active. If the commit acknowledgement is lost, the client reconnects cleanly.

## Proximity Sharing (Share Only When Nearby)

"Share only when nearby" is off by default. Enabling it also enables Bluetooth connections. Orbit monitors Bluetooth RSSI at an adaptive 1–8 second interval while BLE is connected: if the peer moves out of range (RSSI below `-75 dBm`), Orbit disconnects sharing even over LAN, Thunderbolt, or AWDL, and stops `orbit-core` and route timers; when the peer returns nearby (RSSI above `-70 dBm`), Orbit automatically reconnects.
