/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "server/ClientProxy1_9.h"

#include "base/Log.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/ZstdCodec.h"
#include "io/IStream.h"
#include "server/Server.h"

#include <cstring>

using namespace deskflow::filedrag;

ClientProxy1_9::ClientProxy1_9(
    const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events, bool largeManifests
)
    : ClientProxy1_8(name, adoptedStream, server, events),
      m_events(events),
      m_sender(events, getStream(), kServerTransferIdBase, largeManifests)
{
}

ClientProxy1_9::~ClientProxy1_9()
{
  detachDataChannel();
}

bool ClientProxy1_9::startFileDrag(const std::vector<std::string> &paths)
{
  return m_sender.start(paths);
}

void ClientProxy1_9::requestFileDragHandOver()
{
  LOG_DEBUG("file drag: asking \"%s\" to hand over its drag", getName().c_str());
  m_clientDragging = false;
  ProtocolUtil::writef(getStream(), kMsgCFileDragHandOver);
}

void ClientProxy1_9::sendFileDragAck(uint32_t transferId, uint32_t chunksReceived)
{
  ProtocolUtil::writef(getStream(), kMsgDFileDragAck, transferId, chunksReceived);
}

void ClientProxy1_9::sendFileDragCancel(uint32_t transferId, uint8_t reason)
{
  ProtocolUtil::writef(getStream(), kMsgDFileDragCancel, transferId, reason);
}

void ClientProxy1_9::sendFileDragDrop(uint32_t transferId)
{
  if (peerProtocolMinor >= 16) {
    ProtocolUtil::writef(getStream(), kMsgDFileDragDrop, transferId);
  }
}

void ClientProxy1_9::setFileDragProtocol1_16(bool enabled)
{
  m_sender.setProtocol1_16(enabled);
}

void ClientProxy1_9::setFileDragDataStream(deskflow::IStream *stream)
{
  m_sender.setDataStream(stream);
}

void ClientProxy1_9::attachDataChannel(deskflow::IStream *adoptedDataStream)
{
  detachDataChannel();
  m_dataStream = adoptedDataStream;
  if (m_dataStream == nullptr) {
    return;
  }
  const auto target = m_dataStream->getEventTarget();
  m_events->addHandler(EventTypes::StreamInputReady, target, [this](const auto &) { handleDataChannelInput(); });
  m_events->addHandler(EventTypes::StreamInputShutdown, target, [this](const auto &) { detachDataChannel(); });
  m_events->addHandler(EventTypes::StreamOutputError, target, [this](const auto &) { detachDataChannel(); });
  m_events->addHandler(EventTypes::StreamOutputShutdown, target, [this](const auto &) { detachDataChannel(); });
  m_events->addHandler(EventTypes::StreamInputFormatError, target, [this](const auto &) { detachDataChannel(); });

  m_sender.setDataStream(m_dataStream);
  setClipboardStream(m_dataStream);
  LOG_INFO("data channel attached for client \"%s\"", getName().c_str());

  if (m_dataStream->isReady()) {
    handleDataChannelInput();
  }
}

void ClientProxy1_9::detachDataChannel()
{
  if (m_dataStream == nullptr) {
    return;
  }
  m_sender.setDataStream(nullptr);
  setClipboardStream(nullptr);
  m_events->removeHandlers(m_dataStream->getEventTarget());
  delete m_dataStream;
  m_dataStream = nullptr;
  getServer()->notifyDataChannelDetached();
  LOG_INFO("data channel detached for client \"%s\" (falling back to control channel)", getName().c_str());
}

void ClientProxy1_9::handleDataChannelInput()
{
  if (m_dataStream == nullptr) {
    return;
  }
  try {
    uint8_t code[4];
    uint32_t n = m_dataStream->read(code, 4);
    while (n != 0) {
      if (n != 4) {
        LOG_WARN("data channel: incomplete message code from \"%s\"", getName().c_str());
        detachDataChannel();
        return;
      }
      if (parseDataChannelMessage(m_dataStream, code)) {
        // handled
      } else if (memcmp(code, kMsgDClipboard, 4) == 0) {
        if (!recvClipboardFrom(m_dataStream)) {
          LOG_WARN("data channel: clipboard receive error from \"%s\"", getName().c_str());
          detachDataChannel();
          return;
        }
      } else {
        LOG_WARN("data channel: unexpected message from \"%s\"", getName().c_str());
        detachDataChannel();
        return;
      }
      if (m_dataStream == nullptr) {
        return;
      }
      n = m_dataStream->read(code, 4);
    }
  } catch (const std::exception &e) {
    LOG_WARN("data channel: error reading from \"%s\": %s", getName().c_str(), e.what());
    detachDataChannel();
  }
}

