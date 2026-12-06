// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

/// "Set as client" sent to a found server: waiting for its answer, or why it
/// failed
struct SetAsClientRequest: Codable, Equatable, Sendable {
    var address: String
    var error: String?

    var isWaiting: Bool { error == nil }
}
