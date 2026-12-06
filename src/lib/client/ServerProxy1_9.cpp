/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "client/ServerProxy1_9.h"

#include "base/Log.h"
#include "client/Client.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/ZstdCodec.h"

#include <cstring>

ServerProxy1_9::ServerProxy1_9(Client *client, deskflow::IStream *stream, IEventQueue *events, bool largeManifests)
    : ServerProxy1_8(client, stream, events),
      m_sender(events, stream, deskflow::filedrag::kClientTransferIdBase, largeManifests)
{
}

bool ServerProxy1_9::parseDataChannelMessage(deskflow::IStream *stream, const uint8_t *code)
{
  if (memcmp(code, kMsgDFileDragData, 4) == 0) {
    uint32_t id = 0;
    uint32_t index = 0;
    std::string data;
    if (ProtocolUtil::readf(stream, kMsgDFileDragData + 4, &id, &index, &data)) {
      getClient()->fileDragData(id, index, data);
    }
    return true;
  }
  if (memcmp(code, kMsgDFileDragDataZstd, 4) == 0) {
    uint32_t id = 0;
    uint32_t index = 0;
    std::string compressed;
    if (ProtocolUtil::readf(stream, kMsgDFileDragDataZstd + 4, &id, &index, &compressed)) {
      if (auto raw = deskflow::zstd::decompress(compressed, deskflow::filedrag::kChunkSize * 2)) {
        getClient()->fileDragData(id, index, *raw);
      } else {
        LOG_ERR("file drag: failed to decompress chunk for transfer %u entry %u", id, index);
        getClient()->fileDragCancelled(id, static_cast<uint8_t>(deskflow::filedrag::CancelReason::Error));
      }
    }
    return true;
  }
  if (memcmp(code, kMsgDFileDragFileEnd, 4) == 0) {
    uint32_t id = 0;
    uint32_t index = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragFileEnd + 4, &id, &index)) {
      getClient()->fileDragFileEnd(id, index);
    }
    return true;
  }
  return false;
}

ServerProxy::ConnectionResult ServerProxy1_9::parseMessage(const uint8_t *code)
{
  if (parseDataChannelMessage(getStream(), code)) {
    return ConnectionResult::Okay;
  } else if (memcmp(code, kMsgDFileDragAck, 4) == 0) {
    uint32_t id = 0;
    uint32_t chunks = 0;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragAck + 4, &id, &chunks)) {
      m_sender.ack(id, chunks);
    }
  } else if (memcmp(code, kMsgDFileDragDrop, 4) == 0) {
    uint32_t id = 0;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragDrop + 4, &id)) {
      m_sender.markDropped(id);
    }
  } else if (memcmp(code, kMsgDFileDragBegin, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragBegin + 4, &id, &manifest)) {
      getClient()->fileDragBegin(id, m_manifestParts.finish(id, manifest));
    }
  } else if (memcmp(code, kMsgDFileDragPreview, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragPreview + 4, &id, &manifest)) {
      getClient()->fileDragBegin(id, manifest, true);
    }
  } else if (memcmp(code, kMsgDFileDragManifest, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragManifest + 4, &id, &manifest)) {
      getClient()->fileDragManifest(id, m_manifestParts.finish(id, manifest));
    }
  } else if (memcmp(code, kMsgDFileDragManifestPart, 4) == 0) {
    uint32_t id = 0;
    std::string part;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragManifestPart + 4, &id, &part) &&
        !m_manifestParts.addPart(id, part)) {
      LOG_WARN("file drag: file list of transfer %u is too large", id);
    }
  } else if (memcmp(code, kMsgDFileDragCancel, 4) == 0) {
    uint32_t id = 0;
    uint8_t reason = 0;
    if (ProtocolUtil::readf(getStream(), kMsgDFileDragCancel + 4, &id, &reason)) {
      // ids from the two directions never overlap (see FileDragSender)
      if (m_sender.owns(id)) {
        m_sender.cancelled(id, reason);
      } else {
        getClient()->fileDragCancelled(id, reason);
      }
    }
  } else if (memcmp(code, kMsgCFileDragReturn, 4) == 0) {
    getClient()->fileDragReturn();
  } else if (memcmp(code, kMsgCFileDragHandOver, 4) == 0) {
    getClient()->fileDragHandOver();
  } else {
    return ServerProxy1_8::parseMessage(code);
  }
  return ConnectionResult::Okay;
}

void ServerProxy1_9::sendFileDragAck(uint32_t transferId, uint32_t chunksReceived)
{
  ProtocolUtil::writef(getStream(), kMsgDFileDragAck, transferId, chunksReceived);
}

void ServerProxy1_9::sendFileDragCancel(uint32_t transferId, uint8_t reason)
{
  LOG_DEBUG("file drag: telling server to stop transfer %u (reason %u)", transferId, reason);
  ProtocolUtil::writef(getStream(), kMsgDFileDragCancel, transferId, reason);
}

void ServerProxy1_9::sendFileDragDrop(uint32_t transferId)
{
  if (getClient()->peerProtocolMinor() >= 16) {
    ProtocolUtil::writef(getStream(), kMsgDFileDragDrop, transferId);
  }
}

void ServerProxy1_9::setFileDragProtocol1_16(bool enabled)
{
  m_sender.setProtocol1_16(enabled);
}

void ServerProxy1_9::setFileDragDataStream(deskflow::IStream *stream)
{
  m_sender.setDataStream(stream);
}

bool ServerProxy1_9::hasLargeOutgoingTransfer(uint64_t minBytes) const
{
  return m_sender.hasLargeTransfer(minBytes);
}

void ServerProxy1_9::setOnTransferActivityChanged(std::function<void()> callback)
{
  m_sender.setOnActivityChanged(std::move(callback));
}

void ServerProxy1_9::sendFileDragState(bool dragging)
{
  LOG_DEBUG("file drag: telling server files are %sbeing dragged here", dragging ? "" : "no longer ");
  ProtocolUtil::writef(getStream(), kMsgDFileDragState, static_cast<uint8_t>(dragging ? 1 : 0));
}

bool ServerProxy1_9::startFileDrag(const std::vector<std::string> &paths)
{
  return m_sender.start(paths);
}
