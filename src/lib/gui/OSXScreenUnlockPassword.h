/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <QString>
#include <functional>

//! The login password a client types into its lock screen after Touch ID on
//! the server (see deskflow/ScreenUnlock.h). Kept in this Mac's Keychain,
//! readable by Orbit and orbit-core only, without a prompt.
namespace deskflow::gui::screenunlock {

//! Return the cached password presence without blocking the UI thread, and
//! refresh asynchronously on a background queue. If the state changes, calls
//! \p onChanged on that background queue.
bool hasPassword(std::function<void(bool)> onChanged = {});

//! Check \p password against this Mac's login and store it asynchronously on a
//! background queue. Calls \p callback with (success, error) on that queue.
void storePasswordAsync(
    const QString &password, std::function<void(bool success, const QString &error)> callback
);

//! Forget the stored password asynchronously on a background queue. Calls
//! \p callback on that queue when finished.
void removePasswordAsync(std::function<void()> callback = {});

} // namespace deskflow::gui::screenunlock
