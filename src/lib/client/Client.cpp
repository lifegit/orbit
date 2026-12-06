/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 - 2026 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2012 - 2016, 2026 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2002 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "client/Client.h"

#include "arch/Arch.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "client/ServerProxy.h"
#include "client/ServerProxy1_10.h"
#include "client/ServerProxy1_7.h"
#include "client/ServerProxy1_8.h"
#include "client/ServerProxy1_9.h"
#include "common/NetworkProtocol.h"
#include "common/Settings.h"
#include "deskflow/Clipboard.h"
#include "deskflow/Computer.h"
#include "deskflow/DeskflowException.h"
#include "deskflow/IPlatformComputer.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/ScreenUnlock.h"
#include "deskflow/StreamChunker.h"
#include "deskflow/ipc/CoreIpc.h"
#include "net/IDataSocket.h"
#include "net/ISocketFactory.h"
#include "net/SecureSocket.h"
#include "net/TCPSocket.h"

#include <QMetaEnum>

#include <algorithm>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <random>

//
// Client
//

Client::DisconnectRequest::DisconnectRequest(Kind kind, const char *message)
    : m_kind(kind),
      m_message(message != nullptr ? message : "")
{
}

Client::DisconnectRequest::DisconnectRequest(deskflow::core::ConnectionRefusal reason, const char *message)
    : m_kind(Kind::Refuse),
      m_refusalReason(reason),
      m_message(message != nullptr ? message : "")
{
}

Client::Client(
    IEventQueue *events, const std::string &name, const NetworkAddress &address, ISocketFactory *socketFactory,
    deskflow::Computer *computer
)
    : m_name(name),
      m_serverAddress(address),
      m_socketFactory(socketFactory),
      m_computer(computer),
      m_events(events),
      m_useSecureNetwork(Settings::value(Settings::Security::TlsEnabled).toBool())
{
  assert(m_socketFactory != nullptr);
  assert(m_computer != nullptr);

  m_events->addHandler(EventTypes::ClientRouteHandoff, m_events->getSystemTarget(), [this](const auto &event) {
    beginRouteHandoff(static_cast<const RouteHandoffRequest *>(event.getDataObject())->endpoint);
  });

  m_events->addHandler(EventTypes::ClientDataRoutes, m_events->getSystemTarget(), [this](const auto &event) {
    setDataRouteEndpoints(static_cast<const DataRoutesUpdate *>(event.getDataObject())->endpoints);
  });

  m_events->addHandler(EventTypes::ClientRouteProbe, m_events->getSystemTarget(), [this](const auto &event) {
    beginActiveRouteProbe(static_cast<const RouteProbeRequest *>(event.getDataObject())->id);
  });

  // register suspend/resume event handlers
  m_events->addHandler(EventTypes::ComputerSuspend, getEventTarget(), [this](const auto &) { handleSuspend(); });
  m_events->addHandler(EventTypes::ComputerResume, getEventTarget(), [this](const auto &) { handleResume(); });
}

Client::~Client()
{
  m_events->removeHandler(EventTypes::ComputerSuspend, getEventTarget());
  m_events->removeHandler(EventTypes::ComputerResume, getEventTarget());

  m_events->removeHandler(EventTypes::ClientRouteHandoff, m_events->getSystemTarget());
  m_events->removeHandler(EventTypes::ClientDataRoutes, m_events->getSystemTarget());
  m_events->removeHandler(EventTypes::ClientRouteProbe, m_events->getSystemTarget());

  cleanupTimer();
  cleanupComputer();
  cleanupConnecting();
  cleanupConnection();
  delete m_socketFactory;
}

void Client::setServerAddress(const NetworkAddress &address)
{
  m_serverAddress = address;
}

void Client::connect(size_t addressIndex)
{
  if (m_stream != nullptr) {
    return;
  }
  if (m_suspended) {
    m_connectOnResume = true;
    return;
  }

  auto securityLevel = m_useSecureNetwork ? SecurityLevel::PeerAuth : SecurityLevel::PlainText;

  try {
    // resolve the server hostname.  do this every time we connect
    // in case we couldn't resolve the address earlier or the address
    // has changed (which can happen frequently if this is a laptop
    // being shuttled between various networks).  patch by Brent
    // Priddy.
    m_resolvedAddressesCount = m_serverAddress.resolve(addressIndex);

    // m_serverAddress will be null if the hostname address is not reolved
    if (m_serverAddress.getAddress() != nullptr) {
      // to help users troubleshoot, show server host name (issue: 60)
      LOG_DEBUG(
          "connecting to '%s': %s:%i", m_serverAddress.getHostname().c_str(),
          ARCH->addrToString(m_serverAddress.getAddress()).c_str(), m_serverAddress.getPort()
      );
      ipcSendConnectionState(deskflow::core::ConnectionState::Connecting);
    }

    // create the socket
    IDataSocket *socket = m_socketFactory->create(ARCH->getAddrFamily(m_serverAddress.getAddress()), securityLevel);
    bindNetworkInterface(socket);

    // filter socket messages, including a packetizing filter
    m_stream = new PacketStreamFilter(m_events, socket, true);

    // connect
    LOG_VERBOSE("connecting to server");
    setupConnecting();
    setupTimer();
    socket->connect(m_serverAddress);
  } catch (BaseException &e) {
    cleanupTimer();
    cleanupConnecting();
    cleanupStream();
    LOG_VERBOSE("connection failed");
    sendConnectionFailedEvent(e.what());
    return;
  }
}

void Client::beginActiveRouteProbe(quint64 id)
{
  if (!m_ready || m_peerProtocolMinor < 15 || m_routeCandidate) {
    ipcSendToClient("activeRouteProbe", QString::number(id) + QStringLiteral(":-1"));
    return;
  }
  m_activeRouteProbeId = id;
  m_routeProbeCount = 0;
  m_routeProbeTime.start();
  sendRoutePing();
}

void Client::sendRoutePing()
{
  m_routePingTime.start();
  ProtocolUtil::writef(m_stream, kMsgRoutePing, ++m_routePingSequence);
}

void Client::receiveRoutePong(uint32_t sequence)
{
  if (!m_activeRouteProbeId || sequence != m_routePingSequence)
    return;
  if (m_routeProbeTime.hasExpired(5000) || m_routeCandidate) {
    m_activeRouteProbeId = 0;
    return;
  }

  m_routeProbeSamples[m_routeProbeCount++] = m_routePingTime.nsecsElapsed();
  if (m_routeProbeCount < m_routeProbeSamples.size()) {
    sendRoutePing();
    return;
  }

  std::ranges::sort(m_routeProbeSamples);
  const auto median = m_routeProbeSamples[m_routeProbeSamples.size() / 2];
  const auto jitter = m_routeProbeSamples.back() - m_routeProbeSamples.front();
  LOG_INFO("active route probe: median-rtt-ns=%lld jitter-ns=%lld",
           static_cast<long long>(median), static_cast<long long>(jitter));
  ipcSendToClient("activeRouteProbe", QStringLiteral("%1:%2:%3").arg(m_activeRouteProbeId).arg(median).arg(jitter));
  m_activeRouteProbeId = 0;
}

void Client::publishRoutePeerAddress()
{
  if (const auto address = m_serverAddress.getAddress())
    ipcSendToClient("routePeerAddress", QString::fromStdString(ARCH->addrToString(address)));
}

