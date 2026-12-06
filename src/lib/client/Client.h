/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 - 2026 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2012 - 2016, 2026 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2002 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/IClient.h"

#include "base/Event.h"
#include "base/EventTypes.h"
#include "common/Enums.h"
#include "deskflow/FileDrag.h"
#include "deskflow/FileDragReceiver.h"
#include "deskflow/IClipboard.h"
#include "net/NetworkAddress.h"

#include <array>
#include <climits>
#include <QElapsedTimer>
#include <atomic>
#include <memory>
#include <string>

class Event;
class EventQueueTimer;
namespace deskflow {
class Computer;
}
class ServerProxy;
class IDataSocket;
class ISocketFactory;
namespace deskflow {
class IStream;
}
class IEventQueue;
class Thread;
class TCPSocket;
class PacketStreamFilter;

//! Deskflow client
/*!
This class implements the top-level client algorithms for deskflow.
*/
class Client : public IClient
{
public:
  struct RouteHandoffRequest : EventData
  {
    explicit RouteHandoffRequest(std::string address) : endpoint(std::move(address)) {}
    std::string endpoint;
  };
  struct DataRoutesUpdate : EventData
  {
    explicit DataRoutesUpdate(std::vector<std::string> list) : endpoints(std::move(list)) {}
    std::vector<std::string> endpoints;
  };
  void beginRouteHandoff(const std::string &endpoint);
  bool finishRouteHandoff(bool committed);
  bool takeRouteAddressChange();
  struct RouteProbeRequest : EventData
  {
    explicit RouteProbeRequest(quint64 id) : id(id) {}
    quint64 id;
  };
  void receiveRoutePong(uint32_t sequence);

  class DisconnectRequest : public EventData
  {
  public:
    enum class Kind
    {
      Disconnect,
      Refuse
    };

    DisconnectRequest(Kind kind, const char *message);
    DisconnectRequest(deskflow::core::ConnectionRefusal reason, const char *message);

    Kind kind() const
    {
      return m_kind;
    }

    deskflow::core::ConnectionRefusal refusalReason() const
    {
      return m_refusalReason;
    }

    const char *message() const
    {
      return m_message.empty() ? nullptr : m_message.c_str();
    }

  private:
    Kind m_kind = Kind::Disconnect;
    deskflow::core::ConnectionRefusal m_refusalReason = deskflow::core::ConnectionRefusal::ProtocolError;
    std::string m_message;
  };

  class FailInfo
  {
  public:
    explicit FailInfo(const char *what) : m_what(what)
    {
      // do nothing
    }
    bool m_retry = false;
    QString m_what;
  };

public:
  /*!
  This client will attempt to connect to the server using \p name
  as its name and \p address as the server's address and \p factory
  to create the socket.  \p computer is    the local computer.
  */
  Client(
      IEventQueue *events, const std::string &name, const NetworkAddress &address, ISocketFactory *socketFactory,
      deskflow::Computer *computer
  );
  Client(Client const &) = delete;
  Client(Client &&) = delete;
  ~Client() override;

  Client &operator=(Client const &) = delete;
  Client &operator=(Client &&) = delete;

  //! @name manipulators
  //@{

  //! Connect to server
  /*!
  Starts an attempt to connect to the server.  This is ignored if
  the client is trying to connect or is already connected.
  */
  void connect(size_t addressIndex = 0);
  void setServerAddress(const NetworkAddress &address);

  //! Disconnect
  /*!
  Disconnects from the server with an optional error message.
  */
  void disconnect(const char *msg);

  //! Refuse connection
  /*!
  Disconnects from the server with an optional error message.
  Unlike disconnect this function doesn't try to use other ip addresses
  */
  void refuseConnection(deskflow::core::ConnectionRefusal reason, const char *msg);

  //! Notify of handshake complete
  /*!
  Notifies the client that the connection handshake has completed.
  */
  virtual void handshakeComplete();

  //@}
  //! @name accessors
  //@{

  //! Test if connected
  /*!
  Returns true if the client is successfully connected to the server.
  */
  bool isConnected() const;

  //! Test if connecting
  /*!
  Returns true if the client is currently attempting to connect to
  the server.
  */
  bool isConnecting() const;

