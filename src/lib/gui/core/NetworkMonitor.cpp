/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 - 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "NetworkMonitor.h"

#include <QAbstractSocket>
#include <QList>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>

namespace deskflow::gui {

bool NetworkMonitor::isVirtualInterface(const QString &interfaceName)
{
  // Common virtual network interface patterns
  static const auto virtualRegEx = QRegularExpression(
      QStringLiteral("^vboxnet|vmnet|docker|virbr|veth|br\\-|tun|utun|awdl|p2p|llw|anpi|tap|vEth"),
      QRegularExpression::CaseInsensitiveOption
  );
  return virtualRegEx.match(interfaceName).hasMatch();
}

NetworkMonitor::NetworkMonitor(QObject *parent) : QObject(parent), m_checkTimer(new QTimer(this))
{
  connect(m_checkTimer, &QTimer::timeout, this, [this] {
    const auto previousAddresses = m_lastAddresses;
    updateNetworkState();
    if (m_checkTimer->isSingleShot() || previousAddresses != m_lastAddresses)
      Q_EMIT networkTopologyChanged();
  });
}

NetworkMonitor::~NetworkMonitor()
{
  stopMonitoring();
}

#ifdef Q_OS_MACOS
bool NetworkMonitor::subscribeToNetworkChanges()
{
  SCDynamicStoreContext context{0, this, nullptr, nullptr, nullptr};
  m_networkStore = SCDynamicStoreCreate(
      nullptr, CFSTR("Orbit network monitor"),
      [](SCDynamicStoreRef, CFArrayRef, void *info) {
        static_cast<NetworkMonitor *>(info)->m_checkTimer->start(150);
      },
      &context
  );
  if (m_networkStore == nullptr)
    return false;

  const void *patterns[] = {
      CFSTR("State:/Network/Interface/[^/]+/(Link|IPv4|IPv6)"),
      CFSTR("State:/Network/Service/[^/]+/(IPv4|IPv6)"),
  };
  const auto keys = CFArrayCreate(nullptr, patterns, 2, &kCFTypeArrayCallBacks);
  const bool subscribed = SCDynamicStoreSetNotificationKeys(m_networkStore, nullptr, keys);
  CFRelease(keys);
  if (subscribed)
    m_networkSource = SCDynamicStoreCreateRunLoopSource(nullptr, m_networkStore, 0);
  if (m_networkSource == nullptr) {
    CFRelease(m_networkStore);
    m_networkStore = nullptr;
    return false;
  }

  CFRunLoopAddSource(CFRunLoopGetMain(), m_networkSource, kCFRunLoopCommonModes);
  return true;
}
#endif

void NetworkMonitor::startMonitoring(int intervalMs)
{
  if (m_isMonitoring)
    return;

  m_isMonitoring = true;
#ifdef Q_OS_MACOS
  const bool subscribed = subscribeToNetworkChanges();
#else
  constexpr bool subscribed = false;
#endif
  m_checkTimer->setSingleShot(subscribed);
  updateNetworkState();
  if (!subscribed)
    m_checkTimer->start(intervalMs);
}

void NetworkMonitor::stopMonitoring()
{
  m_checkTimer->stop();
#ifdef Q_OS_MACOS
  if (m_networkSource != nullptr) {
    CFRunLoopSourceInvalidate(m_networkSource);
    CFRelease(m_networkSource);
    m_networkSource = nullptr;
  }
  if (m_networkStore != nullptr) {
    CFRelease(m_networkStore);
    m_networkStore = nullptr;
  }
#endif
  m_isMonitoring = false;
}

QStringList NetworkMonitor::validAddresses()
{
  QList<QHostAddress> physicalIP4;
  QList<QHostAddress> physicalIP6;
  QList<QHostAddress> virtualIP4;
  QList<QHostAddress> virtualIP6;
  QSet<QHostAddress> uniqueAddresses;

  const auto allInterfaces = QNetworkInterface::allInterfaces();
  for (const auto &interface : allInterfaces) {
    if (!(interface.flags() & QNetworkInterface::IsUp) || !(interface.flags() & QNetworkInterface::IsRunning) ||
        (interface.flags() & QNetworkInterface::IsLoopBack)) {
      continue;
    }

    const bool isP2P = (interface.flags() & QNetworkInterface::IsPointToPoint);
    const bool isVirtualType = interface.type() == QNetworkInterface::Virtual;
    const bool isVirtual = isVirtualInterface(interface.humanReadableName()) || isP2P || isVirtualType;
    const auto addressEntries = interface.addressEntries();
    // link-local is only worth offering when it's a physical interface's only address, e.g. a direct ethernet cable
    const bool hasNonLinkLocal = std::ranges::any_of(addressEntries, [](const QNetworkAddressEntry &entry) {
      return !entry.ip().isLoopback() && !entry.ip().isLinkLocal();
    });
    const bool skipLinkLocal = isVirtual || hasNonLinkLocal;

    for (const auto &entry : addressEntries) {
      const QHostAddress address = entry.ip();

      if (address.isLoopback() || (skipLinkLocal && address.isLinkLocal()) || uniqueAddresses.contains(address)) {
        continue;
      }

      uniqueAddresses.insert(address);

      if (address.protocol() == QHostAddress::IPv6Protocol) {
        if (isVirtual)
          virtualIP6.append(address);
        else
          physicalIP6.append(address);
      } else {
        if (isVirtual)
          virtualIP4.append(address);
        else
          physicalIP4.append(address);
      }
    }
  }

  std::ranges::sort(physicalIP4, [](const QHostAddress &a, const QHostAddress &b) {
    if (a.isPrivateUse() != b.isPrivateUse())
      return a.isPrivateUse();
    if (a.isLinkLocal() != b.isLinkLocal())
      return a.isLinkLocal();
    return a.toIPv4Address() < b.toIPv4Address();
  });

  std::ranges::sort(virtualIP4, [](const QHostAddress &a, const QHostAddress &b) {
    return a.toIPv4Address() < b.toIPv4Address();
  });

  std::ranges::sort(physicalIP6, [](const QHostAddress &a, const QHostAddress &b) {
    if (a.isPrivateUse() != b.isPrivateUse())
      return a.isPrivateUse();
    if (a.isLinkLocal() != b.isLinkLocal())
      return a.isLinkLocal();
    return a.toString() < b.toString();
  });

  std::ranges::sort(virtualIP6, [](const QHostAddress &a, const QHostAddress &b) {
    return a.toString() < b.toString();
  });

  auto result = physicalIP4;
  result.append(virtualIP4);
  result.append(physicalIP6);
  result.append(virtualIP6);

  QStringList ipList;
  for (const auto &host : result) {
    ipList.append(host.toString());
  }
  return ipList;
}

void NetworkMonitor::setIpAddresses(const QStringList &newAddresses)
{
  if (newAddresses == m_lastAddresses)
    return;
  m_lastAddresses = newAddresses;
  Q_EMIT ipAddressesChanged(m_lastAddresses);
}

void NetworkMonitor::updateNetworkState()
{
  setIpAddresses(validAddresses());
}

} // namespace deskflow::gui