void Client::beginRouteHandoff(const std::string &endpoint)
{
  auto *active = dynamic_cast<PacketStreamFilter *>(m_stream);
  auto *oldSocket = active ? dynamic_cast<SecureSocket *>(active->getStream()) : nullptr;
  if (!m_ready || m_peerProtocolMinor < 15 || !oldSocket || m_routeCandidate || endpoint.empty() ||
      oldSocket->authenticatedPeerFingerprint().isEmpty()) {
    ipcSendToClient("routeHandoffFailed", QString::fromStdString(endpoint));
    return;
  }

  m_routeCandidateEndpoint = endpoint;
  try {
    m_routeCandidateAddress = NetworkAddress(endpoint, kDefaultPort);
    m_routeCandidateAddress.resolve();
    if (!m_routeCandidateAddress.isValid()) {
      failRouteCandidate();
      return;
    }
    auto *socket = m_socketFactory->create(
        ARCH->getAddrFamily(m_routeCandidateAddress.getAddress()), SecurityLevel::PeerAuth);
    auto *secureCandidate = dynamic_cast<SecureSocket *>(socket);
    if (!secureCandidate) {
      delete socket;
      failRouteCandidate();
      return;
    }
    secureCandidate->setRouteCandidatePin(oldSocket->authenticatedPeerFingerprint());
    m_routeCandidate = std::make_unique<PacketStreamFilter>(m_events, socket);
    const auto target = m_routeCandidate->getEventTarget();
    m_events->addHandler(EventTypes::StreamInputReady, target, [this](const auto &) {
      try {
        readRouteCandidate();
      } catch (const BaseException &error) {
        LOG_WARN("invalid route candidate handshake: %s", error.what());
        failRouteCandidate();
      }
    });
    for (const auto type : {EventTypes::SocketDisconnected, EventTypes::DataSocketConnectionFailed,
                            EventTypes::StreamInputShutdown, EventTypes::StreamOutputShutdown,
                            EventTypes::StreamOutputError, EventTypes::StreamInputFormatError}) {
      m_events->addHandler(type, target, [this](const auto &) { failRouteCandidate(); });
    }
    m_routeCandidateTimer = m_events->newOneShotTimer(5.0, nullptr);
    m_events->addHandler(EventTypes::Timer, m_routeCandidateTimer, [this](const auto &) { failRouteCandidate(); });
    socket->connect(m_routeCandidateAddress);
  } catch (const BaseException &error) {
    LOG_WARN("route candidate failed: %s", error.what());
    failRouteCandidate();
  }
}

void Client::readRouteCandidate()
{
  if (m_routeCommitPending)
    return;

  auto *active = static_cast<PacketStreamFilter *>(m_stream);
  auto *oldSocket = dynamic_cast<SecureSocket *>(active->getStream());
  auto *newSocket = dynamic_cast<SecureSocket *>(m_routeCandidate->getStream());
  if (!oldSocket || !newSocket || newSocket->authenticatedPeerFingerprint().isEmpty() ||
      newSocket->authenticatedPeerFingerprint() != oldSocket->authenticatedPeerFingerprint()) {
    failRouteCandidate();
    return;
  }

  if (!m_routeCandidateGreeted) {
    std::string protocol;
    int16_t major = 0;
    int16_t minor = 0;
    if (m_routeCandidate->getSize() != 11 ||
        !ProtocolUtil::readf(m_routeCandidate.get(), kMsgHello, &protocol, &major, &minor) ||
        networkProtocolFromString(QString::fromStdString(protocol)) == NetworkProtocol::Unknown ||
        major != kProtocolMajorVersion || minor < 15) {
      failRouteCandidate();
      return;
    }

    m_routeCandidateGreeted = true;
    const std::string hello = protocol + kMsgHelloBackArgs + "%1i";
    ProtocolUtil::writef(m_routeCandidate.get(), hello.c_str(), kProtocolMajorVersion, 15, &m_name, uint32_t(1));
    return;
  }

  std::string token;
  if (m_routeCandidate->getSize() != 44 ||
      !ProtocolUtil::readf(m_routeCandidate.get(), kMsgRouteCandidateReady, &token) || token.size() != 36) {
    failRouteCandidate();
    return;
  }

  ProtocolUtil::writef(active, kMsgRouteCommit, &token);
  active->holdWrites();
  m_routeCommitPending = true;
}

void Client::clearRouteCandidate()
{
  if (m_routeCandidateTimer) {
    m_events->removeHandler(EventTypes::Timer, m_routeCandidateTimer);
    m_events->deleteTimer(m_routeCandidateTimer);
    m_routeCandidateTimer = nullptr;
  }
  if (m_routeCandidate) {
    m_events->removeHandlers(m_routeCandidate->getEventTarget());
    m_routeCandidate.reset();
  }
  m_routeCandidateGreeted = false;
  m_routeCommitPending = false;
}

void Client::failRouteCandidate()
{
  const bool commitMayHaveReachedPeer = m_routeCommitPending;
  clearRouteCandidate();
  ipcSendToClient("routeHandoffFailed", QString::fromStdString(m_routeCandidateEndpoint));
  if (commitMayHaveReachedPeer) {
    auto *request = new DisconnectRequest(DisconnectRequest::Kind::Disconnect, "route handoff acknowledgement lost");
    m_events->addEvent(Event(EventTypes::ClientDisconnectRequested, m_stream->getEventTarget(), request));
  }
}

void Client::setDataRouteEndpoints(const std::vector<std::string> &endpoints)
{
  if (endpoints == m_dataRouteEndpoints) {
    return;
  }
  m_dataRouteEndpoints = endpoints;
  if (!m_ready || m_peerProtocolMinor < 16) {
    return;
  }
  // If a higher-priority route appeared (e.g. Thunderbolt or AWDL ahead of LAN/BLE),
  // or no data channel is currently active, switch the data channel to the best route.
  // Never tear down an active data channel mid-transfer; defer the switch until idle.
  const std::string best = !m_dataRouteEndpoints.empty() ? m_dataRouteEndpoints.front() : std::string();
  if (!m_dataChannelReady) {
    m_dataRouteSwitchPending = false;
    auto oldChannel = std::move(m_dataChannel);
    if (oldChannel) {
      m_events->removeHandlers(oldChannel->getEventTarget());
    }
    closeDataChannel();
    m_dataRouteIndex = 0;
    connectNextDataChannel();
  } else if (!best.empty() && best != m_dataChannelEndpoint) {
    if (hasActiveFileTransfer()) {
      m_dataRouteSwitchPending = true;
      LOG_INFO("data channel: deferring switch to %s until active transfer completes", best.c_str());
    } else {
      m_dataRouteSwitchPending = false;
      auto oldChannel = std::move(m_dataChannel);
      if (oldChannel) {
        m_events->removeHandlers(oldChannel->getEventTarget());
      }
      closeDataChannel();
      m_dataRouteIndex = 0;
      connectNextDataChannel();
    }
  } else {
    m_dataRouteSwitchPending = false;
  }
}

