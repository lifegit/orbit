// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

/// Options that apply when this Mac is a client
struct ClientOptions: Codable, Equatable, Sendable {
    var invertHorizontalScroll = false
    var invertVerticalScroll = false
    /// The server address this client connects to (host name or IP)
    var host = ""
    /// This Mac's password is stored: the server's Touch ID unlocks it
    var screenUnlock = false
    /// Why the password was not stored
    var screenUnlockError: String?
}
