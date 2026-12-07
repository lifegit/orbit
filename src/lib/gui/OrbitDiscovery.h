/*
 * Orbit -- keyboard, mouse and trackpad sharing between Macs
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <map>
#include <memory>

class QTimer;

//! Finding Orbit servers on the local network with Bonjour (DNS-SD)
/*!
A computer running Orbit as server advertises an "_orbit._tcp" service named
after the computer. Clients browse for it, so they can list the servers on
the network instead of asking for an address.
*/
namespace orbit::discovery {

inline constexpr auto kServiceType = "_orbit._tcp";

//! Returns the macOS Thunderbolt Bridge interface name (e.g. "bridge0"),
//! resolved dynamically with a short cache and falling back to "bridge0".
QString thunderboltBridgeInterface();

//! Returns true if @p interfaceName is the Thunderbolt Bridge interface.
bool isThunderboltBridgeInterface(const QString &interfaceName);

//! Clears the cached Thunderbolt Bridge interface name so the next lookup refreshes it.
void invalidateThunderboltBridgeCache();

//! An Orbit server found on the network
struct Server
{
  QString name;          //!< computer name (the Bonjour service name)
  QString host;          //!< host name, e.g. my-mac.local
  quint16 port = 0;      //!< server port
  QStringList addresses; //!< IPv4 and scoped IPv6 addresses of the host
  quint16 controlPort = 0; //!< where it takes commands from other Orbits, 0 if it doesn't
  QString fingerprint;     //!< first 8 bytes of the server's SHA-256 cert fingerprint (16 hex chars), if advertised

  //! What a client connects to: the host, with the port if not the default
  QString address() const;
  QString endpoint(const QString &ip) const;

  //! True if @p address (a host name or IP, optionally with :port) is this server
  bool matches(const QString &address) const;

  //! True if @p sha256 matches the advertised short certificate fingerprint
  bool matchesFingerprint(const QByteArray &sha256) const;
};

class Handle;

//! Advertises this computer as an Orbit server while active
class Advertiser : public QObject
{
  Q_OBJECT

public:
  explicit Advertiser(QObject *parent = nullptr);
  ~Advertiser() override;

  //! @p controlPort: where this computer takes commands (see OrbitRemoteControl.h), 0 for none
  //! @p fingerprint: optional short hex fingerprint (first 8 bytes of SHA-256 cert digest)
  void start(const QString &name, quint16 port, quint16 controlPort = 0, const QString &fingerprint = {});
  void stop();
  bool isActive() const
  {
    return m_handle != nullptr;
  }

private:
  std::unique_ptr<Handle> m_handle;
};

//! Keeps a list of the Orbit servers on the network while active
class Browser : public QObject
{
  Q_OBJECT

public:
  explicit Browser(QObject *parent = nullptr);
  ~Browser() override;

  void start();
  void stop();
  void setAwdlEnabled(bool enabled);
  bool isAwdlEnabled() const
  {
    return m_awdlEnabled;
  }
  bool isActive() const
  {
    return m_browse != nullptr;
  }

  //! Resolved servers, sorted by name
  QList<Server> servers() const;

Q_SIGNALS:
  void serversChanged();

private:
  struct Entry;

  void serviceFound(const QString &name, quint32 interfaceIndex, const QString &type, const QString &domain);
  void serviceLost(const QString &name, quint32 interfaceIndex);
  void resolved(
      const QString &name, const QString &host, quint16 port, quint16 controlPort, const QString &fingerprint,
      quint32 interfaceIndex
  );
  void addressChanged(
      const QString &name, quint32 serviceInterface, quint32 addressInterface, const QString &address, bool added
  );

  void startAwdlBrowse();
  void stopAwdlBrowse();
  void scheduleReconnect();

  std::unique_ptr<Handle> m_browse;
  std::unique_ptr<Handle> m_awdlBrowse;
  QTimer *m_reconnectTimer = nullptr;
  bool m_awdlEnabled = true;
  std::map<std::pair<QString, quint32>, std::unique_ptr<Entry>> m_entries;

  friend struct BrowserCallbacks;
};

} // namespace orbit::discovery