void Client::connectNextDataChannel()
{
  if (!m_ready || m_peerProtocolMinor < 16 || m_dataChannel) {
    return;
  }
  auto *active = dynamic_cast<PacketStreamFilter *>(m_stream);
  auto *oldSocket = active ? dynamic_cast<SecureSocket *>(active->getStream()) : nullptr;

  // Build effective candidate list: GUI-supplied priority list (Thunderbolt -> AWDL -> LAN -> BLE),
  // falling back to the current control connection's host if none provided.
  std::string endpoint;
  while (m_dataRouteIndex < m_dataRouteEndpoints.size()) {
    const std::string &cand = m_dataRouteEndpoints[m_dataRouteIndex++];
    if (!cand.empty()) {
      endpoint = cand;
      break;
    }
  }
  bool useControlAddress = false;
  if (endpoint.empty() && m_dataRouteEndpoints.empty() && m_dataRouteIndex == 0) {
    m_dataRouteIndex = 1;
    useControlAddress = true;
    const int port = m_serverAddress.getPort();
    endpoint = (port == kDefaultPort)
                   ? m_serverAddress.getHostname()
                   : (m_serverAddress.getHostname() + ":" + std::to_string(port));
  }
  if (endpoint.empty()) {
    LOG_DEBUG("data channel: no reachable candidate, using control channel");
    return;
  }

  m_dataChannelEndpoint = endpoint;
  try {
    m_dataChannelAddress = useControlAddress ? m_serverAddress : NetworkAddress(endpoint, kDefaultPort);
    if (!useControlAddress) {
      m_dataChannelAddress.resolve();
    }
    if (!m_dataChannelAddress.isValid()) {
      failDataChannel();
      return;
    }
    const SecurityLevel secLevel = oldSocket ? SecurityLevel::PeerAuth : SecurityLevel::PlainText;
    auto *socket = m_socketFactory->create(ARCH->getAddrFamily(m_dataChannelAddress.getAddress()), secLevel);
    if (auto *tcp = dynamic_cast<TCPSocket *>(socket)) {
      tcp->setServiceType(IArchNetwork::SocketServiceType::Background);
    }
    if (oldSocket) {
      auto *secureData = dynamic_cast<SecureSocket *>(socket);
      if (!secureData || oldSocket->authenticatedPeerFingerprint().isEmpty()) {
        delete socket;
        failDataChannel();
        return;
      }
      secureData->setRouteCandidatePin(oldSocket->authenticatedPeerFingerprint());
    }
    m_dataChannel = std::make_unique<PacketStreamFilter>(m_events, socket);
    const auto target = m_dataChannel->getEventTarget();
    m_events->addHandler(EventTypes::StreamInputReady, target, [this](const auto &) {
      try {
        readDataChannel();
      } catch (const BaseException &error) {
        LOG_WARN("data channel error: %s", error.what());
        failDataChannel();
      }
    });
    for (const auto type : {EventTypes::SocketDisconnected, EventTypes::DataSocketConnectionFailed,
                            EventTypes::StreamInputShutdown, EventTypes::StreamOutputShutdown,
                            EventTypes::StreamOutputError, EventTypes::StreamInputFormatError}) {
      m_events->addHandler(type, target, [this](const auto &) { failDataChannel(); });
    }
    m_dataChannelTimer = m_events->newOneShotTimer(5.0, nullptr);
    m_events->addHandler(EventTypes::Timer, m_dataChannelTimer, [this](const auto &) { failDataChannel(); });
    LOG_INFO("data channel: connecting via %s", m_dataChannelEndpoint.c_str());
    socket->connect(m_dataChannelAddress);
  } catch (const BaseException &error) {
    LOG_WARN("data channel connect failed via %s: %s", m_dataChannelEndpoint.c_str(), error.what());
    failDataChannel();
  }
}

void Client::readDataChannel()
{
  if (!m_dataChannel) {
    return;
  }
  if (!m_dataChannelReady) {
    auto *active = dynamic_cast<PacketStreamFilter *>(m_stream);
    auto *oldSocket = active ? dynamic_cast<SecureSocket *>(active->getStream()) : nullptr;
    if (oldSocket) {
      auto *newSocket = dynamic_cast<SecureSocket *>(m_dataChannel->getStream());
      if (!newSocket || newSocket->authenticatedPeerFingerprint().isEmpty() ||
          newSocket->authenticatedPeerFingerprint() != oldSocket->authenticatedPeerFingerprint()) {
        failDataChannel();
        return;
      }
    }

    if (!m_dataChannelGreeted) {
      std::string protocol;
      int16_t major = 0;
      int16_t minor = 0;
      if (m_dataChannel->getSize() != 11 ||
          !ProtocolUtil::readf(m_dataChannel.get(), kMsgHello, &protocol, &major, &minor) ||
          networkProtocolFromString(QString::fromStdString(protocol)) == NetworkProtocol::Unknown ||
          major != kProtocolMajorVersion || minor < 16) {
        failDataChannel();
        return;
      }
      m_dataChannelGreeted = true;
      const std::string hello = protocol + kMsgHelloBackArgs + "%1i";
      ProtocolUtil::writef(m_dataChannel.get(), hello.c_str(), kProtocolMajorVersion, 16, &m_name, uint32_t(2));
      return;
    }

    uint8_t ok = 0;
    if (!ProtocolUtil::readf(m_dataChannel.get(), kMsgDataChannelReady, &ok) || ok != 1) {
      failDataChannel();
      return;
    }

    if (m_dataChannelTimer) {
      m_events->removeHandler(EventTypes::Timer, m_dataChannelTimer);
      m_events->deleteTimer(m_dataChannelTimer);
      m_dataChannelTimer = nullptr;
    }
    m_dataChannelReady = true;
    if (auto *proxy = dynamic_cast<ServerProxy1_9 *>(m_server)) {
      proxy->setFileDragDataStream(m_dataChannel.get());
    }
    if (m_server != nullptr) {
      m_server->setClipboardStream(m_dataChannel.get());
    }
    LOG_INFO("data channel: ready via %s (background QoS)", m_dataChannelEndpoint.c_str());
    ipcSendToClient("dataChannelEndpoint", QString::fromStdString(m_dataChannelEndpoint));
    return;
  }

  // Ready state: dispatch incoming bulk file drag and clipboard messages.
  uint8_t code[4];
  uint32_t n = m_dataChannel->read(code, 4);
  while (n != 0) {
    if (n != 4) {
      failDataChannel();
      return;
    }
    auto *proxy = dynamic_cast<ServerProxy1_9 *>(m_server);
    if (proxy != nullptr && proxy->parseDataChannelMessage(m_dataChannel.get(), code)) {
      // handled
    } else if (m_server != nullptr && memcmp(code, kMsgDClipboard, 4) == 0) {
      m_server->setClipboardFrom(m_dataChannel.get());
    } else {
      LOG_WARN("data channel: unexpected message from server");
      failDataChannel();
      return;
    }
    if (!m_dataChannel) {
      return;
    }
    n = m_dataChannel->read(code, 4);
  }
}

void Client::closeDataChannel()
{
  if (m_dataChannelTimer) {
    m_events->removeHandler(EventTypes::Timer, m_dataChannelTimer);
    m_events->deleteTimer(m_dataChannelTimer);
    m_dataChannelTimer = nullptr;
  }
  if (auto *proxy = dynamic_cast<ServerProxy1_9 *>(m_server)) {
    proxy->setFileDragDataStream(nullptr);
  }
  if (m_server != nullptr) {
    m_server->setClipboardStream(nullptr);
  }
  if (m_dataChannel) {
    m_events->removeHandlers(m_dataChannel->getEventTarget());
    m_dataChannel.reset();
  }
  const bool wasReady = m_dataChannelReady;
  m_dataChannelGreeted = false;
  m_dataChannelReady = false;
  m_dataChannelEndpoint.clear();
  if (wasReady) {
    ipcSendToClient("dataChannelEndpoint", QString());
  }
}

void Client::failDataChannel()
{
  const bool wasReady = m_dataChannelReady;
  const std::string failedEp = m_dataChannelEndpoint;
  // Keep old PacketStreamFilter alive until after the replacement is allocated
  // so the heap allocator cannot reuse its address for stale queued events.
  auto oldChannel = std::move(m_dataChannel);
  if (oldChannel) {
    m_events->removeHandlers(oldChannel->getEventTarget());
  }
  closeDataChannel();
  if (!failedEp.empty()) {
    LOG_DEBUG("data channel: %s via %s", wasReady ? "disconnected" : "failed", failedEp.c_str());
  }
  if (m_ready && m_peerProtocolMinor >= 16) {
    connectNextDataChannel();
  }
}

