// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

import AppKit
import SwiftUI

/// Orbit's icon, name and build, and the Deskflow project it is made from
struct AboutView: View {
    let model: PanelModel
    private static let deskflowURL = URL(string: "https://github.com/deskflow/deskflow")!
    private static let repoURL = URL(string: "https://github.com/lifegit/orbit")!

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            header
                .frame(maxWidth: .infinity)
                .padding(.bottom, 8)

            SectionTitle(title: "Language")
            SectionCard {
                Picker("Language", selection: model.languagePreference) {
                    Text(verbatim: "English").tag("en")
                    Text(verbatim: "简体中文").tag("zh-Hans")
                }
                .padding(.vertical, 8)
            }

            SectionTitle(title: "Updates")
            UpdateSettingsView(updater: model.updater)

            SectionTitle(title: "Acknowledgements")
                .padding(.top, 8)
            SectionCard {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        DeskflowLogo()
                        Spacer()
                        Link(destination: Self.deskflowURL) {
                            HStack(spacing: 2) {
                                Text("GitHub")
                                Image(systemName: "arrow.up.right")
                                    .imageScale(.small)
                            }
                        }
                        .font(.callout)
                        .help("Deskflow on GitHub")
                    }
                    Text("Orbit is made from Deskflow, the open-source app that shares a keyboard and mouse between computers, and is released under the same GPL 2.0 license.")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                .padding(.vertical, 12)
            }

            github
                .frame(maxWidth: .infinity)
                .padding(.top, 8)
        }
    }

    /// The icon, the name and the version, centred at the top
    private var header: some View {
        VStack(spacing: 4) {
            Image(nsImage: NSApp.applicationIconImage)
                .resizable()
                .frame(width: 64, height: 64)
                .accessibilityHidden(true)
            Text("Orbit")
                .font(.title2)
                .bold()
            Self.versionText
                .font(.callout)
                .foregroundStyle(.secondary)
                .monospacedDigit()
                .textSelection(.enabled)
        }
    }

    private var github: some View {
        Link(destination: Self.repoURL) {
            HStack(spacing: 4) {
                Text("Orbit on GitHub")
                Image(systemName: "arrow.up.right")
                    .imageScale(.small)
            }
        }
        .font(.callout)
        .accessibilityLabel("Orbit on GitHub")
        .help("https://github.com/lifegit/orbit")
    }

    /// "Version 1.27.0 (build 36) · Protocol 1.16": the last part of Orbit's
    /// version counts the commits since the release it is built from
    private static let protocolVersion = "1.16"

    private static var versionText: Text {
        let version = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        let parts = version.split(separator: ".")
        let base: String
        if version.isEmpty {
            base = "Development build"
        } else if parts.count == 4 {
            let release = parts.prefix(3).joined(separator: ".")
            base = "Version \(release) (build \(String(parts[3])))"
        } else {
            base = "Version \(version)"
        }
        return Text("\(base) · Protocol \(Self.protocolVersion)")
    }
}

/// Deskflow's logo: its coloured waves, and its name drawn in the text
/// colour so it reads in light and dark mode
private struct DeskflowLogo: View {
    private let mark = Bundle.main.image(forResource: "DeskflowMark")
    private let wordmark = Bundle.main.image(forResource: "DeskflowWordmark")

    var body: some View {
        HStack(spacing: 6) {
            if let mark {
                Image(nsImage: mark)
            }
            if let wordmark {
                Image(nsImage: wordmark)
                    .renderingMode(.template)
                    .foregroundStyle(.primary)
            } else {
                Text(verbatim: "Deskflow")
                    .font(.title2)
            }
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text(verbatim: "Deskflow"))
    }
}
