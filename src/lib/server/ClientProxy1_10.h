/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "server/ClientProxy1_9.h"

//! Proxy for client implementing protocol version 1.10 (trackpad gestures) and later
class ClientProxy1_10 : public ClientProxy1_9
{
public:
  ClientProxy1_10(
      const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events,
      bool largeManifests = false, bool fileDragReturn = false, bool screenUnlock = false
  );
  ~ClientProxy1_10() override = default;

  bool supportsFileDragReturn() const override
  {
    return m_fileDragReturn;
  }
  void returnFileDrag() override;

  void trackpadEvent(const std::string &bytes) override;
  bool supportsTrackpadEvents() const override
  {
    return true;
  }

  std::string screenUnlockToken() const override
  {
    return m_screenUnlockToken;
  }
  uint8_t screenLockState() const override
  {
    return m_screenLockState;
  }
  void unlockScreen(const std::string &token) override;

protected:
  bool parseMessage(const uint8_t *code) override;

private:
  bool m_fileDragReturn; // negotiated protocol >= 1.12
  bool m_screenUnlock;   // negotiated protocol >= 1.13
  // set while the client offers a one-time unlock/password token
  uint8_t m_screenLockState = 0;
  std::string m_screenUnlockToken;
};