bool Client::hasActiveFileTransfer() const
{
  const auto *proxy = dynamic_cast<ServerProxy1_9 *>(m_server);
  return (m_fileDragReceiver && m_fileDragReceiver->transfers() > 0) ||
         (proxy && proxy->activeOutgoingTransfers() > 0);
}

void Client::updateBulkTransferActivity()
{
  static constexpr uint64_t kBulkAwdlThresholdBytes = 20 * 1024 * 1024; // 20 MiB
  const auto *proxy = dynamic_cast<ServerProxy1_9 *>(m_server);
  const bool active =
      (m_fileDragReceiver && m_fileDragReceiver->hasLargeTransfer(kBulkAwdlThresholdBytes)) ||
      (proxy && proxy->hasLargeOutgoingTransfer(kBulkAwdlThresholdBytes));
  if (active != m_bulkTransferActive) {
    m_bulkTransferActive = active;
    ipcSendToClient("bulkTransferActive", active ? QStringLiteral("1") : QStringLiteral("0"));
  }
  if (m_dataRouteSwitchPending && !hasActiveFileTransfer() && m_ready && m_peerProtocolMinor >= 16) {
    m_dataRouteSwitchPending = false;
    const std::string best = !m_dataRouteEndpoints.empty() ? m_dataRouteEndpoints.front() : std::string();
    if (!best.empty() && best != m_dataChannelEndpoint) {
      LOG_INFO("data channel: transfer finished, switching to %s", best.c_str());
      closeDataChannel();
      m_dataRouteIndex = 0;
      connectNextDataChannel();
    }
  }
}

bool Client::takeRouteAddressChange()
{
  return std::exchange(m_routeAddressChanged, false);
}

bool Client::finishRouteHandoff(bool committed)
{
  if (!m_routeCommitPending || !m_routeCandidate)
    return false;

  auto *active = static_cast<PacketStreamFilter *>(m_stream);
  if (committed && !active->swapTransport(*m_routeCandidate)) {
    failRouteCandidate();
    return false;
  }

  active->resumeWrites();
  clearRouteCandidate();
  if (committed) {
    m_serverAddress = m_routeCandidateAddress;
    m_routeAddressChanged = true;
    publishRoutePeerAddress();
    if (auto *socket = dynamic_cast<SecureSocket *>(active->getStream()))
      ipcSendToClient("peerLocalAddress", socket->routeLocalAddress());
  }
  ipcSendToClient(committed ? "routeHandoffSucceeded" : "routeHandoffFailed",
                  QString::fromStdString(m_routeCandidateEndpoint));
  return true;
}

void Client::disconnect(const char *msg)
{
  cleanup();

  if (msg) {
    sendConnectionFailedEvent(msg);
  } else {
    sendEvent(EventTypes::ClientDisconnected);
  }
}

void Client::refuseConnection(deskflow::core::ConnectionRefusal reason, const char *msg)
{
  const auto metaEnum = QMetaEnum::fromType<deskflow::core::ConnectionRefusal>();
  ipcSendToClient("connectionRefused", metaEnum.valueToKey(static_cast<int>(reason)));

  cleanup();

  if (msg) {
    auto info = new FailInfo(msg);
    info->m_retry = true;
    Event event(EventTypes::ClientConnectionRefused, getEventTarget(), info, Event::EventFlags::DontFreeData);
    m_events->addEvent(std::move(event));
  }
}

void Client::handshakeComplete()
{
  m_ready = true;
  publishRoutePeerAddress();
  if (m_peerProtocolMinor >= 16) {
    m_dataRouteIndex = 0;
    connectNextDataChannel();
  }
  m_computer->enable();
  setupScreenLock();
  if (m_relativeMouseMoves && !m_hasRelativeRestorePosition) {
    saveRelativeRestorePosition();
  }
  sendEvent(EventTypes::ClientConnected);
}

bool Client::isConnected() const
{
  return (m_server != nullptr);
}

bool Client::isConnecting() const
{
  return (m_timer != nullptr);
}

NetworkAddress Client::getServerAddress() const
{
  return m_serverAddress;
}

size_t Client::getMaximumClipboardReceiveSizeBytes() const
{
  return m_maximumClipboardSize * 1024;
}

void *Client::getEventTarget() const
{
  return m_computer->getEventTarget();
}

bool Client::getClipboard(ClipboardID id, IClipboard *clipboard) const
{
  return m_computer->getClipboard(id, clipboard);
}

void Client::getShape(int32_t &x, int32_t &y, int32_t &w, int32_t &h) const
{
  m_computer->getShape(x, y, w, h);
}

void Client::getCursorPos(int32_t &x, int32_t &y) const
{
  m_computer->getCursorPos(x, y);
}

void Client::enter(int32_t xAbs, int32_t yAbs, uint32_t, KeyModifierMask mask, bool)
{
  m_active = true;
  if (m_relativeMouseMoves && m_hasRelativeRestorePosition) {
    xAbs = m_relativeRestoreX;
    yAbs = m_relativeRestoreY;
    LOG_VERBOSE("using relative restore position: %d,%d", xAbs, yAbs);
  }
  m_mouseUpSinceEnter = false;
  m_computer->mouseMove(xAbs, yAbs);
  m_computer->enter(mask);

  if (m_fileDragReturning) {
    m_fileDragReturning = false;
    std::vector<std::string> paths;
    paths.swap(m_fileDragOutPaths);
    m_leftButtonDown = true;
    m_fileDragReported = false;
    if (!m_computer->beginLocalFileDrag(paths)) {
      LOG_WARN("file drag: could not resume the original drag here");
    }
  }

  if (m_fileDragReceiver && m_fileDragReceiver->startPending()) {
    m_fileDragReceiver->startDrag();
  }
}

bool Client::leave()
{
  if (m_relativeMouseMoves) {
    saveRelativeRestorePosition();
  }
  m_active = false;

  m_computer->leave();

  if (m_enableClipboard) {
    // send clipboards that we own and that have changed
    for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
      if (m_ownClipboard[id]) {
        sendClipboard(id);
      }
    }
  }

  return true;
}

void Client::setClipboard(ClipboardID id, const IClipboard *clipboard)
{
  m_computer->setClipboard(id, clipboard);
  m_ownClipboard[id] = false;
  m_sentClipboard[id] = false;
}

void Client::grabClipboard(ClipboardID id)
{
  m_computer->grabClipboard(id);
  m_ownClipboard[id] = false;
  m_sentClipboard[id] = false;
}

void Client::setClipboardDirty(ClipboardID, bool)
{
  assert(0 && "shouldn't be called");
}

void Client::keyDown(KeyID id, KeyModifierMask mask, KeyButton button, const std::string &lang)
{
  m_computer->keyDown(id, mask, button, lang);
}

void Client::keyRepeat(KeyID id, KeyModifierMask mask, int32_t count, KeyButton button, const std::string &lang)
{
  m_computer->keyRepeat(id, mask, count, button, lang);
}

void Client::keyUp(KeyID id, KeyModifierMask mask, KeyButton button)
{
  m_computer->keyUp(id, mask, button);
}

void Client::mouseDown(ButtonID id)
{
  if (id == kButtonLeft) {
    m_fileDragOutPaths.clear();
    m_fileDragReturning = false;
    m_leftButtonDown = true;
    m_fileDragCheckedAt = 0;
  }
  m_computer->mouseDown(id);
}

