// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

import AppKit
import SwiftUI

/// App icon, name and what Orbit does
struct HeaderView: View {
    var body: some View {
        HStack(spacing: 12) {
            Image(nsImage: NSApp.applicationIconImage)
                .resizable()
                .frame(width: 44, height: 44)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text("Orbit")
                    .font(.title2)
                    .bold()
                Text("Auto-routed keyboard, mouse, trackpad and file sharing between Macs")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            // room for the About button in the corner
            Spacer(minLength: 20)
        }
    }
}