  //! Get address of server
  /*!
  Returns the address of the server the client is connected (or wants
  to connect) to.
  */
  NetworkAddress getServerAddress() const;

  //! Return last resolved adresses count
  size_t getLastResolvedAddressesCount() const
  {
    return m_resolvedAddressesCount;
  }
  size_t getMaximumClipboardReceiveSizeBytes() const;
  int16_t peerProtocolMinor() const
  {
    return m_peerProtocolMinor;
  }

  //@}

  // IComputer overrides
  void *getEventTarget() const final;
  bool getClipboard(ClipboardID id, IClipboard *) const override;
  void getShape(int32_t &x, int32_t &y, int32_t &width, int32_t &height) const override;
  void getCursorPos(int32_t &x, int32_t &y) const override;

  // IClient overrides
  void enter(int32_t xAbs, int32_t yAbs, uint32_t seqNum, KeyModifierMask mask, bool forScreensaver) override;
  bool leave() override;
  void setClipboard(ClipboardID, const IClipboard *) override;
  void grabClipboard(ClipboardID) override;
  void setClipboardDirty(ClipboardID, bool) override;
  void keyDown(KeyID, KeyModifierMask, KeyButton, const std::string &) override;
  void keyRepeat(KeyID, KeyModifierMask, int32_t count, KeyButton, const std::string &lang) override;
  void keyUp(KeyID, KeyModifierMask, KeyButton) override;
  void mouseDown(ButtonID) override;
  void mouseUp(ButtonID) override;
  void mouseMove(int32_t xAbs, int32_t yAbs) override;
  void mouseRelativeMove(int32_t xRel, int32_t yRel) override;
  void mouseWheel(int32_t xDelta, int32_t yDelta) override;
  void screensaver(bool activate) override;
  void resetOptions() override;
  void setOptions(const OptionsList &options) override;
  std::string getName() const override;

  //! Replay a serialized trackpad gesture event (called by ServerProxy1_10)
  void trackpadEvent(const std::string &bytes);

  //! The server confirmed Touch ID for \p token: type the stored password
  //! into the lock screen (called by ServerProxy1_10)
  void unlockScreen(const std::string &token);

  //! @name file drag and drop (called by ServerProxy1_9)
  //@{
  void fileDragBegin(uint32_t transferId, const std::string &manifest, bool preparing = false);
  void fileDragManifest(uint32_t transferId, const std::string &manifest);
  void fileDragData(uint32_t transferId, uint32_t index, const std::string &data);
  void fileDragFileEnd(uint32_t transferId, uint32_t index);
  void fileDragCancelled(uint32_t transferId, uint8_t reason);
  //! The server asks for the files being dragged here (the cursor goes back to it).
  void fileDragHandOver();
  void fileDragReturn();
  //@}

private:
  void setupScreenLock();
  void cleanupScreenLock();
  void checkScreenLock();
  void typeUnlockKey();
  void stopUnlockTyping();
  void updateFileDragState(bool force);
  void saveRelativeRestorePosition();
  void sendClipboard(ClipboardID);
  void sendEvent(deskflow::EventTypes);
  void sendConnectionFailedEvent(const char *msg);
  void setupConnecting();
  void setupConnection();
  bool setupComputer(int16_t protocolMinor);
  void setupTimer();
  void cleanup();
  void cleanupConnecting();
  void cleanupConnection();
  void cleanupComputer();
  void cleanupTimer();
  void cleanupStream();
  void handleConnected();
  void handleConnectionFailed(const Event &event);
  void handleConnectTimeout();
  void handleOutputError();
  void handleDisconnected();
  void handleDisconnectRequested(const Event &event);
  void handleShapeChanged();
  void handleClipboardGrabbed(const Event &event);
  void handleHello();
  void handleSuspend();
  void handleResume();
  void sendClipboardThread(void *);
  void bindNetworkInterface(IDataSocket *socket) const;
  void readRouteCandidate();
  void clearRouteCandidate();
  void failRouteCandidate();