void Client::mouseUp(ButtonID id)
{
  m_mouseUpSinceEnter = true;
  m_computer->mouseUp(id);
  if (id == kButtonLeft) {
    m_leftButtonDown = false;
    m_fileDragOutPaths.clear();
    m_fileDragReturning = false;
    updateFileDragState(true);
  }
}

void Client::mouseMove(int32_t x, int32_t y)
{
  m_computer->mouseMove(x, y);
  if (m_leftButtonDown) {
    updateFileDragState(false);
  }
}

void Client::mouseRelativeMove(int32_t dx, int32_t dy)
{
  m_computer->mouseRelativeMove(dx, dy);
}

void Client::mouseWheel(int32_t xDelta, int32_t yDelta)
{
  m_computer->mouseWheel(xDelta, yDelta);
}

void Client::screensaver(bool activate)
{
  m_computer->screensaver(activate);
}

void Client::resetOptions()
{
  m_relativeMouseMoves = false;
  m_hasRelativeRestorePosition = false;
  m_computer->resetOptions();
}

void Client::setOptions(const OptionsList &options)
{
  if (options.size() % 2 != 0) {
    LOG_ERR("options are the incorrect size, can not process them");
    return;
  }

  for (auto index = options.begin(); index != options.end(); ++index) {
    const OptionID id = *index;
    if (id == kOptionClipboardSharing) {
      index++;
      if (index != options.end()) {
        if (!*index) {
          LOG_INFO("clipboard sharing disabled by server");
        }
        m_enableClipboard = *index;
      }
    } else if (id == kOptionClipboardSharingSize) {
      index++;
      if (index != options.end()) {
        m_maximumClipboardSize = *index;
      }
    } else if (id == kOptionRelativeMouseMoves) {
      index++;
      if (index != options.end()) {
        m_relativeMouseMoves = (*index != 0);
        if (m_relativeMouseMoves && m_ready && !m_hasRelativeRestorePosition) {
          saveRelativeRestorePosition();
        }
      }
    }
  }

  if (m_enableClipboard && !m_maximumClipboardSize) {
    m_enableClipboard = false;
    LOG_INFO("clipboard sharing is disabled because the server set the maximum clipboard size to 0");
  }

  m_computer->setOptions(options);
}

void Client::saveRelativeRestorePosition()
{
  m_computer->getCursorPos(m_relativeRestoreX, m_relativeRestoreY);
  m_hasRelativeRestorePosition = true;
  LOG_VERBOSE("saved relative restore position: %d,%d", m_relativeRestoreX, m_relativeRestoreY);
}

std::string Client::getName() const
{
  return m_name;
}

void Client::sendClipboard(ClipboardID id)
{
  // note -- m_mutex must be locked on entry
  assert(m_computer != nullptr);
  assert(m_server != nullptr);

  // get clipboard data.  set the clipboard time to the last
  // clipboard time before getting the data from the computer
  // as the computer may detect an unchanged clipboard and
  // avoid copying the data.
  Clipboard clipboard;
  if (clipboard.open(m_timeClipboard[id])) {
    clipboard.close();
  }
  m_computer->getClipboard(id, &clipboard);

  // check time
  if (m_timeClipboard[id] == 0 || clipboard.getTime() != m_timeClipboard[id]) {
    // marshall the data
    std::string data = clipboard.marshall();
    if (data.size() >= m_maximumClipboardSize * 1024) {
      LOG_WARN("not sending clipboard data, exceeds limit: %zu KB", m_maximumClipboardSize);
      return;
    }

    // save new time
    m_timeClipboard[id] = clipboard.getTime();
    // save and send data if different or not yet sent
    if (!m_sentClipboard[id] || data != m_dataClipboard[id]) {
      m_sentClipboard[id] = true;
      m_dataClipboard[id] = data;
      m_server->onClipboardChanged(id, &clipboard);
    }
  }
}

void Client::sendEvent(EventTypes type)
{
  m_events->addEvent(Event(type, getEventTarget()));
}

void Client::sendConnectionFailedEvent(const char *msg)
{
  auto *info = new FailInfo(msg);
  info->m_retry = true;
  Event event(EventTypes::ClientConnectionFailed, getEventTarget(), info, Event::EventFlags::DontFreeData);
  m_events->addEvent(std::move(event));
}

void Client::setupConnecting()
{
  assert(m_stream != nullptr);

  if (Settings::value(Settings::Security::TlsEnabled).toBool()) {
    m_events->addHandler(EventTypes::DataSocketSecureConnected, m_stream->getEventTarget(), [this](const auto &) {
      handleConnected();
    });
  } else {
    m_events->addHandler(EventTypes::DataSocketConnected, m_stream->getEventTarget(), [this](const auto &) {
      handleConnected();
    });
  }
  m_events->addHandler(EventTypes::DataSocketConnectionFailed, m_stream->getEventTarget(), [this](const auto &e) {
    handleConnectionFailed(e);
  });
}

void Client::setupConnection()
{
  assert(m_stream != nullptr);

  m_events->addHandler(EventTypes::ClientDisconnectRequested, m_stream->getEventTarget(), [this](const auto &e) {
    handleDisconnectRequested(e);
  });
  m_events->addHandler(EventTypes::SocketDisconnected, m_stream->getEventTarget(), [this](const auto &) {
    handleDisconnected();
  });
  m_events->addHandler(EventTypes::StreamInputReady, m_stream->getEventTarget(), [this](const auto &) {
    handleHello();
  });
  m_events->addHandler(EventTypes::StreamOutputError, m_stream->getEventTarget(), [this](const auto &) {
    handleOutputError();
  });
  m_events->addHandler(EventTypes::StreamInputShutdown, m_stream->getEventTarget(), [this](const auto &) {
    handleDisconnected();
  });
  m_events->addHandler(EventTypes::StreamOutputShutdown, m_stream->getEventTarget(), [this](const auto &) {
    handleDisconnected();
  });
}

bool Client::setupComputer(int16_t protocolMinor)
{
  assert(m_server == nullptr);

  m_ready = false;

  // only 1.6 and later have a proxy: the clipboard, mouse wheel and key message formats
  // differ below that, and nothing older (synergy 1.4 and earlier) still needs supporting.
  // a version with no case is refused by the hello handler.
  switch (protocolMinor) {
  case 6:
    m_server = new ServerProxy(this, m_stream, m_events);
    break;
  case 7:
    m_server = new ServerProxy1_7(this, m_stream, m_events);
    break;
  case 8:
    m_server = new ServerProxy1_8(this, m_stream, m_events);
    break;
  case 9:
    m_server = new ServerProxy1_9(this, m_stream, m_events);
    break;
  case 16: {
    auto *proxy = new ServerProxy1_10(this, m_stream, m_events, true, true);
    proxy->setFileDragProtocol1_16(true);
    proxy->setOnTransferActivityChanged([this] { updateBulkTransferActivity(); });
    m_server = proxy;
    break;
  }
  case 15:
  case 13:
    m_server = new ServerProxy1_10(this, m_stream, m_events, true, true);
    break;
  case 12:
  case 11:
    m_server = new ServerProxy1_10(this, m_stream, m_events, true);
    break;
  case 10:
    m_server = new ServerProxy1_10(this, m_stream, m_events);
    break;
  default:
    break;
  }

  if (m_server != nullptr) {
    m_events->addHandler(EventTypes::ComputerShapeChanged, getEventTarget(), [this](const auto &) {
      handleShapeChanged();
    });
    m_events->addHandler(EventTypes::ClipboardGrabbed, getEventTarget(), [this](const auto &e) {
      handleClipboardGrabbed(e);
    });
    m_fileDragReceiver = std::make_unique<deskflow::filedrag::FileDragReceiver>(m_events, m_computer);
    m_fileDragReceiver->setOnActivityChanged([this] { updateBulkTransferActivity(); });
  }
  return m_server != nullptr;
}

