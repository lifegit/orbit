/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "server/ClientProxy1_10.h"

#include "base/Log.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "server/Server.h"

#include <cstring>

ClientProxy1_10::ClientProxy1_10(
    const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events, bool largeManifests,
    bool fileDragReturn, bool screenUnlock
)
    : ClientProxy1_9(name, adoptedStream, server, events, largeManifests),
      m_fileDragReturn(fileDragReturn),
      m_screenUnlock(screenUnlock)
{
}

void ClientProxy1_10::returnFileDrag()
{
  if (m_fileDragReturn) {
    ProtocolUtil::writef(getStream(), kMsgCFileDragReturn);
  }
}

void ClientProxy1_10::trackpadEvent(const std::string &bytes)
{
  ProtocolUtil::writef(getStream(), kMsgDTrackpadEvent, &bytes);
}

void ClientProxy1_10::unlockScreen(const std::string &token)
{
  if (m_screenUnlock && !token.empty()) {
    ProtocolUtil::writef(getStream(), kMsgCScreenUnlock, &token);
  }
}

bool ClientProxy1_10::parseMessage(const uint8_t *code)
{
  if (supportsRouteHandoff && memcmp(code, kMsgRoutePing, 4) == 0) {
    uint32_t sequence = 0;
    if (getStream()->getSize() == 4 && ProtocolUtil::readf(getStream(), kMsgRoutePing + 4, &sequence))
      ProtocolUtil::writef(getStream(), kMsgRoutePong, sequence);
    return true;
  }
  if (supportsRouteHandoff && memcmp(code, kMsgRouteCommit, 4) == 0) {
    std::string token;
    const auto candidate = routeCandidate.lock();
    auto *active = dynamic_cast<PacketStreamFilter *>(getStream());
    const bool committed = ProtocolUtil::readf(getStream(), kMsgRouteCommit + 4, &token) &&
                           candidate && token == candidate->token && active &&
                           active->swapTransport(*candidate->stream);
    if (committed) {
      routeCandidate.reset();
      getServer()->sendConnectedClientsIpc();
    }

    // The acknowledgement is the final server packet on the original connection.
    ProtocolUtil::writef(committed ? candidate->stream : getStream(), kMsgRouteCommitted, uint32_t(committed));
    return true;
  }

  if (memcmp(code, kMsgDScreenLockState, 4) != 0) {
    return ClientProxy1_9::parseMessage(code);
  }
  uint8_t state = 0;
  std::string token;
  if (!ProtocolUtil::readf(getStream(), kMsgDScreenLockState + 4, &state, &token)) {
    return true;
  }
  LOG_INFO(
      "screen unlock: \"%s\" state=%u", getName().c_str(), static_cast<unsigned>(state)
  );
  m_screenLockState = state;
  const bool hasTokenState = (state == 2 || state == 3);
  m_screenUnlockToken = hasTokenState ? token : std::string();
  getServer()->clientScreenLockChanged(this);
  return true;
}
