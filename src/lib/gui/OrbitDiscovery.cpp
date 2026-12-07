/*
 * Orbit -- keyboard, mouse and trackpad sharing between Macs
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "OrbitDiscovery.h"

#include <QHash>
#include <QHostAddress>
#include <QSet>

#include <QDebug>
#include <QElapsedTimer>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <mutex>

#include <arpa/inet.h>
#include <dns_sd.h>
#include <netinet/in.h>
#ifdef Q_OS_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <net/if.h>
#endif

namespace orbit::discovery {

namespace {

#ifdef Q_OS_MACOS
constexpr DNSServiceFlags kDiscoveryFlags = kDNSServiceFlagsIncludeAWDL;
constexpr qint64 kThunderboltCacheTtlMs = 5000;

struct ThunderboltCache
{
  std::mutex mutex;
  QString interfaceName;
  QElapsedTimer timer;
};

ThunderboltCache &thunderboltCache()
{
  static ThunderboltCache cache;
  return cache;
}

bool isThunderboltBsdMember(const QByteArray &bsdName)
{
  if (bsdName.isEmpty())
    return false;
  CFMutableDictionaryRef matching = IOBSDNameMatching(kIOMainPortDefault, 0, bsdName.constData());
  if (!matching)
    return false;
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
  if (service == IO_OBJECT_NULL)
    return false;
  io_registry_entry_t parent = IO_OBJECT_NULL;
  bool isTb = false;
  if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) == KERN_SUCCESS && parent != IO_OBJECT_NULL) {
    isTb = IOObjectConformsTo(parent, "AppleThunderboltIPPort") || IOObjectConformsTo(parent, "IOThunderboltIPPort");
    IOObjectRelease(parent);
  }
  IOObjectRelease(service);
  return isTb;
}

QString queryThunderboltBridgeInterface()
{
  QString result = QStringLiteral("bridge0");
  if (const auto prefs = SCPreferencesCreate(nullptr, CFSTR("Orbit"), nullptr)) {
    if (const auto services = SCNetworkServiceCopyAll(prefs)) {
      const CFIndex count = CFArrayGetCount(services);
      for (CFIndex i = 0; i < count; ++i) {
        const auto service = static_cast<SCNetworkServiceRef>(CFArrayGetValueAtIndex(services, i));
        const auto iface = SCNetworkServiceGetInterface(service);
        if (!iface)
          continue;
        const auto bsdName = SCNetworkInterfaceGetBSDName(iface);
        if (!bsdName)
          continue;
        const auto bsd = QString::fromCFString(bsdName);
        if (!bsd.startsWith(QStringLiteral("bridge")))
          continue;

        // Locale-independent check: inspect bridge member interfaces from
        // /VirtualNetworkInterfaces/Bridge/<bsd> via IOKit for Thunderbolt IP ports.
        bool matched = false;
        const auto bridgePath = QStringLiteral("/VirtualNetworkInterfaces/Bridge/") + bsd;
        if (const auto pathCf = bridgePath.toCFString()) {
          if (const auto bridgeDict = SCPreferencesPathGetValue(prefs, pathCf)) {
            if (const auto rawMembers = CFDictionaryGetValue(bridgeDict, CFSTR("Interfaces"));
                rawMembers && CFGetTypeID(rawMembers) == CFArrayGetTypeID()) {
              const auto members = static_cast<CFArrayRef>(rawMembers);
              const CFIndex memberCount = CFArrayGetCount(members);
              for (CFIndex m = 0; m < memberCount; ++m) {
                const auto entry = CFArrayGetValueAtIndex(members, m);
                if (entry && CFGetTypeID(entry) == CFStringGetTypeID()) {
                  if (isThunderboltBsdMember(QString::fromCFString(static_cast<CFStringRef>(entry)).toUtf8())) {
                    matched = true;
                    break;
                  }
                }
              }
            }
          }
          CFRelease(pathCf);
        }

        if (!matched) {
          const auto serviceName = SCNetworkServiceGetName(service);
          const auto displayName = SCNetworkInterfaceGetLocalizedDisplayName(iface);
          const auto name = serviceName ? QString::fromCFString(serviceName)
                                        : (displayName ? QString::fromCFString(displayName) : QString{});
          matched = name.contains(QStringLiteral("Thunderbolt"), Qt::CaseInsensitive);
        }

        if (matched) {
          result = bsd;
          break;
        }
      }
      CFRelease(services);
    }
    CFRelease(prefs);
  }
  return result;
}

bool isAwdlInterface(quint32 index)
{
  char name[IF_NAMESIZE]{};
  return if_indextoname(index, name) && QByteArray(name).startsWith("awdl");
}

bool isThunderboltBridgeIndex(quint32 index)
{
  char name[IF_NAMESIZE]{};
  return if_indextoname(index, name) && isThunderboltBridgeInterface(QString::fromLatin1(name));
}
#else
constexpr DNSServiceFlags kDiscoveryFlags = 0;
#endif

constexpr quint16 kDefaultPort = 24800;
//! TXT record key: the port the computer takes commands on
constexpr auto kControlPortKey = "control";
//! TXT record key: short SHA-256 certificate fingerprint (16 hex chars)
constexpr auto kFingerprintKey = "fp";

QString withoutTrailingDot(const char *name)
{
  auto text = QString::fromUtf8(name);
  if (text.endsWith(QLatin1Char('.')))
    text.chop(1);
  return text;
}

QString hostPart(const QString &address)
{
  if (address.startsWith(QLatin1Char('[')))
    return address.section(QLatin1Char(']'), 0, 0).mid(1);
  // Strip the port from host names and IPv4 addresses.
  if (address.count(QLatin1Char(':')) == 1)
    return address.section(QLatin1Char(':'), 0, 0);
  return address;
}

} // namespace

QString thunderboltBridgeInterface()
{
#ifdef Q_OS_MACOS
  auto &cache = thunderboltCache();
  std::scoped_lock lock(cache.mutex);
  if (cache.interfaceName.isEmpty() || !cache.timer.isValid() || cache.timer.hasExpired(kThunderboltCacheTtlMs)) {
    cache.interfaceName = queryThunderboltBridgeInterface();
    cache.timer.start();
  }
  return cache.interfaceName;
#else
  return QStringLiteral("bridge0");
#endif
}

bool isThunderboltBridgeInterface(const QString &interfaceName)
{
  return !interfaceName.isEmpty() && interfaceName == thunderboltBridgeInterface();
}

void invalidateThunderboltBridgeCache()
{
#ifdef Q_OS_MACOS
  auto &cache = thunderboltCache();
  std::scoped_lock lock(cache.mutex);
  cache.interfaceName.clear();
  cache.timer.invalidate();
#endif
}

//
// Server
//

QString Server::address() const
{
  if (port == 0 || port == kDefaultPort)
    return host;
  return QStringLiteral("%1:%2").arg(host).arg(port);
}

QString Server::endpoint(const QString &ip) const
{
  if (port == 0 || port == kDefaultPort)
    return ip;
  if (ip.contains(QLatin1Char(':')))
    return QStringLiteral("[%1]:%2").arg(ip).arg(port);
  return QStringLiteral("%1:%2").arg(ip).arg(port);
}

bool Server::matches(const QString &address) const
{
  const auto wanted = hostPart(address.trimmed());
  if (wanted.isEmpty())
    return false;
  if (wanted.compare(host, Qt::CaseInsensitive) == 0)
    return true;
  if (wanted.compare(name, Qt::CaseInsensitive) == 0 ||
      wanted.compare(name + QStringLiteral(".local"), Qt::CaseInsensitive) == 0)
    return true;
  return addresses.contains(wanted);
}

bool Server::matchesFingerprint(const QByteArray &sha256) const
{
  if (fingerprint.isEmpty() || sha256.size() < 8)
    return false;
  return fingerprint.compare(QString::fromLatin1(sha256.left(8).toHex()), Qt::CaseInsensitive) == 0;
}

//
// Handle: one DNS-SD operation, driven by the Qt event loop
//

class Handle
{
public:
  explicit Handle(DNSServiceRef ref, std::function<void()> onError = {}) : m_ref(ref)
  {
    m_notifier = new QSocketNotifier(DNSServiceRefSockFD(ref), QSocketNotifier::Read);
    QObject::connect(m_notifier, &QSocketNotifier::activated, m_notifier, [notifier = m_notifier, ref, onError = std::move(onError)] {
      if (const auto error = DNSServiceProcessResult(ref); error != kDNSServiceErr_NoError) {
        qWarning() << "bonjour: processing a result failed, error" << error;
        notifier->setEnabled(false);
        if (onError)
          onError();
      }
    });
  }

  ~Handle()
  {
    m_notifier->setEnabled(false);
    m_notifier->deleteLater();
    DNSServiceRefDeallocate(m_ref);
  }

  Handle(const Handle &) = delete;
  Handle &operator=(const Handle &) = delete;

private:
  DNSServiceRef m_ref;
  QSocketNotifier *m_notifier;
};

//
// Advertiser
//

namespace {

void DNSSD_API onRegistered(
    DNSServiceRef, DNSServiceFlags, DNSServiceErrorType error, const char *name, const char *, const char *, void *
)
{
  if (error != kDNSServiceErr_NoError) {
    qWarning() << "bonjour: advertising failed, error" << error;
    return;
  }
  qInfo().noquote() << "bonjour: advertising this server as" << QString::fromUtf8(name);
}

} // namespace

Advertiser::Advertiser(QObject *parent) : QObject(parent)
{
}

Advertiser::~Advertiser() = default;

void Advertiser::start(const QString &name, quint16 port, quint16 controlPort, const QString &fingerprint)
{
  stop();
  TXTRecordRef txt;
  TXTRecordCreate(&txt, 0, nullptr);
  if (controlPort != 0) {
    const auto value = QByteArray::number(controlPort);
    TXTRecordSetValue(&txt, kControlPortKey, static_cast<uint8_t>(value.size()), value.constData());
  }
  if (!fingerprint.isEmpty()) {
    const auto value = fingerprint.toLatin1();
    TXTRecordSetValue(&txt, kFingerprintKey, static_cast<uint8_t>(value.size()), value.constData());
  }
  DNSServiceRef ref = nullptr;
  const auto utf8 = name.toUtf8();
  const auto error = DNSServiceRegister(
      &ref, kDiscoveryFlags, kDNSServiceInterfaceIndexAny, utf8.constData(), kServiceType, nullptr, nullptr, htons(port),
      TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt), onRegistered, nullptr
  );
  TXTRecordDeallocate(&txt);
  if (error != kDNSServiceErr_NoError) {
    qWarning() << "bonjour: could not advertise this server, error" << error;
    return;
  }
  m_handle = std::make_unique<Handle>(ref);
}

void Advertiser::stop()
{
  m_handle.reset();
}

//
// Browser
//

struct Browser::Entry
{
  struct Context
  {
    Browser *browser = nullptr;
    QString name;
    quint32 interfaceIndex = 0;
  };

  Context context;
  Server server;
  QHash<QString, QSet<quint32>> addressInterfaces;
  bool resolved = false;
  std::unique_ptr<Handle> resolve;
  std::unique_ptr<Handle> addressQuery;
};

struct BrowserCallbacks
{
  static void DNSSD_API browsedBase(
      DNSServiceRef, DNSServiceFlags flags, uint32_t interfaceIndex, DNSServiceErrorType error, const char *name,
      const char *type, const char *domain, void *context
  )
  {
    auto *browser = static_cast<Browser *>(context);
    if (error != kDNSServiceErr_NoError) {
      qWarning() << "bonjour: browsing failed, error" << error;
      return;
    }
#ifdef Q_OS_MACOS
    if (isAwdlInterface(interfaceIndex))
      return;
#endif
    if (flags & kDNSServiceFlagsAdd)
      browser->serviceFound(QString::fromUtf8(name), interfaceIndex, QString::fromUtf8(type), QString::fromUtf8(domain));
    else
      browser->serviceLost(QString::fromUtf8(name), interfaceIndex);
  }

#ifdef Q_OS_MACOS
  static void DNSSD_API browsedAwdl(
      DNSServiceRef, DNSServiceFlags flags, uint32_t interfaceIndex, DNSServiceErrorType error, const char *name,
      const char *type, const char *domain, void *context
  )
  {
    auto *browser = static_cast<Browser *>(context);
    if (error != kDNSServiceErr_NoError) {
      qWarning() << "bonjour: AWDL browsing failed, error" << error;
      return;
    }
    if (!isAwdlInterface(interfaceIndex))
      return;
    if (flags & kDNSServiceFlagsAdd)
      browser->serviceFound(QString::fromUtf8(name), interfaceIndex, QString::fromUtf8(type), QString::fromUtf8(domain));
    else
      browser->serviceLost(QString::fromUtf8(name), interfaceIndex);
  }
#endif

  static void DNSSD_API resolved(
      DNSServiceRef, DNSServiceFlags, uint32_t, DNSServiceErrorType error, const char *,
      const char *host, uint16_t port, uint16_t txtLength, const unsigned char *txt, void *context
  )
  {
    auto *ctx = static_cast<Browser::Entry::Context *>(context);
    if (error != kDNSServiceErr_NoError) {
      qWarning().noquote() << "bonjour: could not resolve" << ctx->name << "error" << error;
      return;
    }
    quint16 controlPort = 0;
    uint8_t valueLength = 0;
    if (const auto *value = static_cast<const char *>(TXTRecordGetValuePtr(txtLength, txt, kControlPortKey, &valueLength));
        value != nullptr) {
      bool ok = false;
      const auto parsed = QByteArray(value, valueLength).toUShort(&ok);
      if (ok)
        controlPort = parsed;
    }
    QString fingerprint;
    if (const auto *value = static_cast<const char *>(TXTRecordGetValuePtr(txtLength, txt, kFingerprintKey, &valueLength));
        value != nullptr && valueLength > 0) {
      fingerprint = QString::fromLatin1(value, valueLength).toLower();
    }
    ctx->browser->resolved(ctx->name, withoutTrailingDot(host), ntohs(port), controlPort, fingerprint, ctx->interfaceIndex);
  }

  static void DNSSD_API addressed(
      DNSServiceRef, DNSServiceFlags flags, uint32_t interfaceIndex, DNSServiceErrorType error, const char *,
      const struct sockaddr *address, uint32_t, void *context
  )
  {
    auto *ctx = static_cast<Browser::Entry::Context *>(context);
    if (error != kDNSServiceErr_NoError || address == nullptr)
      return;
    QHostAddress ip;
    if (address->sa_family == AF_INET) {
      ip.setAddress(address);
#ifdef Q_OS_MACOS
    } else if (address->sa_family == AF_INET6) {
      const auto *ipv6 = reinterpret_cast<const sockaddr_in6 *>(address);
      const auto scope = ipv6->sin6_scope_id ? ipv6->sin6_scope_id : interfaceIndex;
      if (!isAwdlInterface(scope) && !isThunderboltBridgeIndex(scope))
        return;
      ip.setAddress(address);
      if (!ip.isLinkLocal())
        return;
      ip.setScopeId(QString::number(scope));
#endif
    }
    if (!ip.isNull())
      ctx->browser->addressChanged(
          ctx->name, ctx->interfaceIndex, interfaceIndex, ip.toString(), flags & kDNSServiceFlagsAdd
      );
  }
};

Browser::Browser(QObject *parent) : QObject(parent)
{
  m_reconnectTimer = new QTimer(this);
  m_reconnectTimer->setSingleShot(true);
  connect(m_reconnectTimer, &QTimer::timeout, this, [this] {
    if (!m_browse)
      return;
    stop();
    start();
  });
}

Browser::~Browser()
{
  // Avoid emitting serversChanged() while the parent MainWindow may already be tearing down its UI.
  if (m_reconnectTimer)
    m_reconnectTimer->stop();
  m_awdlBrowse.reset();
  m_browse.reset();
  m_entries.clear();
}

void Browser::start()
{
  if (m_browse)
    return;
  DNSServiceRef ref = nullptr;
  const auto error = DNSServiceBrowse(
      &ref, 0, kDNSServiceInterfaceIndexAny, kServiceType, nullptr, BrowserCallbacks::browsedBase, this
  );
  if (error != kDNSServiceErr_NoError) {
    qWarning() << "bonjour: could not browse for servers, error" << error;
    return;
  }
  m_browse = std::make_unique<Handle>(ref, [this] { scheduleReconnect(); });
  if (m_awdlEnabled)
    startAwdlBrowse();
}

void Browser::stop()
{
  if (m_reconnectTimer)
    m_reconnectTimer->stop();
  m_awdlBrowse.reset();
  m_browse.reset();
  if (!m_entries.empty()) {
    m_entries.clear();
    Q_EMIT serversChanged();
  }
}

void Browser::scheduleReconnect()
{
  if (!m_browse || !m_reconnectTimer || m_reconnectTimer->isActive())
    return;
  qWarning("bonjour: scheduling browser restart after mDNS error");
  m_reconnectTimer->start(1000);
}

void Browser::setAwdlEnabled(bool enabled)
{
  if (m_awdlEnabled == enabled)
    return;
  m_awdlEnabled = enabled;
  if (!m_browse)
    return;
  if (m_awdlEnabled)
    startAwdlBrowse();
  else
    stopAwdlBrowse();
}

void Browser::startAwdlBrowse()
{
#ifdef Q_OS_MACOS
  if (m_awdlBrowse || !m_browse)
    return;
  DNSServiceRef ref = nullptr;
  const auto error = DNSServiceBrowse(
      &ref, kDiscoveryFlags, kDNSServiceInterfaceIndexAny, kServiceType, nullptr, BrowserCallbacks::browsedAwdl, this
  );
  if (error != kDNSServiceErr_NoError) {
    qWarning() << "bonjour: could not browse AWDL servers, error" << error;
    return;
  }
  m_awdlBrowse = std::make_unique<Handle>(ref, [this] { scheduleReconnect(); });
  qInfo("bonjour: enabled on-demand AWDL browsing");
#endif
}

void Browser::stopAwdlBrowse()
{
#ifdef Q_OS_MACOS
  const bool wasActive = m_awdlBrowse != nullptr;
  m_awdlBrowse.reset();
  bool changed = false;
  for (auto it = m_entries.begin(); it != m_entries.end();) {
    if (isAwdlInterface(it->first.second)) {
      changed |= it->second->resolved;
      it = m_entries.erase(it);
      continue;
    }
    auto &entry = *it->second;
    for (auto addrIt = entry.addressInterfaces.begin(); addrIt != entry.addressInterfaces.end();) {
      QHostAddress addr(addrIt.key());
      bool numeric = false;
      const auto scopeIdx = addr.scopeId().toUInt(&numeric);
      if (addr.isLinkLocal() && numeric && isAwdlInterface(scopeIdx)) {
        entry.server.addresses.removeAll(addrIt.key());
        addrIt = entry.addressInterfaces.erase(addrIt);
        changed = true;
      } else {
        ++addrIt;
      }
    }
    ++it;
  }
  if (wasActive)
    qInfo("bonjour: disabled on-demand AWDL browsing");
  if (changed)
    Q_EMIT serversChanged();
#endif
}

QList<Server> Browser::servers() const
{
  QList<Server> list;
  for (const auto &[key, entry] : m_entries) {
    if (!entry->resolved)
      continue;
    const auto &server = entry->server;
    auto existing = std::find_if(list.begin(), list.end(), [&](const Server &candidate) {
      return candidate.name == server.name && candidate.host == server.host && candidate.port == server.port;
    });
    if (existing == list.end()) {
      list.append(server);
    } else {
      if (existing->fingerprint.isEmpty() && !server.fingerprint.isEmpty())
        existing->fingerprint = server.fingerprint;
      for (const auto &address : server.addresses) {
        if (!existing->addresses.contains(address))
          existing->addresses.append(address);
      }
    }
  }
  std::sort(list.begin(), list.end(), [](const Server &a, const Server &b) {
    return a.name.localeAwareCompare(b.name) < 0;
  });
  return list;
}

void Browser::serviceFound(const QString &name, quint32 interfaceIndex, const QString &type, const QString &domain)
{
  auto &entry = m_entries[{name, interfaceIndex}];
  if (!entry) {
    entry = std::make_unique<Entry>();
    entry->context = {this, name, interfaceIndex};
    entry->server.name = name;
  }
  if (entry->resolve)
    return;

  DNSServiceRef ref = nullptr;
#ifdef Q_OS_MACOS
  const DNSServiceFlags resolveFlags = isAwdlInterface(interfaceIndex) ? kDiscoveryFlags : 0;
#else
  constexpr DNSServiceFlags resolveFlags = 0;
#endif
  const auto error = DNSServiceResolve(
      &ref, resolveFlags, interfaceIndex, name.toUtf8().constData(), type.toUtf8().constData(), domain.toUtf8().constData(),
      BrowserCallbacks::resolved, &entry->context
  );
  if (error != kDNSServiceErr_NoError) {
    qWarning().noquote() << "bonjour: could not resolve" << name << "error" << error;
    return;
  }
  entry->resolve = std::make_unique<Handle>(ref);
}

void Browser::serviceLost(const QString &name, quint32 interfaceIndex)
{
  const auto it = m_entries.find({name, interfaceIndex});
  if (it == m_entries.end())
    return;
  const bool wasListed = it->second->resolved;
  m_entries.erase(it);
  if (wasListed)
    Q_EMIT serversChanged();
}

void Browser::resolved(
    const QString &name, const QString &host, quint16 port, quint16 controlPort, const QString &fingerprint,
    quint32 interfaceIndex
)
{
  const auto it = m_entries.find({name, interfaceIndex});
  if (it == m_entries.end())
    return;
  auto &entry = *it->second;
  const bool hostChanged = (entry.server.host != host);
  entry.server.host = host;
  entry.server.port = port;
  entry.server.controlPort = controlPort;
  if (!fingerprint.isEmpty())
    entry.server.fingerprint = fingerprint;
  entry.resolved = true;

  // the resolve is done; release it once its callback has returned
  QTimer::singleShot(0, this, [this, name, interfaceIndex] {
    if (const auto found = m_entries.find({name, interfaceIndex}); found != m_entries.end())
      found->second->resolve.reset();
  });

  if (hostChanged || !entry.addressQuery) {
    if (hostChanged) {
      entry.addressInterfaces.clear();
      entry.server.addresses.clear();
    }
    // Resolve routes on this interface (including scoped IPv6 on AWDL and Thunderbolt Bridge).
#ifdef Q_OS_MACOS
    constexpr auto protocols = kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6;
    const DNSServiceFlags addrFlags = isAwdlInterface(interfaceIndex) ? kDiscoveryFlags : 0;
    const uint32_t addrInterface = isAwdlInterface(interfaceIndex) ? interfaceIndex : kDNSServiceInterfaceIndexAny;
#else
    constexpr auto protocols = kDNSServiceProtocol_IPv4;
    constexpr DNSServiceFlags addrFlags = 0;
    constexpr uint32_t addrInterface = kDNSServiceInterfaceIndexAny;
#endif
    DNSServiceRef ref = nullptr;
    if (DNSServiceGetAddrInfo(
            &ref, addrFlags, addrInterface, protocols, host.toUtf8().constData(),
            BrowserCallbacks::addressed, &entry.context
        ) == kDNSServiceErr_NoError) {
      entry.addressQuery = std::make_unique<Handle>(ref);
    }
  }

  Q_EMIT serversChanged();
}

void Browser::addressChanged(
    const QString &name, quint32 serviceInterface, quint32 addressInterface, const QString &address, bool added
)
{
  const auto it = m_entries.find({name, serviceInterface});
  if (it == m_entries.end())
    return;

  auto &entry = *it->second;
  if (added) {
    auto &interfaces = entry.addressInterfaces[address];
    const bool first = interfaces.isEmpty();
    interfaces.insert(addressInterface);
    if (!first)
      return;
    entry.server.addresses.append(address);
  } else {
    const auto interfaces = entry.addressInterfaces.find(address);
    if (interfaces == entry.addressInterfaces.end() || !interfaces->remove(addressInterface) || !interfaces->isEmpty())
      return;
    entry.addressInterfaces.erase(interfaces);
    entry.server.addresses.removeAll(address);
  }
  Q_EMIT serversChanged();
}

} // namespace orbit::discovery