void Client::setupTimer()
{
  assert(m_timer == nullptr);
  m_timer = m_events->newOneShotTimer(2.0, nullptr);
  m_events->addHandler(EventTypes::Timer, m_timer, [this](const auto &) { handleConnectTimeout(); });
}

void Client::cleanup()
{
  m_connectOnResume = false;
  cleanupTimer();
  cleanupComputer();
  cleanupConnecting();
  cleanupConnection();
}

void Client::cleanupConnecting()
{
  if (m_stream != nullptr) {
    m_events->removeHandler(EventTypes::DataSocketConnected, m_stream->getEventTarget());
    m_events->removeHandler(EventTypes::DataSocketSecureConnected, m_stream->getEventTarget());
    m_events->removeHandler(EventTypes::DataSocketConnectionFailed, m_stream->getEventTarget());
  }
}

void Client::cleanupConnection()
{
  m_dataRouteSwitchPending = false;
  closeDataChannel();
  if (m_bulkTransferActive) {
    m_bulkTransferActive = false;
    ipcSendToClient("bulkTransferActive", QStringLiteral("0"));
  }
  if (m_stream != nullptr) {
    using enum EventTypes;
    m_events->removeHandler(StreamInputReady, m_stream->getEventTarget());
    m_events->removeHandler(StreamOutputError, m_stream->getEventTarget());
    m_events->removeHandler(StreamInputShutdown, m_stream->getEventTarget());
    m_events->removeHandler(StreamOutputShutdown, m_stream->getEventTarget());
    m_events->removeHandler(SocketDisconnected, m_stream->getEventTarget());
    m_events->removeHandler(ClientDisconnectRequested, m_stream->getEventTarget());
    cleanupStream();
  }
}

void Client::cleanupComputer()
{
  if (m_server != nullptr) {
    if (m_ready) {
      m_computer->disable();
      m_ready = false;
    }
    m_events->removeHandler(EventTypes::ComputerShapeChanged, getEventTarget());
    m_events->removeHandler(EventTypes::ClipboardGrabbed, getEventTarget());
    cleanupScreenLock();
    m_fileDragOutPaths.clear();
    m_fileDragReturning = false;
    m_fileDragReceiver.reset();
    m_leftButtonDown = false;
    m_fileDragReported = false;
    delete m_server;
    m_server = nullptr;
  }
}

void Client::cleanupTimer()
{
  if (m_timer != nullptr) {
    m_events->removeHandler(EventTypes::Timer, m_timer);
    m_events->deleteTimer(m_timer);
    m_timer = nullptr;
  }
}

void Client::cleanupStream()
{
  m_activeRouteProbeId = 0;
  clearRouteCandidate();
  delete m_stream;
  m_stream = nullptr;
}

void Client::handleConnected()
{
  LOG_VERBOSE("connected, waiting for hello");
  cleanupConnecting();
  setupConnection();

  // reset clipboard state
  for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
    m_ownClipboard[id] = false;
    m_sentClipboard[id] = false;
    m_timeClipboard[id] = 0;
  }
}

void Client::handleConnectionFailed(const Event &event)
{
  auto *info = static_cast<IDataSocket::ConnectionFailedInfo *>(event.getData());

  cleanupTimer();
  cleanupConnecting();
  cleanupStream();
  LOG_VERBOSE("connection failed");
  sendConnectionFailedEvent(info->m_what.c_str());
  delete info;
}

void Client::handleConnectTimeout()
{
  cleanupTimer();
  cleanupConnecting();
  cleanupConnection();
  cleanupStream();
  LOG_VERBOSE("connection timed out");
  sendConnectionFailedEvent("Timed out");
}

void Client::handleOutputError()
{
  cleanupTimer();
  cleanupComputer();
  cleanupConnection();
  LOG_WARN("error sending to server");
  sendEvent(EventTypes::ClientDisconnected);
}

void Client::handleDisconnected()
{
  cleanupTimer();
  cleanupComputer();
  cleanupConnection();
  LOG_VERBOSE("disconnected");
  sendEvent(EventTypes::ClientDisconnected);
}

void Client::handleDisconnectRequested(const Event &event)
{
  const auto *request = static_cast<const DisconnectRequest *>(event.getDataObject());
  if (request == nullptr) {
    disconnect(nullptr);
    return;
  }

  if (request->kind() == DisconnectRequest::Kind::Refuse) {
    refuseConnection(request->refusalReason(), request->message());
  } else {
    disconnect(request->message());
  }
}

void Client::handleShapeChanged()
{
  LOG_DEBUG("resolution changed");
  m_server->onInfoChanged();
}

void Client::handleClipboardGrabbed(const Event &event)
{
  if (!m_enableClipboard || (m_maximumClipboardSize == 0)) {
    return;
  }

  const auto *info = static_cast<const IComputer::ClipboardInfo *>(event.getData());

  // grab ownership
  m_server->onGrabClipboard(info->m_id);

  // we now own the clipboard and it has not been sent to the server
  m_ownClipboard[info->m_id] = true;
  m_sentClipboard[info->m_id] = false;
  m_timeClipboard[info->m_id] = 0;

  // if we're not the active computer then send the clipboard now,
  // otherwise we'll wait until we leave.
  if (!m_active) {
    sendClipboard(info->m_id);
  }
}

void Client::handleHello()
{
  int16_t serverMajor;
  int16_t serverMinor;

  // as luck would have it, both "Synergy" and "Barrier" are 7 chars,
  // so we eat 7 chars and then test for either protocol name.
  // we cannot re-use `readf` to check for various hello messages,
  // as `readf` eats bytes (advances the stream position reference).
  std::string protocolName;
  ProtocolUtil::readf(m_stream, kMsgHello, &protocolName, &serverMajor, &serverMinor);

  if (const auto proto = networkProtocolFromString(QString::fromStdString(protocolName));
      proto == NetworkProtocol::Unknown) {
    LOG_WARN("hello back received with protocol: '%s'", protocolName.c_str());
    sendConnectionFailedEvent("got invalid hello message from server");
    cleanupTimer();
    cleanupConnection();
    return;
  }

  if (serverMajor != kProtocolMajorVersion) {
    LOG_WARN("server protocol version not compatible: %d.%d", serverMajor, serverMinor);
    sendConnectionFailedEvent(IncompatibleClientException(serverMajor, serverMinor).what());
    cleanupTimer();
    cleanupConnection();
    return;
  }

  int16_t helloBackMinor = kProtocolMinorVersion;
  if (serverMinor < kProtocolMinorVersion) {
    helloBackMinor = serverMinor;
    LOG_INFO(
        "downgrading client protocol version from %d.%d to %d.%d", //
        kProtocolMajorVersion, kProtocolMinorVersion, kProtocolMajorVersion, helloBackMinor
    );
  }

  // no proxy speaks the negotiated version, so hang up as incompatible rather than
  // talk a version the client does not implement, the same rule the server applies
  // when it picks a client proxy
  if (!setupComputer(helloBackMinor)) {
    LOG_WARN("server protocol version not supported: %d.%d", serverMajor, serverMinor);
    sendConnectionFailedEvent(IncompatibleClientException(serverMajor, serverMinor).what());
    cleanupTimer();
    cleanupConnection();
    return;
  }

  m_peerProtocolMinor = helloBackMinor;

  LOG_DEBUG("saying hello back with version %s %d.%d", protocolName.c_str(), kProtocolMajorVersion, helloBackMinor);

  // dynamically build write format for hello back since `ProtocolUtil::writef`
  // doesn't support formatting fixed length strings yet.
  std::string helloBackMessage = protocolName + kMsgHelloBackArgs;
  if (helloBackMinor >= 15) {
    helloBackMessage += "%1i";
    ProtocolUtil::writef(m_stream, helloBackMessage.c_str(), kProtocolMajorVersion, helloBackMinor, &m_name, uint32_t(0));
  } else {
    ProtocolUtil::writef(m_stream, helloBackMessage.c_str(), kProtocolMajorVersion, helloBackMinor, &m_name);
  }

  // now connected but waiting to complete handshake
  cleanupTimer();

  // make sure we process any remaining messages later.  we won't
  // receive another event for already pending messages so we fake
  // one.
  if (m_stream->isReady()) {
    m_events->addEvent(Event(EventTypes::StreamInputReady, m_stream->getEventTarget()));
  }
}