  // Dedicated background TLS data channel (protocol >= 1.16) with ordered route priority:
  // Thunderbolt -> AWDL -> LAN -> BLE
  void setDataRouteEndpoints(const std::vector<std::string> &endpoints);
  void connectNextDataChannel();
  void readDataChannel();
  void closeDataChannel();
  void failDataChannel();
  bool hasActiveFileTransfer() const;
  void updateBulkTransferActivity();

  std::unique_ptr<PacketStreamFilter> m_routeCandidate;
  NetworkAddress m_routeCandidateAddress;
  std::string m_routeCandidateEndpoint;
  EventQueueTimer *m_routeCandidateTimer = nullptr;
  int16_t m_peerProtocolMinor = 0;
  bool m_routeCandidateGreeted = false;
  bool m_routeCommitPending = false;
  bool m_routeAddressChanged = false;

  std::unique_ptr<PacketStreamFilter> m_dataChannel;
  NetworkAddress m_dataChannelAddress;
  std::string m_dataChannelEndpoint;
  EventQueueTimer *m_dataChannelTimer = nullptr;
  bool m_dataChannelGreeted = false;
  bool m_dataChannelReady = false;
  std::vector<std::string> m_dataRouteEndpoints;
  size_t m_dataRouteIndex = 0;
  bool m_bulkTransferActive = false;
  bool m_dataRouteSwitchPending = false;

  void beginActiveRouteProbe(quint64 id);
  void sendRoutePing();
  void publishRoutePeerAddress();
  std::array<qint64, 5> m_routeProbeSamples{};
  QElapsedTimer m_routeProbeTime;
  QElapsedTimer m_routePingTime;
  quint64 m_activeRouteProbeId = 0;
  uint32_t m_routePingSequence = 0;
  size_t m_routeProbeCount = 0;

private:
  std::string m_name;
  NetworkAddress m_serverAddress;
  ISocketFactory *m_socketFactory = nullptr;
  deskflow::Computer *m_computer = nullptr;
  deskflow::IStream *m_stream = nullptr;
  EventQueueTimer *m_timer = nullptr;
  ServerProxy *m_server = nullptr;
  bool m_ready = false;
  bool m_active = false;
  bool m_suspended = false;
  bool m_connectOnResume = false;
  bool m_ownClipboard[kClipboardEnd];
  bool m_sentClipboard[kClipboardEnd];
  IClipboard::Time m_timeClipboard[kClipboardEnd];
  std::string m_dataClipboard[kClipboardEnd];
  IEventQueue *m_events = nullptr;
  bool m_useSecureNetwork = false;
  bool m_enableClipboard = true;

  // incoming file drag
  // files dragged from the server to here
  std::unique_ptr<deskflow::filedrag::FileDragReceiver> m_fileDragReceiver;
  bool m_mouseUpSinceEnter = false;
  // files dragged from here to the server: reported while the left button is held
  bool m_leftButtonDown = false;
  bool m_fileDragReported = false;
  double m_fileDragCheckedAt = 0;
  std::vector<std::string> m_fileDragOutPaths;
  bool m_fileDragReturning = false;
  bool m_relativeMouseMoves = false;
  bool m_hasRelativeRestorePosition = false;
  int32_t m_relativeRestoreX = 0;
  int32_t m_relativeRestoreY = 0;
  size_t m_maximumClipboardSize = INT_MAX;
  size_t m_resolvedAddressesCount = 0;

  // screen unlock with Touch ID on the server (protocol 1.13)
  void handleUnlockPasswordReady(const Event &event);
  EventQueueTimer *m_screenLockTimer = nullptr;
  int m_screenLockState = -1; // last state sent, -1 before the first
  std::string m_screenUnlockToken;
  double m_screenUnlockRetryAt = 0; // no new token before then (after a try)
  std::shared_ptr<std::atomic<bool>> m_unlockAlive = std::make_shared<std::atomic<bool>>(true);
  uint32_t m_unlockAsyncSeq = 0;
  bool m_unlockLoading = false; // Keychain password read in flight on background thread
  bool m_unlockForLockScreen = false;
  EventQueueTimer *m_unlockTypeTimer = nullptr;
  double m_unlockTypeFrom = 0; // the display wakes first
  std::vector<KeyID> m_unlockKeys;
  size_t m_unlockKeyIndex = 0;
};