bool ClientProxy1_9::parseDataChannelMessage(deskflow::IStream *stream, const uint8_t *code)
{
  if (memcmp(code, kMsgDFileDragData, 4) == 0) {
    uint32_t id = 0;
    uint32_t entry = 0;
    std::string data;
    if (ProtocolUtil::readf(stream, kMsgDFileDragData + 4, &id, &entry, &data)) {
      getServer()->fileDragReceiver().data(id, entry, data);
    }
    return true;
  }
  if (memcmp(code, kMsgDFileDragDataZstd, 4) == 0) {
    uint32_t id = 0;
    uint32_t entry = 0;
    std::string compressed;
    if (ProtocolUtil::readf(stream, kMsgDFileDragDataZstd + 4, &id, &entry, &compressed)) {
      if (auto raw = deskflow::zstd::decompress(compressed, kChunkSize * 2)) {
        getServer()->fileDragReceiver().data(id, entry, *raw);
      } else {
        LOG_ERR("file drag: failed to decompress chunk for transfer %u entry %u", id, entry);
        getServer()->fileDragReceiver().cancelled(id, static_cast<uint8_t>(CancelReason::Error));
      }
    }
    return true;
  }
  if (memcmp(code, kMsgDFileDragFileEnd, 4) == 0) {
    uint32_t id = 0;
    uint32_t entry = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragFileEnd + 4, &id, &entry)) {
      getServer()->fileDragReceiver().fileEnd(id, entry);
    }
    return true;
  }
  return false;
}

bool ClientProxy1_9::parseMessage(const uint8_t *code)
{
  auto *stream = getStream();
  if (parseDataChannelMessage(stream, code)) {
    return true;
  } else if (memcmp(code, kMsgDFileDragAck, 4) == 0) {
    uint32_t id = 0;
    uint32_t chunks = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragAck + 4, &id, &chunks)) {
      m_sender.ack(id, chunks);
    }
  } else if (memcmp(code, kMsgDFileDragDrop, 4) == 0) {
    uint32_t id = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragDrop + 4, &id)) {
      m_sender.markDropped(id);
    }
  } else if (memcmp(code, kMsgDFileDragBegin, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(stream, kMsgDFileDragBegin + 4, &id, &manifest)) {
      getServer()->fileDragIncoming(this, id, m_manifestParts.finish(id, manifest));
    }
  } else if (memcmp(code, kMsgDFileDragPreview, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(stream, kMsgDFileDragPreview + 4, &id, &manifest)) {
      getServer()->fileDragIncoming(this, id, manifest, true);
    }
  } else if (memcmp(code, kMsgDFileDragManifest, 4) == 0) {
    uint32_t id = 0;
    std::string manifest;
    if (ProtocolUtil::readf(stream, kMsgDFileDragManifest + 4, &id, &manifest)) {
      getServer()->fileDragReceiver().completeManifest(id, m_manifestParts.finish(id, manifest), this);
    }
  } else if (memcmp(code, kMsgDFileDragManifestPart, 4) == 0) {
    uint32_t id = 0;
    std::string part;
    if (ProtocolUtil::readf(stream, kMsgDFileDragManifestPart + 4, &id, &part) && !m_manifestParts.addPart(id, part)) {
      LOG_WARN("file drag: file list of transfer %u is too large", id);
    }
  } else if (memcmp(code, kMsgDFileDragCancel, 4) == 0) {
    uint32_t id = 0;
    uint8_t reason = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragCancel + 4, &id, &reason)) {
      // ids from the two directions never overlap (see FileDragSender)
      if (m_sender.owns(id)) {
        m_sender.cancelled(id, reason);
      } else {
        getServer()->fileDragReceiver().cancelled(id, reason);
      }
    }
  } else if (memcmp(code, kMsgDFileDragState, 4) == 0) {
    uint8_t dragging = 0;
    if (ProtocolUtil::readf(stream, kMsgDFileDragState + 4, &dragging)) {
      m_clientDragging = dragging != 0;
      LOG_DEBUG("file drag: \"%s\" %s dragging files", getName().c_str(), m_clientDragging ? "is" : "stopped");
    }
  } else {
    return ClientProxy1_8::parseMessage(code);
  }
  return true;
}