void Client::handleSuspend()
{
  if (!m_suspended) {
    LOG_INFO("suspend");
    m_suspended = true;
    bool wasConnected = isConnected();
    disconnect(nullptr);
    m_connectOnResume = wasConnected;
  }
}

void Client::handleResume()
{
  if (m_suspended) {
    LOG_INFO("resume");
    m_suspended = false;
    if (m_connectOnResume) {
      m_connectOnResume = false;
      connect();
    }
  }
}

void Client::bindNetworkInterface(IDataSocket *socket) const
{
  const auto address = Settings::value(Settings::Core::Interface).toString();
  if (address.isEmpty())
    return;

  LOG_DEBUG("bind to network interface: %s", qPrintable(address));

  NetworkAddress bindAddress(address.toStdString());
  bindAddress.resolve();

  socket->bind(bindAddress);
}

void Client::trackpadEvent(const std::string &bytes)
{
  m_computer->trackpadEvent(bytes);
}

//
// file drag and drop
//

using deskflow::filedrag::CancelReason;
using deskflow::filedrag::FileDragReceiver;

void Client::fileDragBegin(uint32_t transferId, const std::string &manifest, bool preparing)
{
  if (!m_fileDragReceiver) {
    FileDragReceiver::refuse(transferId, m_server, CancelReason::Refused);
    return;
  }
  // the manifest can arrive just after enter (the server builds it in the
  // background); if the button was already released there is nothing to drag
  if (m_active && m_mouseUpSinceEnter) {
    LOG_INFO("file drag: button released before the drag could start");
    FileDragReceiver::refuse(transferId, m_server, CancelReason::Dropped);
    return;
  }
  // normally the server enters first and we start right away
  if (m_fileDragReceiver->begin(transferId, manifest, m_server, preparing) && m_active) {
    m_fileDragReceiver->startDrag();
  }
  updateBulkTransferActivity();
}

void Client::fileDragManifest(uint32_t transferId, const std::string &manifest)
{
  if (m_fileDragReceiver) {
    m_fileDragReceiver->completeManifest(transferId, manifest, m_server);
    updateBulkTransferActivity();
  }
}

void Client::fileDragData(uint32_t transferId, uint32_t index, const std::string &data)
{
  if (m_fileDragReceiver) {
    m_fileDragReceiver->data(transferId, index, data);
  }
}

void Client::fileDragFileEnd(uint32_t transferId, uint32_t index)
{
  if (m_fileDragReceiver) {
    m_fileDragReceiver->fileEnd(transferId, index);
  }
}

void Client::fileDragCancelled(uint32_t transferId, uint8_t reason)
{
  if (m_fileDragReceiver) {
    m_fileDragReceiver->cancelled(transferId, reason);
  }
}

void Client::updateFileDragState(bool force)
{
  if (m_server == nullptr) {
    return;
  }
  // reading the drag pasteboard costs an IPC: at most a few times a second
  const double now = Arch::time();
  if (!force && now - m_fileDragCheckedAt < 0.15) {
    return;
  }
  m_fileDragCheckedAt = now;

  std::vector<std::string> paths;
  const bool dragging = m_leftButtonDown && m_computer->getDraggedFiles(paths);
  if (dragging != m_fileDragReported) {
    m_fileDragReported = dragging;
    if (dragging) {
      LOG_INFO("file drag: dragging %zu item(s) here", paths.size());
    }
    m_server->sendFileDragState(dragging);
  }
}

void Client::fileDragReturn()
{
  // DGRT precedes enter on the same stream. Keep the paths until then so
  // the helper starts under the new cursor position, using the real files.
  m_fileDragReturning = !m_fileDragOutPaths.empty();
  LOG_INFO("file drag: original drag returns from the server");
}

void Client::fileDragHandOver()
{
  std::vector<std::string> paths;
  const bool dragging = m_leftButtonDown && m_computer->getDraggedFiles(paths);
  m_fileDragReported = false;
  if (!dragging) {
    // the server handed us its drag and the cursor goes back before the drop:
    // the server drags its own files again, so just end the drag here
    if (m_fileDragReceiver && m_fileDragReceiver->abortUndropped()) {
      LOG_INFO("file drag: the drag goes back to the server");
      m_computer->cancelLocalDrag();
      m_computer->mouseUp(kButtonLeft);
      return;
    }
    LOG_INFO("file drag: server asked for files, but no file drag is in progress");
    if (m_server != nullptr) {
      m_server->sendFileDragState(false);
    }
    return;
  }

  LOG_INFO("file drag: handing %zu item(s) over to the server", paths.size());
  // end the drag here: cancel it, then release the button the server pressed
  m_computer->cancelLocalDrag();
  m_computer->mouseUp(kButtonLeft);
  m_leftButtonDown = false;
  m_fileDragOutPaths.clear();
  if (m_server == nullptr || !m_server->startFileDrag(paths)) {
    LOG_WARN("file drag: nothing could be sent");
  } else {
    m_fileDragOutPaths = std::move(paths);
  }
}

//
// screen unlock with Touch ID on the server (see deskflow/ScreenUnlock.h)
//

namespace {

// a server key id no keyboard sends, for the typed password
const KeyButton kUnlockKeyButton = 0x1FE;

// the lock screen needs a moment after the display wakes; password prompts also
// need a short settle delay and a conservative per-key interval so macOS never drops characters
const double kUnlockWakeDelay = 1.0;
const double kPasswordPromptDelay = 0.15;
const double kUnlockKeyInterval = 0.05;

std::string newScreenUnlockToken()
{
  std::random_device random;
  std::string token;
  static const char *const kHex = "0123456789abcdef";
  for (int i = 0; i < 32; ++i) {
    token += kHex[random() & 0xF];
  }
  return token;
}

class UnlockPasswordData : public EventData
{
public:
  UnlockPasswordData(uint32_t seq, bool forLockScreen, bool ok, std::string password)
      : m_seq(seq), m_forLockScreen(forLockScreen), m_ok(ok), m_password(std::move(password))
  {
  }
  ~UnlockPasswordData() override
  {
    std::fill(m_password.begin(), m_password.end(), '\0');
  }

  uint32_t m_seq;
  bool m_forLockScreen;
  bool m_ok;
  std::string m_password;
};

} // namespace

void Client::setupScreenLock()
{
  const auto *proxy = dynamic_cast<ServerProxy1_10 *>(m_server);
  if (proxy == nullptr || !proxy->supportsScreenUnlock() || m_screenLockTimer != nullptr) {
    return;
  }
  m_unlockAlive = std::make_shared<std::atomic<bool>>(true);
  m_unlockLoading = false;
  m_unlockForLockScreen = false;
  m_screenLockState = -1;
  m_screenUnlockRetryAt = 0;
  m_events->addHandler(EventTypes::ClientScreenUnlockPasswordReady, getEventTarget(), [this](const auto &e) {
    handleUnlockPasswordReady(e);
  });
  m_screenLockTimer = m_events->newTimer(1.0, nullptr);
  m_events->addHandler(EventTypes::Timer, m_screenLockTimer, [this](const auto &) { checkScreenLock(); });
  checkScreenLock();
}

