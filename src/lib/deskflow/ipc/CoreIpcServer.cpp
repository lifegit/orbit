/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025-2026 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "CoreIpcServer.h"

#include "base/Log.h"
#include "common/Constants.h"
#include "deskflow/ScreenUnlock.h"

#include <QLocalSocket>

namespace deskflow::core::ipc {

static CoreIpcServer *s_instance = nullptr;

CoreIpcServer::CoreIpcServer(QObject *parent) : IpcServer(parent, kCoreIpcName, QStringLiteral("core"))
{
  assert(s_instance == nullptr);
  s_instance = this;
}

CoreIpcServer &CoreIpcServer::instance()
{
  assert(s_instance != nullptr);
  return *s_instance;
}

void CoreIpcServer::processCommand(QLocalSocket *clientSocket, const QString &command, const QStringList &parts)
{
  if (command == QStringLiteral("touchIdResult")) {
    // "<nonce>:<0|1|u>", from the gui showing Touch ID in its menu bar icon
    using deskflow::screenunlock::menubar::Answer;
    const auto answer = parts.size() >= 2 ? parts.at(1).split(':') : QStringList();
    if (answer.size() == 2) {
      const auto &value = answer.at(1);
      deskflow::screenunlock::menubar::deliver(
          answer.at(0).toStdString(), value == QStringLiteral("1")   ? Answer::Succeeded
                                      : value == QStringLiteral("u") ? Answer::NotShown
                                                                     : Answer::Failed
      );
    }
    return;
  }
  if (command == QStringLiteral("stop")) {
    LOG_DEBUG("core ipc server got stop message");
    writeToClientSocket(clientSocket, QStringLiteral("ok"));
    broadcastCommand(QStringLiteral("bye"));
    Q_EMIT stopProcessRequested();
    return;
  }
  if (command == QStringLiteral("activeRouteProbe")) {
    bool ok = false;
    const auto id = parts.value(1).toULongLong(&ok);
    if (ok && id != 0)
      Q_EMIT activeRouteProbeRequested(id);
    return;
  }
  if (command == QStringLiteral("routeHandoff")) {
    if (parts.size() == 2)
      Q_EMIT routeHandoffRequested(parts.at(1));
    return;
  }
  if (command == QStringLiteral("dataRoutes")) {
    Q_EMIT dataRoutesUpdated(parts.size() >= 2 ? parts.at(1) : QString());
    return;
  }
  if (command == QStringLiteral("reload")) {
    // the server re-reads its configuration and options without dropping
    // the connected clients
    LOG_DEBUG("core ipc server got reload message");
    writeToClientSocket(clientSocket, QStringLiteral("ok"));
    Q_EMIT reloadConfigRequested();
    return;
  }
  LOG_WARN("core ipc server got unknown command: %s", command.toUtf8().constData());
}

} // namespace deskflow::core::ipc
