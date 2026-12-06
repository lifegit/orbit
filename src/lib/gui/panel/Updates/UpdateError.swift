// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

import Foundation

enum UpdateError: LocalizedError {
    case message(LocalizedStringResource)

    var errorDescription: String? {
        switch self {
        case .message(let message): String(localized: message)
        }
    }
}