void Client::cleanupScreenLock()
{
  if (m_unlockAlive) {
    m_unlockAlive->store(false);
  }
  ++m_unlockAsyncSeq;
  m_unlockLoading = false;
  m_unlockForLockScreen = false;
  m_events->removeHandler(EventTypes::ClientScreenUnlockPasswordReady, getEventTarget());
  stopUnlockTyping();
  if (m_screenLockTimer != nullptr) {
    m_events->removeHandler(EventTypes::Timer, m_screenLockTimer);
    m_events->deleteTimer(m_screenLockTimer);
    m_screenLockTimer = nullptr;
  }
  m_screenUnlockToken.clear();
  m_screenLockState = -1;
}

void Client::checkScreenLock()
{
  auto *proxy = dynamic_cast<ServerProxy1_10 *>(m_server);
  if (proxy == nullptr || m_unlockTypeTimer != nullptr || m_unlockLoading) {
    return;
  }

  using namespace deskflow::screenunlock;
  const bool canOfferToken =
      m_useSecureNetwork && Arch::time() >= m_screenUnlockRetryAt && m_computer->hasScreenUnlockPassword();
  int state = Unlocked;
  if (m_computer->isScreenLocked()) {
    // only over TLS, and once the user stored the password here
    state = canOfferToken ? Unlockable : Locked;
  } else if (canOfferToken && m_computer->isSecureInputActive()) {
    state = PasswordPrompt;
  }
  if (state == m_screenLockState) {
    return;
  }

  m_screenLockState = state;
  const bool needsToken = (state == Unlockable || state == PasswordPrompt);
  m_screenUnlockToken = needsToken ? newScreenUnlockToken() : std::string();
  LOG_INFO(
      "screen unlock: state=%s",
      state == Unlocked         ? "unlocked"
      : state == Unlockable     ? "locked, unlockable"
      : state == Locked         ? "locked"
                                : "password prompt (Secure Input)"
  );
  proxy->sendScreenLockState(static_cast<uint8_t>(state), m_screenUnlockToken);
}

void Client::unlockScreen(const std::string &token)
{
  using namespace deskflow::screenunlock;
  const bool validState = (m_screenLockState == Unlockable || m_screenLockState == PasswordPrompt);
  if (token.empty() || token != m_screenUnlockToken || !validState) {
    LOG_WARN("screen unlock: ignored an unlock request with a stale token");
    return;
  }
  const bool forLockScreen = (m_screenLockState == Unlockable);
  // a token is used once; offer a new one a little later
  m_screenUnlockToken.clear();
  m_screenLockState = -1;
  m_screenUnlockRetryAt = Arch::time() + 5.0;

  if (m_unlockLoading) {
    LOG_DEBUG("screen unlock: password load already in progress");
    return;
  }

  if (forLockScreen && !m_computer->isScreenLocked()) {
    LOG_INFO("screen unlock: already unlocked");
    return;
  }

  // Load the Keychain password off the event loop thread so any macOS Keychain
  // ACL prompt can never stall heartbeats or mouse/keyboard input.
  // Keep m_unlockLoading set until this thread finishes so checkScreenLock()
  // does not call SecItemCopyMatching on the main thread (which would block on
  // Security.framework's process-wide Keychain lock while the prompt is open).
  m_unlockLoading = true;
  const uint32_t seq = ++m_unlockAsyncSeq;
  auto alive = m_unlockAlive;
  auto *computer = m_computer;
  auto *events = m_events;
  void *target = getEventTarget();
  std::thread([alive, computer, events, target, seq, forLockScreen]() {
    std::string password;
    const bool ok = computer->loadScreenUnlockPassword(password);
    if (!alive->load()) {
      std::fill(password.begin(), password.end(), '\0');
      return;
    }
    if (!ok) {
      std::fill(password.begin(), password.end(), '\0');
      password.clear();
    }
    events->addEvent(Event(
        EventTypes::ClientScreenUnlockPasswordReady, target,
        new UnlockPasswordData(seq, forLockScreen, ok, std::move(password))
    ));
  }).detach();
}

void Client::handleUnlockPasswordReady(const Event &event)
{
  const auto *data = dynamic_cast<const UnlockPasswordData *>(event.getDataObject());
  if (data == nullptr || data->m_seq != m_unlockAsyncSeq) {
    return;
  }
  m_unlockLoading = false;
  m_screenUnlockRetryAt = Arch::time() + 5.0;
  if (!data->m_ok) {
    return;
  }
  if (data->m_forLockScreen && !m_computer->isScreenLocked()) {
    LOG_INFO("screen unlock: already unlocked");
    return;
  }
  stopUnlockTyping();
  m_unlockForLockScreen = data->m_forLockScreen;
  for (const auto c : QString::fromStdString(data->m_password).toUcs4()) {
    m_unlockKeys.push_back(static_cast<KeyID>(c));
  }
  m_unlockKeys.push_back(kKeyReturn);
  m_unlockKeyIndex = 0;

  if (data->m_forLockScreen) {
    LOG_INFO("screen unlock: Touch ID confirmed on the server, unlocking");
    m_computer->wakeDisplay();
    m_unlockTypeFrom = Arch::time() + kUnlockWakeDelay;
  } else {
    LOG_INFO("screen unlock: Touch ID confirmed on the server, typing password");
    m_unlockTypeFrom = Arch::time() + kPasswordPromptDelay;
  }
  m_unlockTypeTimer = m_events->newTimer(kUnlockKeyInterval, nullptr);
  m_events->addHandler(EventTypes::Timer, m_unlockTypeTimer, [this](const auto &) { typeUnlockKey(); });
}

void Client::typeUnlockKey()
{
  if (Arch::time() < m_unlockTypeFrom) {
    // the lock screen is not showing its password field yet
    return;
  }
  if (m_unlockKeyIndex == 0 && !m_unlockForLockScreen && !m_computer->isSecureInputActive()) {
    // the password prompt was dismissed (e.g. while answering a Keychain ACL dialog)
    LOG_INFO("screen unlock: password prompt is no longer active, skipping password typing");
    stopUnlockTyping();
    return;
  }
  if (m_unlockKeyIndex >= m_unlockKeys.size()) {
    stopUnlockTyping();
    LOG_DEBUG("screen unlock: password typed");
    return;
  }
  const KeyID id = m_unlockKeys[m_unlockKeyIndex];
  m_unlockKeys[m_unlockKeyIndex] = 0;
  ++m_unlockKeyIndex;
  // the key path logs key ids at debug levels: none of the password's
  const auto level = CLOG->getFilter();
  if (level > LogLevel::Level::Info) {
    CLOG->setFilter(LogLevel::Level::Info);
  }
  m_computer->keyDown(id, 0, kUnlockKeyButton, "");
  m_computer->keyUp(id, 0, kUnlockKeyButton);
  if (level > LogLevel::Level::Info) {
    CLOG->setFilter(level);
  }
}

void Client::stopUnlockTyping()
{
  if (m_unlockTypeTimer != nullptr) {
    m_events->removeHandler(EventTypes::Timer, m_unlockTypeTimer);
    m_events->deleteTimer(m_unlockTypeTimer);
    m_unlockTypeTimer = nullptr;
  }
  std::fill(m_unlockKeys.begin(), m_unlockKeys.end(), 0);
  m_unlockKeys.clear();
  m_unlockKeyIndex = 0;
}
