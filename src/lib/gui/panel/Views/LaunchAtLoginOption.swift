// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

import AppKit
import ServiceManagement
import SwiftUI

struct LaunchAtLoginOption: View {
    @State private var status = SMAppService.mainApp.status
    @State private var showError = false

    var body: some View {
        OptionToggle(
            title: "Launch at login",
            detail: status == .requiresApproval
                ? "Allow Orbit in System Settings under Login Items."
                : "Open Orbit automatically when you log in to this Mac.",
            isOn: Binding(
                get: { status == .enabled || status == .requiresApproval },
                set: { enabled in setEnabled(enabled) }
            )
        )
        .onAppear { refreshStatus() }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            refreshStatus()
        }
        .alert("Could not change launch at login", isPresented: $showError) {
            Button("OK", role: .cancel) {}
        }
    }

    private func refreshStatus() {
        status = SMAppService.mainApp.status
    }

    private func setEnabled(_ enabled: Bool) {
        let service = SMAppService.mainApp
        defer { refreshStatus() }
        do {
            if enabled {
                try service.register()
            } else {
                try service.unregister()
            }
        } catch {
            showError = true
        }
    }
}
