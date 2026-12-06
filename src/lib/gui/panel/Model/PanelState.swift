// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

/// Everything the panel shows, sent by Orbit as JSON whenever it changes
struct PanelState: Codable, Equatable, Sendable {
    var mode = CoreMode.none
    var phase = ConnectionPhase.idle
    var statusText = ""
    var statusTooltip: String?
    var connectedOverBluetooth = false
    var language = "en"
    /// The menu bar icon follows the connection state, like the status logo
    var bluetoothRoutes = false
    var bluetoothStatus: String?
    var bluetoothProximityStatus: String?
    var bluetoothProximity = false
    var animatedMenuBarIcon = false
    var server = ServerOptions()
    var client = ClientOptions()
    var servers: [FoundServer] = []
    /// Address of the found server matching `client.host`, if any
    var selectedServer: String?
    /// The found server asked to become a client of this Mac, while waiting
    /// for its answer or when it failed
    var setAsClient: SetAsClientRequest?
    var arrangement = Arrangement()
}
