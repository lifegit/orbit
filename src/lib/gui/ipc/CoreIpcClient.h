/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025-2026 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "IpcClient.h"

#include <QObject>

namespace deskflow::gui::ipc {

class CoreIpcClient : public IpcClient
{
  Q_OBJECT

public:
  explicit CoreIpcClient(QObject *parent = nullptr);

  void sendStop();
  void sendReload();
  void sendRouteHandoff(const QString &endpoint);
  void sendDataRoutes(const QStringList &endpoints);
  void sendActiveRouteProbe(quint64 id);
  //! Answer a "touchIdRequest" from the core (menu bar Touch ID)
  void sendTouchIdResult(const QString &nonce, bool success);
  //! The menu bar icon is not in sight: the core asks for Touch ID itself
  void sendTouchIdNotShown(const QString &nonce);

Q_SIGNALS:
  void commandReceived(const QString &command, const QString &args);

protected:
  void processCommand(const QString &command, const QStringList &parts) override;
};

} // namespace deskflow::gui::ipc
