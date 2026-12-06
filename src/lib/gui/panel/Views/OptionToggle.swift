// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

import SwiftUI

/// A settings row: title and explanation on the left, a switch on the right
struct OptionToggle: View {
    let title: LocalizedStringKey
    var detail: LocalizedStringKey?
    var status: String?
    var warnsOnStatus = false
    @Binding var isOn: Bool

    var body: some View {
        HStack(alignment: .center) {
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                if let detail {
                    Text(detail)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let status, !status.isEmpty {
                    HStack(alignment: .firstTextBaseline, spacing: 4) {
                        if warnsOnStatus {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .foregroundStyle(.orange)
                                .accessibilityHidden(true)
                        }
                        Text(status)
                            .foregroundStyle(.secondary)
                    }
                        .font(.caption)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            Spacer()
            Toggle(title, isOn: $isOn)
                .labelsHidden()
                .toggleStyle(.switch)
                // the size of System Settings' switches
                .controlSize(.mini)
        }
        .padding(.vertical, 8)
    }
}
