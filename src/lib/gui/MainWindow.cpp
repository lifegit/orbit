/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2024 - 2026 Chris Rizzitello <sithord48@gmail.com>
 * SPDX-FileCopyrightText: (C) 2012 - 2024 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2008 Volker Lanz <vl@fidra.de>
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "MainWindow.h"
#include "ui_MainWindow.h"

#include "Diagnostic.h"
#include "StyleUtils.h"

#include "common/I18N.h"
#include "dialogs/AboutDialog.h"
#include "dialogs/ClientConfigDialog.h"
#include "dialogs/FingerprintDialog.h"
#include "dialogs/HelpDialog.h"
#include "dialogs/ServerConfigDialog.h"
#include "dialogs/SettingsDialog.h"

#include "common/PlatformInfo.h"
#include "common/Settings.h"
#include "common/UrlConstants.h"
#include "common/VersionInfo.h"
#include "gui/Messages.h"
#include "gui/TlsUtility.h"
#include "gui/core/CoreProcess.h"
#include "gui/ipc/DaemonIpcClient.h"
#include "gui/widgets/LogDock.h"
#include "gui/OrbitDiscovery.h"
#include "gui/OrbitPanel.h"
#include "gui/OrbitRemoteControl.h"
#include "gui/widgets/ModeCard.h"
#include "gui/widgets/OrbitIcons.h"
#include "net/FingerprintDatabase.h"

#include <QNetworkInterface>
#include "widgets/StatusBar.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QFileDialog>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkInterface>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScreen>
#include <QScrollBar>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

#if defined(Q_OS_MACOS)
#include "gui/OSXBluetoothPermission.h"
#include "gui/OSXScreenUnlockPassword.h"

#include <ApplicationServices/ApplicationServices.h>
#endif

using namespace deskflow::gui;

namespace {
using orbit::remote::RouteSample;
constexpr qint64 kRouteJitterToleranceNs = 5'000'000;

QString bestRoute(const QHash<QString, RouteSample> &routes)
{
  if (routes.isEmpty())
    return {};
  const auto minimum = std::ranges::min(routes, {}, &RouteSample::jitter).jitter;
  QString best;
  for (auto it = routes.cbegin(); it != routes.cend(); ++it) {
    if (it->jitter - minimum <= kRouteJitterToleranceNs &&
        (best.isEmpty() || it->rtt < routes.value(best).rtt ||
         (it->rtt == routes.value(best).rtt && it.key() < best)))
      best = it.key();
  }
  return best;
}

struct LastRoute
{
  QString endpoint;
  QString probeHost;
  quint16 controlPort = 0;
  QString fingerprintHex;
};

QString lastRouteFilePath()
{
  return QDir(Settings::settingsPath()).filePath(QStringLiteral("last-route.json"));
}

quint16 endpointServerPort(const QString &endpoint)
{
  constexpr quint16 kDefaultPort = 24800;
  const auto trimmed = endpoint.trimmed();
  if (trimmed.startsWith(QLatin1Char('['))) {
    const auto sep = trimmed.indexOf(QStringLiteral("]:"));
    if (sep >= 0) {
      bool ok = false;
      const auto port = trimmed.mid(sep + 2).toUShort(&ok);
      if (ok && port != 0)
        return port;
    }
    return kDefaultPort;
  }
  if (trimmed.count(QLatin1Char(':')) == 1) {
    bool ok = false;
    const auto port = trimmed.section(QLatin1Char(':'), 1, 1).toUShort(&ok);
    if (ok && port != 0)
      return port;
  }
  return kDefaultPort;
}

QString formatTcpEndpoint(const QString &host, quint16 port)
{
  constexpr quint16 kDefaultPort = 24800;
  if (port == 0 || port == kDefaultPort)
    return host;
  if (host.contains(QLatin1Char(':')))
    return QStringLiteral("[%1]:%2").arg(host).arg(port);
  return QStringLiteral("%1:%2").arg(host).arg(port);
}

std::optional<LastRoute> loadLastRoute(const QByteArray &expectedSha256)
{
  if (expectedSha256.isEmpty())
    return std::nullopt;
  QFile file(lastRouteFilePath());
  if (!file.open(QIODevice::ReadOnly))
    return std::nullopt;
  const auto doc = QJsonDocument::fromJson(file.readAll());
  if (!doc.isObject())
    return std::nullopt;
  const auto obj = doc.object();
  LastRoute route;
  route.endpoint = obj.value(QStringLiteral("endpoint")).toString().trimmed();
  route.probeHost = obj.value(QStringLiteral("probeHost")).toString().trimmed();
  route.controlPort = static_cast<quint16>(obj.value(QStringLiteral("controlPort")).toInt());
  route.fingerprintHex = obj.value(QStringLiteral("fingerprint")).toString().trimmed().toLower();
  const auto expectedHex = QString::fromLatin1(expectedSha256.toHex());
  if (route.endpoint.isEmpty() || route.probeHost.isEmpty() || route.controlPort == 0 ||
      route.fingerprintHex != expectedHex) {
    return std::nullopt;
  }
  return route;
}

void saveLastRoute(const QString &localAddress, const QString &peerAddress, const QString &routeEndpoint,
                   const QByteArray &fingerprintSha256)
{
  if (peerAddress.isEmpty() || fingerprintSha256.isEmpty())
    return;
  if (QHostAddress(localAddress).isLoopback() || QHostAddress(peerAddress).isLoopback())
    return;
  const auto serverPort = endpointServerPort(routeEndpoint);
  const auto controlPort = orbit::remote::controlPort(serverPort);
  if (controlPort == 0)
    return;
  const auto endpoint = formatTcpEndpoint(peerAddress, serverPort);
  const QJsonObject obj{
      {QStringLiteral("endpoint"), endpoint},
      {QStringLiteral("probeHost"), peerAddress},
      {QStringLiteral("controlPort"), static_cast<int>(controlPort)},
      {QStringLiteral("fingerprint"), QString::fromLatin1(fingerprintSha256.toHex())},
  };
  const auto path = lastRouteFilePath();
  QDir().mkpath(QFileInfo(path).absolutePath());
  QSaveFile file(path);
  if (!file.open(QIODevice::WriteOnly))
    return;
  file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
  file.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
  file.commit();
}

constexpr int kRouteProbeRoundTimeoutMs = 5000;
constexpr int kRouteRefreshIntervalMs = 15'000;
constexpr qint64 kMinimumRouteImprovementNs = 5'000'000;
constexpr qint64 kRouteRediscoveryGraceMs = 30'000;
constexpr int kRouteConfirmationRounds = 3;
#ifdef Q_OS_MACOS
const auto kAwdlEndpoint = QStringLiteral("[::1]:24822");
constexpr quint16 kAwdlProbePort = 24823;

bool isAwdlAddress(const QString &address)
{
  const QHostAddress host(address);
  bool numeric = false;
  const auto index = host.scopeId().toInt(&numeric);
  const auto interface = numeric ? QNetworkInterface::interfaceFromIndex(index)
                                 : QNetworkInterface::interfaceFromName(host.scopeId());
  return host.isLinkLocal() && interface.name().startsWith(QStringLiteral("awdl"));
}
#endif

const auto kBluetoothEndpoint = QStringLiteral("127.0.0.1:24820");
using RouteProbeCancels = std::vector<std::function<void()>>;

void cancelRouteProbes(const RouteProbeCancels &cancels)
{
  for (const auto &cancel : cancels)
    cancel();
}
} // namespace

struct MainWindow::StartupRoutes
{
  QSet<QString> seen;
  RouteProbeCancels cancels;
  QHash<QString, RouteSample> candidates;
  int outstanding = 0;
  bool started = false;
};

MainWindow::MainWindow()
    : ui{std::make_unique<Ui::MainWindow>()},
      m_coreProcess(m_serverConfig),
      m_trayIcon{new QSystemTrayIcon(this)},
      m_guiDupeChecker{new QLocalServer(this)},
      m_daemonIpcClient{new ipc::DaemonIpcClient(this)},
      m_logDock{new LogDock(this)},
      m_statusBar{new StatusBar(this)},
      m_menuFile{new QMenu(this)},
      m_menuEdit{new QMenu(this)},
      m_menuView{new QMenu(this)},
      m_menuHelp{new QMenu(this)},
      m_actionAbout{new QAction(this)},
      m_actionMinimize{new QAction(this)},
      m_actionQuit{new QAction(this)},
      m_actionTrayQuit{new QAction(this)},
      m_actionRestore{new QAction(this)},
      m_actionSettings{new QAction(this)},
      m_actionStartCore{new QAction(this)},
      m_actionRestartCore{new QAction(this)},
      m_actionStopCore{new QAction(this)},
      m_actionShowHelp{new QAction(this)},
      m_networkMonitor{new NetworkMonitor(this)}
{
  ui->setupUi(this);

  setWindowIcon(QIcon::fromTheme(kRevFqdnName));

  addDockWidget(Qt::BottomDockWidgetArea, m_logDock);

  // Setup Actions
  m_actionAbout->setMenuRole(QAction::AboutRole);
  m_actionAbout->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::HelpAbout));

  m_actionMinimize->setIcon(QIcon::fromTheme(QStringLiteral("window-minimize-pip")));
  m_actionRestore->setIcon(QIcon::fromTheme(QStringLiteral("window-restore-pip")));

  if (!deskflow::platform::isWindows()) {
    m_actionQuit->setShortcut(QKeySequence::Quit);
    m_actionTrayQuit->setShortcut(QKeySequence::Quit);
  }

  m_actionQuit->setIcon(QIcon::fromTheme("application-exit"));
  m_actionQuit->setMenuRole(QAction::QuitRole);

  m_actionTrayQuit->setIcon(QIcon::fromTheme("application-exit"));
  m_actionTrayQuit->setMenuRole(QAction::NoRole);

  m_actionSettings->setIcon(QIcon::fromTheme(QStringLiteral("configure")));
  m_actionSettings->setMenuRole(QAction::PreferencesRole);
  m_actionSettings->setShortcut(QKeySequence::Preferences);

  m_actionStartCore->setIcon(QIcon::fromTheme(QStringLiteral("system-run")));
  m_actionStartCore->setMenuRole(QAction::NoRole);

  m_actionRestartCore->setVisible(false);
  m_actionRestartCore->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh")));
  m_actionRestartCore->setMenuRole(QAction::NoRole);

  m_actionStopCore->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::ProcessStop));
  m_actionStopCore->setMenuRole(QAction::NoRole);

  m_actionShowHelp->setIcon(QIcon::fromTheme(QStringLiteral("question")));
  m_actionShowHelp->setMenuRole(QAction::NoRole);
  m_actionShowHelp->setShortcut(QKeySequence::HelpContents);

  // Setup the Instance Checking
  // In case of a previous crash remove first
  QLocalServer::removeServer(m_guiSocketName);
  m_guiDupeChecker->listen(m_guiSocketName);

  createMenuBar();
  setupControls();
  updateText();
  connectSlots();
  setupTrayIcon();
  updateComputerName();
  setHelpFilePath();

  qDebug().noquote() << "active settings path:" << Settings::settingsPath();

  // Force generation of a certificate on the host
  if (TlsUtility::isEnabled()) {
    if (Settings::value(Settings::Security::KeySize).toInt() < 2048) {
      QMessageBox::information(
          this, kAppName,
          tr("Your current TLS key is smaller than the minimum allowed size, A new key 2048-bit key will be generated.")
      );
      Settings::setValue(Settings::Security::KeySize, 2048);
    }
    if (!TlsUtility::isCertValid()) {
      generateCertificate();
    } else {
      m_fingerprint = {QCryptographicHash::Sha256, TlsUtility::certFingerprint()};
    }
  }

  applyConfig();
  m_statusBar->setSecurityIcon(TlsUtility::isEnabled());
  restoreWindow();

#ifdef Q_OS_MACOS
  // Native quits must bypass close-to-tray, just like the panel's Quit.
  // macOSNativeHide() hides the app without changing Qt's isVisible(), so
  // visibility cannot distinguish a quit request from closing a window.
  installQuitHandler([this] {
    m_quitting = true;
    return true;
  });
  installWakeHandler([this] {
    QMetaObject::invokeMethod(this, &MainWindow::onSystemWake, Qt::QueuedConnection);
  });
#endif
}
MainWindow::~MainWindow()
{
  if (m_browser) {
    m_browser->disconnect(this);
  }
#ifdef Q_OS_MACOS
  installWakeHandler({});
  delete m_bluetoothPermission;
  if (m_awdlRelay) {
    m_awdlRelay->disconnect(this);
    if (m_awdlRelay->state() != QProcess::NotRunning) {
      m_awdlRelay->kill();
      m_awdlRelay->waitForFinished(1000);
    }
  }
  if (m_bluetoothRelay && m_bluetoothRelay->state() != QProcess::NotRunning) {
    m_bluetoothRelay->disconnect(this);
    m_bluetoothRelay->kill();
    m_bluetoothRelay->waitForFinished(1000);
  }
#endif
  // Stop network monitoring
  if (m_networkMonitor) {
    m_networkMonitor->stopMonitoring();
  }

  m_guiDupeChecker->close();
  m_coreProcess.cleanup();
}

void MainWindow::restoreWindow()
{
  auto windowGeometry = Settings::value(Settings::Gui::WindowGeometry).toRect();
  const auto totalGeometry = QGuiApplication::primaryScreen()->availableGeometry();
  adjustSize();
  if (windowGeometry.isValid()) {
    move(windowGeometry.topLeft());
  }
  windowGeometry = geometry();
  m_expandedSize = geometry().size();

  if (!totalGeometry.contains(windowGeometry)) {
    QRect screenGeometry = QGuiApplication::primaryScreen()->geometry();
    move(screenGeometry.center() - rect().center());
  }

  setFixedSize(size());
}

void MainWindow::setupControls()
{
  secureSocket(false);

  updateConfigureButtons();

  // no computer name / IP row, no export button
  ui->widget->hide();
  ui->btnSaveServerConfig->hide();

  if (Settings::value(Settings::Core::LastVersion).toString() != kVersion) {
    Settings::setValue(Settings::Core::LastVersion, kVersion);
  }

  // the log panel is hidden for now (the log is still written to file)
  m_logDock->hide();

  ui->serverOptions->setVisible(false);
  ui->clientOptions->setVisible(false);

  const auto coreMode = Settings::value(Settings::Core::CoreMode).value<Settings::CoreMode>();
  ui->rbModeClient->setChecked(coreMode == Settings::CoreMode::Client);
  ui->rbModeServer->setChecked(coreMode == Settings::CoreMode::Server);

  // two large cards choose the mode; the radio buttons stay as the hidden model
  m_serverCard = new ModeCard(ModeCard::Role::Server, ui->rbModeServer->text(), this);
  m_clientCard = new ModeCard(ModeCard::Role::Client, ui->rbModeClient->text(), this);
  ui->rbModeServer->hide();
  ui->rbModeClient->hide();
  ui->horizontalLayout->setSpacing(12);
  ui->horizontalLayout->addWidget(m_serverCard);
  ui->horizontalLayout->addWidget(m_clientCard);
  connect(m_serverCard, &QAbstractButton::clicked, this, [this] { ui->rbModeServer->setChecked(true); });
  connect(m_clientCard, &QAbstractButton::clicked, this, [this] { ui->rbModeClient->setChecked(true); });
  const auto syncCards = [this] {
    m_serverCard->setSelected(ui->rbModeServer->isChecked());
    m_clientCard->setSelected(ui->rbModeClient->isChecked());
  };
  connect(ui->rbModeServer, &QRadioButton::toggled, this, syncCards);
  connect(ui->rbModeClient, &QRadioButton::toggled, this, syncCards);
  syncCards();

  m_panel = new OrbitPanel(this);
  connect(m_panel, &OrbitPanel::actionRequested, this, &MainWindow::handlePanelAction);
#ifdef Q_OS_MACOS
  // the panel's own menu bar icon (Core Animation) replaces the Qt tray icon
  m_panel->installStatusItem();
  // the server unlocks a locked client after Touch ID in that icon
  connect(&m_coreProcess, &CoreProcess::touchIdRequested, m_panel, &OrbitPanel::beginTouchId);
  connect(&m_coreProcess, &CoreProcess::touchIdCancelled, m_panel, &OrbitPanel::cancelTouchId);
  connect(m_panel, &OrbitPanel::touchIdFinished, &m_coreProcess, &CoreProcess::sendTouchIdResult);
  connect(m_panel, &OrbitPanel::touchIdNotShown, &m_coreProcess, &CoreProcess::sendTouchIdNotShown);
#endif
  connect(m_statusBar, &StatusBar::statusChanged, this, &MainWindow::updatePanel);

  // the client picks a server found on the network; the address field stays
  // as the model and appears only for "Enter address..."
  m_advertiser = new orbit::discovery::Advertiser(this);
  m_browser = new orbit::discovery::Browser(this);
  m_serverPicker = new QComboBox(this);
  m_serverPicker->setMinimumWidth(220);
  m_serverPicker->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  ui->horizontalLayout_3->insertWidget(ui->horizontalLayout_3->indexOf(ui->lineHostname), m_serverPicker);
  ui->lineHostname->setVisible(false);
  ui->lineHostname->setPlaceholderText(tr("Name or IP address"));
  connect(m_browser, &orbit::discovery::Browser::serversChanged, this, &MainWindow::updateServerPicker);
  m_routeProbeTimer = new QTimer(this);
  m_routeProbeTimer->setSingleShot(true);
  m_routeProbeTimer->setInterval(4000);
  connect(m_routeProbeTimer, &QTimer::timeout, this, &MainWindow::probeServerRoutes);
  m_routeRefreshTimer = new QTimer(this);
  m_routeRefreshTimer->setInterval(kRouteRefreshIntervalMs);
  connect(m_routeRefreshTimer, &QTimer::timeout, this, [this] {
#ifdef Q_OS_MACOS
    if (m_coreProcess.mode() == CoreMode::Client &&
        m_coreProcess.connectionState() == ConnectionState::Connected &&
        activeClientRouteKind() == QStringLiteral("Thunderbolt")) {
      m_routeRefreshTimer->stop();
      return;
    }
#endif
    probeServerRoutes();
  });
  m_routeChangeTimer = new QTimer(this);
  m_routeChangeTimer->setSingleShot(true);
  m_routeChangeTimer->setInterval(150);
  connect(m_routeChangeTimer, &QTimer::timeout, this, [this] {
    m_routeProbeBackoffMs = 4000;
    if (m_routeProbeRunning) {
      m_routeChangePending = true;
    } else if (m_startupRoutes) {
      probeStartupRoutes();
    } else {
      probeServerRoutes();
    }
  });
  connect(m_browser, &orbit::discovery::Browser::serversChanged, this, [this] {
    if (m_startupRoutes)
      probeStartupRoutes();
    else if (m_coreProcess.mode() == CoreMode::Client)
      m_routeChangeTimer->start(150);
  });
#ifdef Q_OS_MACOS
  m_awdlBulkCooldownTimer = new QTimer(this);
  m_awdlBulkCooldownTimer->setSingleShot(true);
  m_awdlBulkCooldownTimer->setInterval(30'000);
  connect(m_awdlBulkCooldownTimer, &QTimer::timeout, this, &MainWindow::updateAwdlDiscoveryState);
  m_awdlDisconnectTimer = new QTimer(this);
  m_awdlDisconnectTimer->setSingleShot(true);
  m_awdlDisconnectTimer->setInterval(120'000);
  connect(m_awdlDisconnectTimer, &QTimer::timeout, this, [this] {
    if (m_coreProcess.mode() == CoreMode::Client &&
        m_coreProcess.connectionState() != ConnectionState::Connected) {
      m_awdlDisconnectExpired = true;
      updateAwdlDiscoveryState();
    }
  });
  connect(&m_coreProcess, &CoreProcess::bulkTransferActiveChanged, this, [this](bool active) {
    m_bulkTransferActive = active;
    if (active) {
      m_awdlBulkCooldownTimer->stop();
      updateAwdlDiscoveryState();
    } else {
      m_awdlBulkCooldownTimer->start();
    }
  });
  connect(&m_coreProcess, &CoreProcess::dataChannelEndpointChanged, this, [this](const QString &endpoint) {
    if (m_dataChannelEndpoint != endpoint) {
      m_dataChannelEndpoint = endpoint;
      updatePanel();
    }
  });
#endif
  connect(&m_coreProcess, &CoreProcess::routeHandoffFinished, this, [this](const QString &endpoint, bool success) {
    if (endpoint != m_handoffRouteEndpoint || endpoint.isEmpty())
      return;
    m_handoffRouteEndpoint.clear();
    if (success) {
      m_routeEndpoint = endpoint;
      m_coreProcess.setRouteOverride(endpoint, m_routeFingerprint.data);
      qInfo().noquote() << "switched Orbit connection to" << endpoint;
    }
  });
  connect(&m_coreProcess, &CoreProcess::routePeerAddress, this, [this](const QString &address) {
    m_routePeerAddress = address;
    if (m_coreProcess.mode() == CoreMode::Client &&
        m_coreProcess.connectionState() == ConnectionState::Connected && m_routeFingerprint.isValid()) {
      saveLastRoute(m_routeLocalAddress, m_routePeerAddress, m_routeEndpoint, m_routeFingerprint.data);
    }
  });
  connect(&m_coreProcess, &CoreProcess::activeRouteProbeFinished, this, [this](quint64 id, qint64 median, qint64 jitter) {
    if (id == m_activeRouteProbeId) {
      if (auto complete = std::exchange(m_activeRouteProbeCompletion, {}))
        complete(median < 0 ? std::nullopt : std::optional(RouteSample{median, jitter}));
    }
  });
  connect(&m_coreProcess, &CoreProcess::serverRouteAddresses, this, [this](const QStringList &addresses) {
    m_serverRouteAddresses = addresses;
    updatePanel();
  });
  connect(&m_coreProcess, &CoreProcess::peerLocalAddress, this, [this](const QString &address) {
    m_routeLocalAddress = address;
    if (m_coreProcess.mode() == CoreMode::Client &&
        m_coreProcess.connectionState() == ConnectionState::Connected && m_routeFingerprint.isValid()) {
      saveLastRoute(m_routeLocalAddress, m_routePeerAddress, m_routeEndpoint, m_routeFingerprint.data);
    }
#ifdef Q_OS_MACOS
    m_awdlDisconnectExpired = false;
    if (m_awdlDisconnectTimer)
      m_awdlDisconnectTimer->stop();
    updateAwdlDiscoveryState();
#endif
    updatePanel();
  });
#ifdef Q_OS_MACOS
  m_bluetoothRelay = new QProcess(this);
  connect(m_bluetoothRelay, &QProcess::readyReadStandardOutput, this, [this] {
    static const QRegularExpression candidate(
        QStringLiteral("^Orbit BLE candidate: port=24820 worst-rtt-ns=([0-9]+) fingerprint=([a-f0-9]{64})$"));
    while (m_bluetoothRelay->canReadLine()) {
      const auto line = QString::fromLatin1(m_bluetoothRelay->readLine()).trimmed();
      static const QRegularExpression probeResult(
          QStringLiteral("^Orbit BLE probe: id=([0-9]+) median-rtt-ns=([0-9]+) jitter-ns=([0-9]+) worst-rtt-ns=([0-9]+)$"));
      const auto probe = probeResult.match(line);
      if (probe.hasMatch()) {
        bool ok = false;
        const auto rtt = probe.captured(2).toLongLong(&ok);
        if (probe.captured(1).toULongLong() == m_bluetoothProbeID && m_bluetoothProbeCompletion) {
          auto completed = std::exchange(m_bluetoothProbeCompletion, {});
          if (ok)
            m_bluetoothRtt = rtt;
          completed(ok ? std::optional(RouteSample{rtt, probe.captured(3).toLongLong(), probe.captured(4).toLongLong()})
                       : std::nullopt);
        }
        continue;
      }
      static const QRegularExpression trustRequest(QStringLiteral("^Orbit BLE trust request: ([a-f0-9]{64}) name=([A-Za-z0-9+/=]{0,344})$"));
      const auto request = trustRequest.match(line);
      if (request.hasMatch()) {
        confirmBluetoothPeer(request.captured(1), QString::fromUtf8(QByteArray::fromBase64(request.captured(2).toLatin1())));
        continue;
      }
      if (line == QStringLiteral("Orbit BLE proximity: near") || line == QStringLiteral("Orbit BLE proximity: far")) {
        if (!m_bluetoothRelayArguments.isEmpty() &&
            m_bluetoothRelay->processEnvironment().value(QStringLiteral("ORBIT_BLE_PROXIMITY")) == QStringLiteral("1"))
          setBluetoothNearby(line.endsWith(QStringLiteral("near")));
        continue;
      }
      if (line == QStringLiteral("Orbit BLE candidate: unavailable")) {
        m_bluetoothRtt.reset();
        m_bluetoothFingerprint.clear();
        if (auto completed = std::exchange(m_bluetoothProbeCompletion, {}))
          completed(std::nullopt);
        continue;
      }
      const auto match = candidate.match(line);
      if (!match.hasMatch() || m_coreProcess.mode() != CoreMode::Client ||
          m_bluetoothRelayArguments.isEmpty())
        continue;
      bool ok = false;
      const auto rtt = match.captured(1).toLongLong(&ok);
      const auto fingerprint = QByteArray::fromHex(match.captured(2).toLatin1());
      if (ok && m_bluetoothPairing && ui->lineHostname->text().trimmed().isEmpty() &&
          m_coreProcess.connectionState() != ConnectionState::Connected) {
        FingerprintDatabase database;
        database.read(Settings::tlsTrustedServersDb());
        if (database.isTrusted({QCryptographicHash::Sha256, fingerprint})) {
          ui->lineHostname->setText(kBluetoothEndpoint);
          Settings::setValue(Settings::Client::RoutePeer, kBluetoothEndpoint + QLatin1Char('\n') +
                             QString::fromLatin1(fingerprint.toHex()));
          Settings::save();
          startCoreIfReady();
        }
      }
      if (!ok || !m_routeFingerprint.isValid() || fingerprint != m_routeFingerprint.data)
        continue;
      const bool firstSample = !m_bluetoothRtt;
      m_bluetoothFingerprint = fingerprint;
      m_bluetoothRtt = rtt;
      m_bluetoothRelayError = nullptr;
      updatePanel();
      if (firstSample)
        qInfo("Bluetooth route ready");
      if (!firstSample)
        continue;
      if (m_coreProcess.connectionState() == ConnectionState::Connecting)
        m_lateStartupRoute = true;
      else if (m_startupRoutes)
        probeStartupRoutes();
      else
        m_routeChangeTimer->start(0);
    }
  });
  connect(m_bluetoothRelay, &QProcess::readyReadStandardError, this, [this] {
    const auto message = m_bluetoothRelay->readAllStandardError().trimmed();
    if (!message.isEmpty())
      qInfo().noquote() << "Bluetooth relay:" << message;
    if (message.contains("no matching BLE advertisement") || message.contains("no probe advertisement"))
      m_bluetoothRelayError = QT_TR_NOOP("No trusted Mac found nearby. Orbit will keep looking.");
    else if (message.contains("untrusted Orbit certificate") || message.contains("no trusted Orbit certificates"))
      m_bluetoothRelayError = QT_TR_NOOP("Establish trust with the other Mac before using Bluetooth.");
    if (m_bluetoothRelayError)
      updatePanel();
  });
  connect(m_bluetoothRelay, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    m_bluetoothRtt.reset();
    m_bluetoothFingerprint.clear();
    if (auto completed = std::exchange(m_bluetoothProbeCompletion, {}))
      completed(std::nullopt);
    setBluetoothNearby(false);
    if (m_bluetoothRelayArguments.isEmpty())
      return;
    if (status == QProcess::NormalExit && code == 75) {
      QTimer::singleShot(4000, this, [this] { updateBluetoothRelay(); });
    } else if (m_bluetoothRelay->arguments() != m_bluetoothRelayArguments ||
               m_bluetoothRelay->processEnvironment() != m_bluetoothRelayEnvironment) {
      updateBluetoothRelay();
    }
  });
#endif
  m_remoteListener = new orbit::remote::Listener(this);
  m_remoteSender = new orbit::remote::Sender(this);
  connect(
      m_remoteListener, &orbit::remote::Listener::becomeClientRequested, this, &MainWindow::handleBecomeClientRequest
  );
  connect(m_remoteSender, &orbit::remote::Sender::finished, this, &MainWindow::setAsClientFinished);
  m_clientConnectingTimer = new QTimer(this);
  m_clientConnectingTimer->setSingleShot(true);
  connect(m_clientConnectingTimer, &QTimer::timeout, this, &MainWindow::clientConnectingEnded);
  // a client tries again every few seconds while it can't connect
  connect(&m_coreProcess, &CoreProcess::clientConnecting, this, [this] { showClientConnecting(5000); });
  connect(m_serverPicker, &QComboBox::activated, this, &MainWindow::serverPicked);
  connect(ui->lineHostname, &QLineEdit::textChanged, this, &MainWindow::updateServerPicker);
  updateServerPicker();

  ui->lineEditName->setValidator(new QRegularExpressionValidator(m_nameRegEx, this));
  ui->lineEditName->setVisible(false);
  ui->lineEditName->installEventFilter(this);

  if (deskflow::platform::isMac()) {
    ui->rbModeServer->setAttribute(Qt::WA_MacShowFocusRect, false);
    ui->rbModeClient->setAttribute(Qt::WA_MacShowFocusRect, false);
    ui->btnSaveServerConfig->setFixedWidth(ui->btnSaveServerConfig->height());
  } else {
    ui->btnSaveServerConfig->setIconSize(QSize(22, 22));
  }
  setStatusBar(m_statusBar);
}

//////////////////////////////////////////////////////////////////////////////
// Begin slots
//////////////////////////////////////////////////////////////////////////////

// remember: using queued connection allows the render loop to run before
// executing the slot. the default is to instantly call the slot when the
// signal is emitted from the thread that owns the receiver's object.
void MainWindow::connectSlots()
{
  connect(Settings::instance(), &Settings::serverSettingsChanged, this, &MainWindow::serverConfigSaving);
  connect(Settings::instance(), &Settings::settingsChanged, this, &MainWindow::settingsChanged);

  connect(&m_coreProcess, &CoreProcess::error, this, &MainWindow::coreProcessError);
  connect(&m_coreProcess, &CoreProcess::logLine, this, &MainWindow::handleLogLine);
  connect(
      &m_coreProcess, &CoreProcess::processStateChanged, this, &MainWindow::coreProcessStateChanged,
      Qt::QueuedConnection
  );
  connect(&m_coreProcess, &CoreProcess::connectionStateChanged, this, &MainWindow::coreConnectionStateChanged);
  connect(&m_coreProcess, &CoreProcess::secureSocket, this, &MainWindow::secureSocket);
  connect(
      &m_coreProcess, &CoreProcess::daemonIpcClientConnectionFailed, this, &MainWindow::daemonIpcClientConnectionFailed
  );
  connect(&m_coreProcess, &CoreProcess::securityLevelChanged, m_statusBar, &StatusBar::setSecurityLevel);

  connect(m_actionAbout, &QAction::triggered, this, &MainWindow::openAboutDialog);
  connect(m_actionMinimize, &QAction::triggered, this, &MainWindow::hide);

  connect(m_actionQuit, &QAction::triggered, this, &MainWindow::quit);
  connect(m_actionTrayQuit, &QAction::triggered, this, &MainWindow::quit);
  connect(m_actionRestore, &QAction::triggered, this, &MainWindow::showAndActivate);
  connect(m_actionSettings, &QAction::triggered, this, &MainWindow::openSettings);
  connect(m_actionStartCore, &QAction::triggered, this, &MainWindow::startCore);
  connect(m_actionRestartCore, &QAction::triggered, this, &MainWindow::resetCore);
  connect(m_actionStopCore, &QAction::triggered, this, &MainWindow::stopCore);
  connect(m_actionShowHelp, &QAction::triggered, this, &MainWindow::showHelpViewer);

  // clicking the menu bar icon opens the panel
  connect(m_trayIcon, &QSystemTrayIcon::activated, this, &MainWindow::trayIconActivated);

  connect(&m_coreProcess, &CoreProcess::connectedClientsChanged, this, &MainWindow::serverClientsChanged);
  connect(&m_coreProcess, &CoreProcess::unrecognisedClient, this, &MainWindow::handleUnrecognisedClient);
  connect(&m_coreProcess, &CoreProcess::connectionRefused, this, &MainWindow::handleConnectionRefused);
  connect(&m_coreProcess, &CoreProcess::retryIn, this, &MainWindow::updateTimeoutDelay);
  connect(&m_coreProcess, &CoreProcess::peerFingerprint, this, &MainWindow::handlePeerFingerprint);
  connect(&m_coreProcess, &CoreProcess::missingKeyboardLayouts, this, &MainWindow::handleMissingKeyboardLayouts);

  if (Settings::value(Settings::Gui::AutoStartCore).toBool()) {
    connect(ui->btnToggleCore, &QPushButton::clicked, m_actionStopCore, &QAction::trigger, Qt::UniqueConnection);
  } else {
    connect(ui->btnToggleCore, &QPushButton::clicked, m_actionStartCore, &QAction::trigger, Qt::UniqueConnection);
  }

  connect(ui->btnRestartCore, &QPushButton::clicked, this, &MainWindow::resetCore);

  connect(ui->lineHostname, &QLineEdit::returnPressed, this, [this] {
    if (m_coreProcess.processState() == ProcessState::Stopped)
      startCore();
    else
      m_coreProcess.restart();
  });
  connect(ui->lineHostname, &QLineEdit::textChanged, this, &MainWindow::remoteHostChanged);

  connect(ui->btnSaveServerConfig, &QPushButton::clicked, this, &MainWindow::saveServerConfig);
  connect(ui->btnConfigureServer, &QPushButton::clicked, this, [this] { showConfigureServer(""); });
  connect(ui->btnConfigureClient, &QPushButton::clicked, this, [this] { showConfigureClient(); });
  connect(ui->lblComputerName, &QLabel::linkActivated, this, &MainWindow::openSettings);

  connect(ui->rbModeServer, &QRadioButton::toggled, this, &MainWindow::coreModeToggled);
  connect(ui->rbModeClient, &QRadioButton::toggled, this, &MainWindow::coreModeToggled);


  connect(m_statusBar, &StatusBar::requestShowMyFingerprints, this, &MainWindow::showMyFingerprint);
  connect(m_statusBar, &StatusBar::requestUpdateVersion, this, &MainWindow::openGetNewVersionUrl);
  connect(&m_versionChecker, &VersionChecker::updateFound, m_statusBar, &StatusBar::updateFound);

  connect(m_guiDupeChecker, &QLocalServer::newConnection, this, &MainWindow::showAndActivate);

  connect(ui->btnEditName, &QPushButton::clicked, this, &MainWindow::showHostNameEditor);

  connect(ui->lineEditName, &QLineEdit::editingFinished, this, &MainWindow::setHostName);

  connect(m_networkMonitor, &NetworkMonitor::ipAddressesChanged, this, &MainWindow::updateIpLabel);
  connect(m_networkMonitor, &NetworkMonitor::networkTopologyChanged, this, [this] {
    orbit::discovery::invalidateThunderboltBridgeCache();
    if (m_coreProcess.mode() != CoreMode::Client || !m_browser->isActive())
      return;

    // If the physical interface carrying the active control connection went down
    // (e.g. Thunderbolt cable unplugged), don't wait 5s+ for TCP keepalive timeout:
    // immediately switch to a known LAN/fallback endpoint before restarting Bonjour.
    bool controlInterfaceLost = false;
    QString fastFallbackEndpoint;
    if (m_coreProcess.connectionState() == ConnectionState::Connected && !m_routeLocalAddress.isEmpty()) {
      QHostAddress localAddr(m_routeLocalAddress);
      const auto scope = localAddr.scopeId();
      localAddr.setScopeId({});
      if (!localAddr.isNull() && !localAddr.isLoopback()) {
        bool ifaceAlive = false;
        for (const auto &iface : QNetworkInterface::allInterfaces()) {
          if (!scope.isEmpty() && scope != iface.name() && scope != QString::number(iface.index()))
            continue;
          const bool upAndRunning =
              iface.flags().testFlag(QNetworkInterface::IsUp) && iface.flags().testFlag(QNetworkInterface::IsRunning);
          if (!upAndRunning)
            continue;
          for (const auto &entry : iface.addressEntries()) {
            QHostAddress ip = entry.ip();
            ip.setScopeId({});
            if (ip.isEqual(localAddr, QHostAddress::ConvertV4MappedToIPv4)) {
              ifaceAlive = true;
              break;
            }
          }
          if (ifaceAlive)
            break;
        }
        if (!ifaceAlive) {
          controlInterfaceLost = true;
          const auto selected = ui->lineHostname->text().trimmed();
          const auto servers = m_browser->servers();
          auto server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
            return m_routeFingerprint.isValid() && candidate.matchesFingerprint(m_routeFingerprint.data);
          });
          if (server == servers.cend()) {
            server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
              return candidate.matches(selected) || candidate.address() == m_routeServer;
            });
          }
          if (server != servers.cend()) {
            for (const auto &address : server->addresses) {
#ifdef Q_OS_MACOS
              if (isAwdlAddress(address))
                continue;
#endif
              const QString ep = server->endpoint(address);
              if (ep != m_routeEndpoint && !ep.isEmpty()) {
                fastFallbackEndpoint = ep;
                break;
              }
            }
          }
        }
      }
    }

    m_lastBrowserRefreshTime.restart();
    m_browser->stop();
    m_browser->start();

    if (controlInterfaceLost && !m_startupRoutes) {
      qInfo("active control interface lost (%s); switching immediately to %s",
            qPrintable(m_routeLocalAddress),
            qPrintable(fastFallbackEndpoint.isEmpty() ? QStringLiteral("fallback") : fastFallbackEndpoint));
      if (!fastFallbackEndpoint.isEmpty() && m_routeFingerprint.isValid()) {
        m_routeEndpoint = fastFallbackEndpoint;
        m_lastRouteRestartTime.restart();
        m_coreProcess.setRouteOverride(m_routeEndpoint, m_routeFingerprint.data);
      }
      m_coreProcess.restart();
    }

    if (!m_startupRoutes)
      m_routeChangeTimer->start();
#ifdef Q_OS_MACOS
    if (m_coreProcess.connectionState() != ConnectionState::Connected || controlInterfaceLost) {
      m_awdlDisconnectExpired = false;
      if (m_awdlDisconnectTimer)
        m_awdlDisconnectTimer->start();
      updateAwdlDiscoveryState();
    }
#endif
  });
}

#ifdef Q_OS_MACOS
void MainWindow::onSystemWake()
{
  qInfo("system woke from sleep; refreshing discovery and connection state");
  orbit::discovery::invalidateThunderboltBridgeCache();

  if (m_coreProcess.mode() == CoreMode::Server && m_coreProcess.isStarted()) {
    if (m_advertiser && m_advertiser->isActive()) {
      m_advertiser->stop();
    }
    updateAdvertising();
    return;
  }

  if (m_coreProcess.mode() != CoreMode::Client) {
    return;
  }

  m_routeProbeBackoffMs = 4000;
  m_awdlDisconnectExpired = false;

  if (m_browser && m_browser->isActive()) {
    m_lastBrowserRefreshTime.restart();
    m_browser->stop();
    m_browser->start();
  }

  if (!m_startupRoutes && m_routeChangeTimer) {
    m_routeChangeTimer->start();
  }

  if (m_coreProcess.isStarted() && m_coreProcess.connectionState() != ConnectionState::Connected) {
    if (m_awdlDisconnectTimer) {
      m_awdlDisconnectTimer->start();
    }
    updateAwdlDiscoveryState();

    // Break out of long reconnect backoff immediately if we haven't just restarted.
    const bool recentlyRestarted = m_lastRouteRestartTime.isValid() && m_lastRouteRestartTime.elapsed() < 2000;
    if (!recentlyRestarted) {
      m_lastRouteRestartTime.restart();
      m_coreProcess.restart();
    }
  }

  // Wi-Fi/Bonjour often finishes restoring ~1-2s after wake; run one follow-up probe if still disconnected.
  QTimer::singleShot(1500, this, [this] {
    if (m_coreProcess.mode() == CoreMode::Client && m_coreProcess.isStarted() &&
        m_coreProcess.connectionState() != ConnectionState::Connected) {
      probeServerRoutes();
    }
  });
}
#endif

void MainWindow::toggleLogVisible(bool visible)
{
  // When the main window is hidden e.g. close to tray / minimized), this also triggers the log visibility toggle,
  // but we don't want to hide the log in this case since we would need to un-hide it when the window is shown again.
  if (!isVisible() || isMinimized()) {
    qDebug() << "not toggling log, window not visible";
    return;
  }

  setFixedSize(16777215, 16777215);
  Settings::setValue(Settings::Gui::LogExpanded, visible);
  if (visible) {
    if (m_logDock->isFloating()) {
      adjustSize();
      setFixedSize(size());
    } else {
      QTimer::singleShot(15, this, [&] { resize(m_expandedSize); });
    }
  } else {
    if (!m_logDock->isFloating()) {
      m_expandedSize = geometry().size();
    }
    m_logDock->hide();
    if (!m_logDock->isFloating()) {
      adjustSize();
    }
    setFixedSize(size());
  }
  Settings::setValue(Settings::Gui::WindowGeometry, geometry());
}

void MainWindow::settingsChanged(const QString &key)
{
  if (key == Settings::Log::Level) {
    m_coreProcess.applyLogLevel();
    return;
  }

  if (key == Settings::Core::ComputerName)
    updateComputerName();

  if ((key == Settings::Security::Certificate) || (key == Settings::Security::KeySize) ||
      (key == Settings::Security::TlsEnabled) || (key == Settings::Security::CheckPeers)) {
    if (TlsUtility::isEnabled()) {
      if (!TlsUtility::isCertValid()) {
        qWarning() << tr("invalid certificate, generating a new one");
        TlsUtility::generateCertificate();
      }
      m_fingerprint = {QCryptographicHash::Sha256, TlsUtility::certFingerprint()};
      updateFingerprintButton();
    }
    updateSecurityIcon(m_statusBar->securityIconVisible());
    return;
  }
}

void MainWindow::serverConfigSaving()
{
  m_serverConfig.commit();
}

void MainWindow::trayIconActivated(QSystemTrayIcon::ActivationReason reason)
{
  // a plain click is a Trigger; clicks that do not come from the mouse
  // (accessibility, scripting) are Unknown
  if (reason == QSystemTrayIcon::Context || reason == QSystemTrayIcon::MiddleClick)
    return;
  qDebug() << "menu bar icon clicked, toggling the panel";
  m_panel->toggle();
}

void MainWindow::coreProcessError(CoreProcess::Error error)
{
  if (error == CoreProcess::Error::AddressMissing) {
    QMessageBox::warning(
        this, tr("Address missing"), tr("Please enter the hostname or IP address of the other computer.")
    );
  } else if (error == CoreProcess::Error::StartFailed) {
    show();
    auto message = tr("The Core executable could not be started.\n"
                      "Please check if you have sufficient permissions to run %1.")
                       .arg(kCoreBinName);

    if (Settings::value(Settings::Core::CoreMode) == Settings::CoreMode::Server) {
      const auto mode =
          Settings::value(Settings::Server::ExternalConfigFile).toBool() ? tr("read") : tr("read and write");
      message.append(tr("\nAdditionally, check you are able to %1 the server config file: %2")
                         .arg(mode, Settings::serverConfigFile()));
    }
    QMessageBox::warning(this, kAppName, message);
  }
}

void MainWindow::startCore()
{
  if (m_startupRoutes)
    return;
  // Save current IP state when server starts
  if (m_coreProcess.mode() == CoreMode::Server && Settings::value(Settings::Core::Interface).toString().isEmpty()) {
    m_serverStartIPs = NetworkMonitor::validAddresses();
    m_serverStartSuggestedIP = m_serverStartIPs.isEmpty() ? "" : m_serverStartIPs.first();
  }

  m_actionStartCore->setVisible(false);
  m_actionRestartCore->setVisible(true);
#ifdef Q_OS_MACOS
  m_bluetoothClientWanted = m_coreProcess.mode() == CoreMode::Client;
#endif
  const auto selected = ui->lineHostname->text().trimmed();
  const auto saved = Settings::value(Settings::Client::RoutePeer).toString();
  qInfo("startup route: mode=%d address-set=%d cached=%d cached-host-match=%d",
        int(m_coreProcess.mode()), !selected.isEmpty(), !saved.isEmpty(),
        saved.section(QLatin1Char(10), 0, 0) == selected);
  if (m_coreProcess.mode() == CoreMode::Client && !selected.isEmpty() &&
      saved.section(QLatin1Char('\n'), 0, 0) == selected) {
    const Fingerprint pin{QCryptographicHash::Sha256, QByteArray::fromHex(saved.section(QLatin1Char('\n'), 1).toLatin1())};
    FingerprintDatabase db;
    db.read(Settings::tlsTrustedServersDb());
    qInfo("startup route: valid-pin=%d trusted=%d", pin.isValid(), db.isTrusted(pin));
    if (pin.isValid() && db.isTrusted(pin)) {
      m_routeFingerprint = pin;
      if (selected == kBluetoothEndpoint)
        m_coreProcess.setRouteOverride(kBluetoothEndpoint, pin.data);
#ifdef Q_OS_MACOS
      updateBluetoothRelay();
#endif
      if (bluetoothProximityBlocked()) {
        qInfo("startup route: waiting for Bluetooth proximity");
        updatePanel();
        return;
      }
      m_lateStartupRoute = false;
      m_startupRoutes = std::make_shared<StartupRoutes>();
      updateStatus();
      const std::weak_ptr<StartupRoutes> startup = m_startupRoutes;
      QTimer::singleShot(3000, Qt::PreciseTimer, this, [this, startup] {
        if (const auto round = startup.lock(); round && round == m_startupRoutes)
          finishStartupRoutes();
      });
      QTimer::singleShot(kRouteProbeRoundTimeoutMs, Qt::PreciseTimer, this, [startup] {
        if (const auto round = startup.lock())
          cancelRouteProbes(round->cancels);
      });
      probeStartupRoutes();
      return;
    }
  }
  if (!bluetoothProximityBlocked())
    m_coreProcess.start();
  else
    updatePanel();
}

void MainWindow::stopCore()
{
#ifdef Q_OS_MACOS
  m_bluetoothClientWanted = false;
  updateBluetoothRelay();
#endif
  m_lateStartupRoute = false;
  if (std::exchange(m_startupRoutes, {}))
    updateStatus();
  qDebug() << "stopping core process";
  m_coreProcess.stop();
  m_actionStartCore->setVisible(true);
  m_actionRestartCore->setVisible(false);
}

void MainWindow::clearSettings()
{
  qDebug() << "clearing settings";

  m_networkMonitor->stopMonitoring();

  disconnect(&m_coreProcess, nullptr, this, nullptr);
  disconnect(&m_versionChecker, nullptr, this, nullptr);
  disconnect(m_guiDupeChecker, nullptr, this, nullptr);
  disconnect(m_trayIcon, nullptr, this, nullptr);
  disconnect(m_logDock->toggleViewAction(), nullptr, this, nullptr);

  m_coreProcess.stop();
  m_coreProcess.clearSettings();

  m_saveOnExit = false;
  diagnostic::clearSettings(true);
}

bool MainWindow::saveServerConfig()
{
  QString fileName = QFileDialog::getSaveFileName(this, tr("Save server configuration as..."));

  if (!fileName.isEmpty() && !m_serverConfig.save(fileName)) {
    QMessageBox::warning(this, tr("Save failed"), tr("Could not save server configuration to file."));
    return true;
  }

  return false;
}

void MainWindow::openAboutDialog()
{
  AboutDialog about(this);
  about.exec();
}

void MainWindow::openGetNewVersionUrl() const
{
  QDesktopServices::openUrl(QUrl(kUrlDownload));
}

void MainWindow::openSettings()
{
  auto dialog = SettingsDialog(this, m_serverConfig);

  connect(&dialog, &SettingsDialog::requestRemoveAllSettings, this, &MainWindow::clearSettings, Qt::UniqueConnection);
  if (dialog.exec() == QDialog::Accepted) {
    Settings::save();
    disconnect(&dialog, &SettingsDialog::requestRemoveAllSettings, nullptr, nullptr);

    applyConfig();

    if (m_coreProcess.isStarted()) {
      m_coreProcess.restart();
    }
  }
}

void MainWindow::resetCore()
{
  if (m_coreProcess.processState() == ProcessState::Stopped)
    startCore();
  else
    m_coreProcess.restart();
}

void MainWindow::showMyFingerprint()
{
  FingerprintDialog fingerprintDialog(this, m_fingerprint);
  fingerprintDialog.exec();
}

void MainWindow::coreModeToggled(bool checked)
{
  // this method is called when rbClient or rbServer toggles
  // with both being in the same group one must be turned on if the other is turned off
  // only react to toggle on to avoid calling everything twice when the user switches modes
  if (!checked)
    return;

  Settings::CoreMode mode = Settings::CoreMode::None;

  if (ui->rbModeServer->isChecked())
    mode = Settings::CoreMode::Server;
  if (ui->rbModeClient->isChecked())
    mode = Settings::CoreMode::Client;

  qDebug() << QStringLiteral("change mode to: %1").arg(QVariant::fromValue(mode).toString());

  if (m_coreProcess.isStarted() && m_coreProcess.mode() != mode)
    m_coreProcess.stop();
  m_coreProcess.setMode(mode);

  Settings::setValue(Settings::Core::CoreMode, mode);
  if (mode == Settings::CoreMode::Server && !Settings::value(Settings::Server::ExternalConfig).toBool() &&
      m_serverConfig.ensureServer()) {
    qInfo("placing this computer in the arrangement");
    m_serverConfig.commit();
  }
  Settings::save();

  updateModeControls();
  updatePanel();
}

void MainWindow::updateModeControls()
{
  const auto mode = m_coreProcess.mode();
  const bool isServer = mode == Settings::CoreMode::Server;
  const bool isClient = mode == Settings::CoreMode::Client;

  ui->serverOptions->setVisible(isServer);
  ui->clientOptions->setVisible(isClient);
  ui->lblNoMode->setVisible(!isServer && !isClient);
  toggleCanRunCore(canRunCore());

  ui->lblIpAddresses->setVisible(
      (isClient && !Settings::value(Settings::Core::Interface).toString().isEmpty()) || isServer
  );

  if (ui->lblIpAddresses->isVisible())
    updateNetworkInfo();

  if (isServer || isClient) {
    m_networkMonitor->startMonitoring();
  } else {
    m_networkMonitor->stopMonitoring();
  }

  // a client lists the servers to connect to; a server lists the other
  // servers, to set them as its clients
  if (isClient || isServer)
    m_browser->start();
  else
    m_browser->stop();
  if (!isClient) {
    m_routeProbeTimer->stop();
    m_routeRefreshTimer->stop();
  }
  updateAdvertising();
#ifdef Q_OS_MACOS
  updateBluetoothRelay();
#endif

  updatePanel();

  // no start/stop button: the core starts on its own (see startCoreIfReady)
  ui->btnToggleCore->setVisible(false);
  if (isServer || isClient)
    startCoreIfReady();

  if (isServer || isClient)
    updateModeControlLabels();
}

void MainWindow::updateModeControlLabels()
{
  const bool isServer = m_coreProcess.mode() == CoreMode::Server;
  const bool isStarted = m_coreProcess.isStarted();

  QString startText;
  QString stopText;
  QIcon startIcon;
  QIcon stopIcon;

  if (isServer) {
    startText = tr("Start");
    stopText = tr("Stop");
    startIcon = QIcon::fromTheme(QStringLiteral("system-run"));
    stopIcon = QIcon::fromTheme(QIcon::ThemeIcon::ProcessStop);
  } else {
    startText = tr("Connect");
    stopText = tr("Disconnect");
    startIcon = QIcon::fromTheme(QStringLiteral("network-connect"));
    stopIcon = QIcon::fromTheme(QStringLiteral("network-disconnect"));
  }

  m_actionStartCore->setText(startText);
  m_actionStartCore->setIcon(startIcon);
  m_actionStopCore->setText(stopText);
  m_actionStopCore->setIcon(stopIcon);

  if (isStarted) {
    ui->btnToggleCore->setText(stopText);
    ui->btnToggleCore->setIcon(stopIcon);
  } else {
    ui->btnToggleCore->setText(startText);
    ui->btnToggleCore->setIcon(startIcon);
  }
}

void MainWindow::updateSecurityIcon(bool visible)
{
  m_statusBar->setSecurityIconVisible(visible);
  if (!visible)
    return;
  m_statusBar->setSecurityIcon(TlsUtility::isEnabled());
}

void MainWindow::updateNetworkInfo()
{
  const auto mode = m_coreProcess.mode();
  if (mode == CoreMode::None) {
    return;
  }

  if (mode == CoreMode::Server)
    updateIpLabel(NetworkMonitor::validAddresses());
  else
    updateIpLabel({Settings::value(Settings::Core::Interface).toString()});
}

void MainWindow::serverConnectionConfigureClient(const QString &clientName)
{
  m_serverConfigDialogVisible = true;
  ServerConfigDialog dialog(this, m_serverConfig);
  if (dialog.addClient(clientName) && dialog.exec() == QDialog::Accepted) {
    m_coreProcess.restart();
  }
  m_serverConfigDialogVisible = false;
}

//////////////////////////////////////////////////////////////////////////////
// End slots
//////////////////////////////////////////////////////////////////////////////

void MainWindow::open()
{
  // Orbit lives in the menu bar: its panel holds the whole interface, this
  // window is never shown (macOS hides it after this function ends)
  QTimer::singleShot(1, this, &MainWindow::hide);
  updatePanel();

  // if a critical error was shown just before the main window (i.e. on app
  // load), it will be hidden behind the main window. therefore we need to raise
  // it up in front of the main window.
  // HACK: because the `onShown` event happens just as the window is shown, the
  // message box has a chance of being raised under the main window. to solve
  // this we delay the error dialog raise by a split second. this seems a bit
  // hacky and fragile, so maybe there's a better approach.
  const auto kCriticalDialogDelay = 100;
  QTimer::singleShot(kCriticalDialogDelay, this, &messages::raiseCriticalDialog);

  // Orbit has no update server, so it never checks for new versions

  if (Settings::value(Settings::Gui::AutoStartCore).toBool()) {
    if (ui->rbModeClient->isChecked() && ui->lineHostname->text().isEmpty())
      return;
    startCore();
  }
}

void MainWindow::createMenuBar()
{
  m_menuFile->addAction(m_actionStartCore);
  m_menuFile->addAction(m_actionRestartCore);
  m_menuFile->addAction(m_actionStopCore);
  m_menuFile->addSeparator();
  m_menuFile->addAction(m_actionQuit);

  m_menuEdit->addAction(m_actionSettings);

  m_menuHelp->addAction(m_actionAbout);
  m_menuHelp->addAction(m_actionShowHelp);

  auto menuBar = new QMenuBar(this);
  menuBar->addMenu(m_menuFile);
  menuBar->addMenu(m_menuEdit);
  menuBar->addMenu(m_menuHelp);

  setMenuBar(menuBar);
}

void MainWindow::setupTrayIcon()
{
  // no menu: clicking the menu bar icon opens the panel (trayIconActivated).
  // On macOS the panel has its own menu bar icon (OrbitPanel::installStatusItem).
  if (deskflow::platform::isMac())
    return;
  setTrayIcon();
  m_trayIcon->show();
}

void MainWindow::applyConfig()
{
  if (Settings::value(Settings::Gui::ShowVersionInTitle).toBool()) {
    setWindowTitle(QStringLiteral("%1 - %2").arg(kAppName, kDisplayVersion));
  } else {
    setWindowTitle(kAppName);
  }

  if (const auto host = Settings::value(Settings::Client::RemoteHost).toString(); !host.isEmpty())
    ui->lineHostname->setText(host);

  updateFingerprintButton();
  setTrayIcon();

  if (const auto ip = Settings::value(Settings::Core::Interface).toString(); !ip.isEmpty()) {
    m_serverStartIPs = {ip};
    m_serverStartSuggestedIP = ip;
  }

  coreModeToggled(true);
}

void MainWindow::saveSettings() const
{
  if (ui->rbModeClient->isChecked()) {
    Settings::setValue(Settings::Core::CoreMode, Settings::CoreMode::Client);
  } else if (ui->rbModeServer->isChecked()) {
    Settings::setValue(Settings::Core::CoreMode, Settings::CoreMode::Server);
  }
  if (!ui->lineHostname->text().isEmpty())
    Settings::setValue(Settings::Client::RemoteHost, ui->lineHostname->text());
  Settings::save();
}

void MainWindow::setTrayIcon()
{
  static const auto fallbackPath = QStringLiteral(":/icons/%1-%2/apps/64/%3");

  QString themeIcon = kRevFqdnName;
  // macOS: the panel draws its own menu bar icon
  if (deskflow::platform::isMac())
    return;
  if (!Settings::value(Settings::Gui::SymbolicTrayIcon).toBool()) {
    if (deskflow::platform::isMac())
      m_trayIcon->setIcon(QIcon::fromTheme(themeIcon));
    else
      m_trayIcon->setIcon(QIcon(fallbackPath.arg(kAppId, QStringLiteral("dark"), themeIcon)));
    return;
  }

  themeIcon.append(QStringLiteral("-symbolic"));

  if (deskflow::platform::isWindows()) {
    QSettings settings(
        QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"),
        QSettings::NativeFormat
    );
    const QString theme = settings.value(QStringLiteral("SystemUsesLightTheme"), 1).toBool() ? QStringLiteral("light")
                                                                                             : QStringLiteral("dark");
    m_trayIcon->setIcon(QIcon(fallbackPath.arg(kAppId, theme, themeIcon)));
    return;
  }

  auto icon = QIcon::fromTheme(themeIcon, QIcon(fallbackPath.arg(kAppId, iconMode(), themeIcon)));
  icon.setIsMask(true);
  m_trayIcon->setIcon(icon);
}

void MainWindow::handleLogLine(const QString &line)
{
  m_logDock->appendLine(line);
}

void MainWindow::handleUnrecognisedClient(const QString &clientName)
{
  if (m_ignoredClients.contains(clientName)) {
    qDebug("ignoring %s:", qPrintable(clientName));
    return;
  }

  if (m_newClientPromptShowing || m_serverConfigDialogVisible)
    return;

  if (Settings::value(Settings::Server::ExternalConfig).toBool())
    return;

  if (m_serverConfig.isFull() || m_serverConfig.computerExists(clientName))
    return;

  // a new computer appears in the arrangement as soon as it connects: add it
  // next to the server, then reload the server's config so it is accepted
  // when it tries again (the other clients stay connected)
  qInfo().noquote() << "adding new client" << clientName << "next to the server";
  m_serverConfig.addClient(clientName);
  Settings::setValue(Settings::Computer::Name.arg(clientName), clientName);
  m_serverConfig.commit();
  Settings::save();
  updatePanel();
  m_coreProcess.reloadConfig();
}

void MainWindow::handleConnectionRefused(deskflow::core::ConnectionRefusal reason)
{
  if (reason != deskflow::core::ConnectionRefusal::AlreadyConnected)
    return;

  if (!isVisible() || m_clientErrorVisible)
    return;

  m_clientErrorVisible = true;
  showAndActivate();

  const auto address = Settings::value(Settings::Client::RemoteHost).toString();
  QMessageBox::warning(
      this, tr("%1 Connection Error").arg(kAppName),
      tr("<p>Failed to connect to the server '%1'.</p>"
         "<p>A Client with your name is already connected to the server.</p>"
         "Please ensure that you're using a unique name and that only a "
         "single instance of the client process is running.</p>")
          .arg(address)
  );

  m_clientErrorVisible = false;
}

void MainWindow::handleMissingKeyboardLayouts(const QString &layouts)
{
  if (Settings::value(Settings::Gui::IgnoreMissingKeyboardLayouts).toBool())
    return;

  QMessageBox msgBox(this);
  msgBox.setIcon(QMessageBox::Warning);
  msgBox.setWindowTitle(tr("Missing Keyboard Layouts"));
  msgBox.setText(tr("<p>Keyboard layout support requires matching layouts on all computers. "
                    "The following layouts from the other computer are not installed on this computer:</p>"
                    "<p><b>%1</b></p>"
                    "<p>Please install them to enable support for these layouts.</p>")
                     .arg(layouts));

  auto *checkBox = new QCheckBox(tr("Don't show this again"), &msgBox);
  msgBox.setCheckBox(checkBox);
  msgBox.exec();

  if (checkBox->isChecked()) {
    Settings::setValue(Settings::Gui::IgnoreMissingKeyboardLayouts, true);
  }
}

void MainWindow::handlePeerFingerprint(const QString &fingerprint)
{
  // "<fingerprint> <computer name>"; peers with an older certificate send
  // no name
  const auto separator = fingerprint.indexOf(' ');
  const auto sha256Text = QString(fingerprint.left(separator)).remove(':');
  const auto peerName = separator < 0 ? QString() : fingerprint.mid(separator + 1).trimmed();
  const Fingerprint sha256 = {QCryptographicHash::Sha256, QByteArray::fromHex(sha256Text.toLatin1())};

  const bool isClient = m_coreProcess.mode() == CoreMode::Client;
  if ((isClient && m_checkedServers.contains(sha256Text)) || (!isClient && m_checkedClients.contains(sha256Text))) {
    qDebug("ignoring fingerprint, already handled");
    return;
  }

  FingerprintDatabase db;
  db.read(trustedFingerprintDatabase());

  if (db.isTrusted(sha256)) {
    if (isClient && !m_routeFingerprint.isValid()) {
      m_routeFingerprint = sha256;
#ifdef Q_OS_MACOS
      updateBluetoothRelay();
#endif
      Settings::setValue(Settings::Client::RoutePeer,
                         ui->lineHostname->text().trimmed() + QLatin1Char('\n') + sha256Text);
    }
    qDebug("fingerprint is trusted");
    return;
  }

  if (isClient) {
    m_checkedServers.append(sha256Text);
    m_coreProcess.stop();
  } else {
    m_checkedClients.append(sha256Text);
  }

  if (!askToTrustPeer(isClient, peerName)) {
    qInfo().noquote() << (isClient ? "connection to server refused:" : "client refused:")
                      << (peerName.isEmpty() ? sha256Text : peerName);
    return;
  }

  db.addTrusted(sha256);
  if (!db.write(trustedFingerprintDatabase())) {
    qCritical().noquote() << "unable to write fingerprint to db:" << trustedFingerprintDatabase();
    m_coreProcess.stop();
    return;
  }
  if (isClient) {
    m_checkedServers.removeAll(sha256Text);
    m_coreProcess.start();
  } else {
    m_checkedClients.removeAll(sha256Text);
  }
}

bool MainWindow::askToTrustPeer(bool isClient, const QString &peerName)
{
  // a server is known by the name it was picked by when its certificate
  // carries none
  auto name = peerName;
  if (name.isEmpty() && isClient && m_serverPicker != nullptr)
    name = m_serverPicker->currentText();
  if (name.isEmpty() && isClient)
    name = Settings::value(Settings::Client::RemoteHost).toString();

  QMessageBox box(this);
  box.setIcon(QMessageBox::Question);
  box.setWindowTitle(kAppName);
  QPushButton *yes = nullptr;
  if (isClient) {
    box.setText(name.isEmpty() ? tr("Connect to this server?") : tr("Connect to %1?").arg(name));
    yes = box.addButton(tr("Yes"), QMessageBox::AcceptRole);
    box.setDefaultButton(yes);
    box.setEscapeButton(box.addButton(tr("No"), QMessageBox::RejectRole));
  } else {
    box.setText(
        name.isEmpty() ? tr("A computer is trying to connect") : tr("%1 is trying to connect").arg(name)
    );
    yes = box.addButton(tr("Accept"), QMessageBox::AcceptRole);
    box.setDefaultButton(yes);
    box.setEscapeButton(box.addButton(tr("Refuse"), QMessageBox::RejectRole));
  }

#ifdef Q_OS_MACOS
  forceAppActive();
#endif
  box.raise();
  box.activateWindow();
  box.exec();
  return box.clickedButton() == yes;
}

bool MainWindow::maybeHideToTray()
{
  if (!Settings::value(Settings::Gui::CloseToTray).toBool()) {
    return false;
  }

  if (Settings::value(Settings::Gui::CloseReminder).toBool()) {
    messages::showCloseReminder(this);
    Settings::setValue(Settings::Gui::CloseReminder, false);
  }
  Settings::setValue(Settings::Gui::WindowGeometry, geometry());
  qDebug() << "hiding to tray";
  hide();
  return true;
}

void MainWindow::quit()
{
  m_quitting = true;
  if (m_panel)
    m_panel->hide();
  close();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
  // Only closing the window hides it to the tray. Explicit quits also
  // generate spontaneous close events through macOS termination.
  if (event->spontaneous() && !m_quitting && isVisible() && maybeHideToTray()) {
    event->ignore();
    return;
  }

  if (m_saveOnExit) {
    Settings::setValue(Settings::Gui::WindowGeometry, geometry());
    bool resumeOnLaunch = m_coreProcess.isStarted();
#ifdef Q_OS_MACOS
    resumeOnLaunch = resumeOnLaunch || (m_bluetoothClientWanted && bluetoothProximityBlocked());
#endif
    Settings::setValue(Settings::Gui::AutoStartCore, resumeOnLaunch);
  }
  qDebug() << "quitting application";

  // any connected dock view acitons will be triggered
  // disconnect them before accepting the event
  disconnect(m_logDock->toggleViewAction(), &QAction::toggled, nullptr, nullptr);

  event->accept();
  QApplication::quit();
}

void MainWindow::showFirstConnectedMessage()
{
  if (Settings::value(Settings::Gui::ShownFirstConnectedMessage).toBool())
    return;
  Settings::setValue(Settings::Gui::ShownFirstConnectedMessage, true);
  messages::showFirstConnectedMessage(this);
}

void MainWindow::updateStatus()
{
  if (m_startupRoutes) {
    m_statusBar->showSelectingRoute();
    return;
  }
  using enum ProcessState;
  const auto connection = m_coreProcess.connectionState();
  const auto process = m_coreProcess.processState();
  const bool isServer = (m_coreProcess.mode() == CoreMode::Server);
  if (process == Stopped || process == Started) {
    updateNetworkInfo();
    ui->btnEditName->setVisible(process == Stopped);
  }
  m_statusBar->setStatus(connection, process, isServer);
  if (isServer && process == Started && m_clientConnectingTimer->isActive())
    m_statusBar->showServerConnecting();
}

void MainWindow::coreProcessStateChanged(ProcessState state)
{
  using enum ProcessState;
  updateStatus();
  updateAdvertising();
#ifdef Q_OS_MACOS
  updateBluetoothRelay();
#endif
  updatePanel();
  if (state == Stopped || state == Stopping)
    m_routeRefreshTimer->stop();
  if (state == Stopped) {
    m_routeProbeTimer->stop();
    tryAutoStart();
  } else if (state == Started && m_coreProcess.mode() == CoreMode::Client &&
             m_coreProcess.connectionState() != ConnectionState::Connected) {
    m_routeChangeTimer->start(0);
  }
  // the computer set as client connects to this new server
  if (state == Started && m_expectingClient && m_coreProcess.mode() == CoreMode::Server)
    showClientConnecting(kSetAsClientConnectTime);
  if (state == Started)
    m_expectingClient = false;
  if (state == Started) {
    qDebug() << "recording that core has started";
    Settings::setValue(Settings::Gui::AutoStartCore, true);
  }

  if (state == Started || state == Starting || state == RetryPending) {
    disconnect(ui->btnToggleCore, &QPushButton::clicked, m_actionStartCore, &QAction::trigger);
    connect(ui->btnToggleCore, &QPushButton::clicked, m_actionStopCore, &QAction::trigger, Qt::UniqueConnection);

    ui->btnRestartCore->setEnabled(true);
    m_actionStartCore->setVisible(false);
    m_actionRestartCore->setVisible(true);
    m_actionStopCore->setEnabled(true);

    if (state == Starting) {
      saveSettings();
    }

  } else {
    disconnect(ui->btnToggleCore, &QPushButton::clicked, m_actionStopCore, &QAction::trigger);
    connect(ui->btnToggleCore, &QPushButton::clicked, m_actionStartCore, &QAction::trigger, Qt::UniqueConnection);

    ui->btnRestartCore->setEnabled(canRunCore()); // restart also starts a stopped core
    m_actionStartCore->setVisible(true);
    m_actionRestartCore->setVisible(false);
    m_actionStopCore->setEnabled(false);
  }
  updateModeControlLabels();
}

void MainWindow::coreConnectionStateChanged(ConnectionState state)
{
#ifdef Q_OS_MACOS
  updateBluetoothRelay();
#endif
  qDebug() << "core connection state changed:" << static_cast<int>(state);

  updateStatus();

  // always assume connection is not secure when connection changes
  // to anything except connected. the only way the padlock shows is
  // when the correct TLS version string is detected.
  if (state != ConnectionState::Connected) {
    m_routeRefreshTimer->stop();
    m_leadingRouteEndpoint.clear();
    m_leadingRouteRounds = 0;
    m_handoffRouteEndpoint.clear();
    m_routePeerAddress.clear();
    m_dataChannelEndpoint.clear();
#ifdef Q_OS_MACOS
    m_activeWifiUnstable = false;
    m_stableWifiRounds = 0;
    if (m_coreProcess.mode() == CoreMode::Client) {
      m_awdlDisconnectExpired = false;
      if (m_awdlDisconnectTimer)
        m_awdlDisconnectTimer->start();
    }
    updateAwdlDiscoveryState();
#endif
    secureSocket(false);
    if (m_coreProcess.mode() == CoreMode::Client && m_coreProcess.processState() == ProcessState::Started)
      m_routeChangeTimer->start(0);
  } else {
    m_routeProbeTimer->stop();
    m_routeProbeBackoffMs = 4000;
    if (m_coreProcess.mode() == CoreMode::Client) {
      m_routeRefreshTimer->start();
      if (m_routeFingerprint.isValid())
        saveLastRoute(m_routeLocalAddress, m_routePeerAddress, m_routeEndpoint, m_routeFingerprint.data);
    }
#ifdef Q_OS_MACOS
    m_awdlDisconnectExpired = false;
    if (m_awdlDisconnectTimer)
      m_awdlDisconnectTimer->stop();
    updateAwdlDiscoveryState();
#endif
    if (std::exchange(m_lateStartupRoute, false))
      m_routeChangeTimer->start(150);
    if (isVisible())
      showFirstConnectedMessage();
  }
}

void MainWindow::updateFingerprintButton()
{
  m_statusBar->setBtnFingerprintVisible(TlsUtility::isEnabled() && !m_fingerprint.data.isEmpty());
}

void MainWindow::hide()
{
#ifdef Q_OS_MACOS
  macOSNativeHide();
#else
  QMainWindow::hide();
#endif
  m_actionRestore->setVisible(true);
  m_actionMinimize->setVisible(false);
}

void MainWindow::changeEvent(QEvent *e)
{
  QMainWindow::changeEvent(e);
  if (e->type() == QEvent::PaletteChange) {
    updateIconTheme();
    updateConfigureButtons();
    setWindowIcon(QIcon::fromTheme(kRevFqdnName));
    setTrayIcon();
  } else if (e->type() == QEvent::LanguageChange) {
    ui->retranslateUi(this);
    updateConfigureButtons();
    updateServerPicker();
    updateModeControlLabels();
    updateNetworkInfo();
    updateStatus();
    serverClientsChanged({});
    updateText();
  }
}

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
  if (obj != ui->lineEditName || event->type() != QEvent::KeyPress)
    return false;
  if (const auto keyEvent = static_cast<QKeyEvent *>(event); keyEvent->key() != Qt::Key_Escape)
    return false;
  ui->lineEditName->hide();
  ui->lblComputerName->show();
  ui->btnEditName->show();
  ui->lineEditName->setText(Settings::value(Settings::Core::ComputerName).toString());
  toggleCanRunCore(canRunCore());
  return true;
}

void MainWindow::updateText()
{
  m_menuFile->setTitle(tr("&File"));
  m_menuEdit->setTitle(tr("&Edit"));
  m_menuView->setTitle(tr("&View"));
  m_menuHelp->setTitle(tr("&Help"));

  m_actionMinimize->setText(tr("&Minimize to tray"));
  m_actionQuit->setText(tr("&Quit"));
  m_actionTrayQuit->setText(tr("&Quit"));
  //: %1 will be the replaced with the appname
  m_actionRestore->setText(tr("&Open %1").arg(kAppName));
  m_actionSettings->setText(tr("&Preferences"));
  m_actionStartCore->setText(tr("&Start"));
  m_actionRestartCore->setText(tr("Rest&art"));
  m_actionStopCore->setText(tr("S&top"));
  //: %1 will be the replaced with the appname
  m_actionAbout->setText(tr("About %1...").arg(kAppName));

  m_actionShowHelp->setText(tr("View &Help"));

  //: start / restart core shortcut
  m_actionStartCore->setShortcut(QKeySequence(tr("Ctrl+S")));
  m_actionRestartCore->setShortcut(QKeySequence(tr("Ctrl+S")));

  //: stop core shortcut
  m_actionStopCore->setShortcut(QKeySequence(tr("Ctrl+T")));

  if (deskflow::platform::isWindows()) {
    //: Quit shortcut
    m_actionQuit->setShortcut(QKeySequence(tr("Ctrl+Q")));
    m_actionTrayQuit->setShortcut(QKeySequence(tr("Ctrl+Q")));
  }
}

void MainWindow::showConfigureServer(const QString &message)
{
  ServerConfigDialog dialog(this, serverConfig());
  dialog.message(message);
  if ((dialog.exec() == QDialog::Accepted) && m_coreProcess.isStarted()) {
    m_coreProcess.restart();
  }
}

void MainWindow::showConfigureClient()
{
  ClientConfigDialog dialog(this);
  if ((dialog.exec() == QDialog::Accepted) && m_coreProcess.isStarted()) {
    m_coreProcess.restart();
  }
}

void MainWindow::secureSocket(bool secureSocket)
{
  m_secureSocket = secureSocket;
  updateSecurityIcon(m_statusBar->securityIconVisible());
}

void MainWindow::updateComputerName()
{
  const auto computerName = Settings::value(Settings::Core::ComputerName).toString();
  ui->lblComputerName->setText(computerName);
  ui->lineEditName->setText(computerName);
  m_serverConfig.updateServerName();
}

void MainWindow::showAndActivate()
{
  // the menu bar panel stands in for this window
  if (m_panel) {
    m_panel->show();
    return;
  }
  const auto wasVisible = isVisible();
#ifdef Q_OS_MACOS
  forceAppActive();
#endif
  showNormal();
  raise();
  activateWindow();
  m_actionRestore->setVisible(false);
  m_actionMinimize->setVisible(true);
  if (!wasVisible)
    restoreWindow();
}

void MainWindow::showHostNameEditor()
{
  ui->lineEditName->show();
  ui->lblComputerName->hide();
  ui->btnEditName->hide();
  toggleCanRunCore(false);
  ui->lineEditName->setFocus();
}

void MainWindow::setHostName()
{
  ui->lineEditName->hide();
  ui->lblComputerName->show();
  ui->btnEditName->show();
  toggleCanRunCore(canRunCore());

  QString text = ui->lineEditName->text();
  const auto computerName = Settings::value(Settings::Core::ComputerName).toString();

  if (text == computerName)
    return;

  const bool isServer = ui->rbModeServer->isChecked();
  bool existingComputer = false;
  if (isServer)
    existingComputer = serverConfig().computerExists(text);

  if (!ui->lineEditName->hasAcceptableInput() || text.isEmpty() || existingComputer) {
    blockSignals(true);
    ui->lineEditName->setText(computerName);
    blockSignals(false);

    const auto title = tr("Invalid Computer Name");
    QString body;
    if (existingComputer) {
      body = tr("Computer name already exists");
    } else {
      body =
          tr("The name you have chosen is invalid.\n\n"
             "Valid names:\n"
             "• Use letters and numbers\n"
             "• May also use _ or -\n"
             "• Are between 1 and 255 characters");
    }
    QMessageBox::information(this, title, body);
    return;
  }

  ui->lblComputerName->setText(ui->lineEditName->text());
  Settings::setValue(Settings::Core::ComputerName, ui->lineEditName->text());
  if (isServer)
    serverConfig().updateServerName();
  applyConfig();
}

QString MainWindow::trustedFingerprintDatabase() const
{
  const bool isClient = m_coreProcess.mode() == CoreMode::Client;
  return isClient ? Settings::tlsTrustedServersDb() : Settings::tlsTrustedClientsDb();
}

bool MainWindow::generateCertificate()
{
  const auto certificate = Settings::value(Settings::Security::Certificate).toString();
  if (!QFile::exists(certificate) && !TlsUtility::generateCertificate()) {
    return false;
  }

  m_fingerprint = {QCryptographicHash::Sha256, TlsUtility::certFingerprint()};
  updateFingerprintButton();
  return true;
}

void MainWindow::serverClientsChanged(const QStringList &clients)
{
  // one more client: the one that was connecting is connected
  if (clients.size() > m_connectedClients.size())
    m_clientConnectingTimer->stop();
  m_connectedClients = clients;
  updatePanel();
  if (m_coreProcess.mode() != CoreMode::Server || !m_coreProcess.isStarted())
    return;
  if (m_clientConnectingTimer->isActive())
    m_statusBar->showServerConnecting();
  else
    m_statusBar->setServerClients(clients);
}

void MainWindow::showClientConnecting(int ms)
{
  if (m_coreProcess.mode() != CoreMode::Server || !m_coreProcess.isStarted())
    return;
  if (!m_clientConnectingTimer->isActive() || m_clientConnectingTimer->remainingTime() < ms)
    m_clientConnectingTimer->start(ms);
  m_statusBar->showServerConnecting();
}

void MainWindow::clientConnectingEnded()
{
  if (m_coreProcess.mode() != CoreMode::Server || !m_coreProcess.isStarted())
    return;
  m_statusBar->setServerClients(m_connectedClients);
}

void MainWindow::daemonIpcClientConnectionFailed()
{
  if (deskflow::gui::messages::showDaemonOffline(this)) {
    m_coreProcess.retryDaemon();
  }
}

void MainWindow::toggleCanRunCore(bool enableButtons)
{
  const bool isStarted = m_coreProcess.isStarted();
  ui->btnToggleCore->setEnabled(enableButtons);
  ui->btnRestartCore->setEnabled(enableButtons);
  m_actionStartCore->setEnabled(enableButtons);
  m_actionStopCore->setEnabled(enableButtons && isStarted);
}

void MainWindow::updateConfigureButtons()
{
  // icon-only gear buttons (the text comes back on retranslate)
  const auto icon = orbit::icons::gear(palette().color(QPalette::ButtonText));
  for (auto *button : {ui->btnConfigureServer, ui->btnConfigureClient}) {
    button->setIcon(icon);
    button->setIconSize(QSize(18, 18));
    button->setText(QString());
    button->setFixedSize(32, 32);
  }
  ui->btnConfigureServer->setToolTip(tr("Configure server"));
  ui->btnConfigureClient->setToolTip(tr("Configure client"));
}

#ifdef Q_OS_MACOS
void MainWindow::updateAwdlRelay(const QStringList &arguments)
{
  if (!m_awdlRelay) {
    if (arguments.isEmpty())
      return;
    m_awdlRelay = new QProcess(this);
    m_awdlRelay->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_awdlRelay, &QProcess::readyRead, this, [this] {
      while (m_awdlRelay->canReadLine()) {
        const auto line = m_awdlRelay->readLine().trimmed();
        qInfo().noquote() << line;
        if ((line == "Orbit AWDL ready: 24822" || line == "Orbit AWDL ready: 24823") &&
            ++m_awdlListenersReady == 2) {
          if (m_startupRoutes)
            probeStartupRoutes();
          else if (m_coreProcess.mode() == CoreMode::Client) {
            m_routeChangeTimer->start(0);
            publishDataRoutes();
          }
        }
      }
    });
    connect(m_awdlRelay, &QProcess::finished, this, [this] { m_awdlListenersReady = 0; });
  }
  if (arguments == m_awdlArguments && m_awdlRelay->state() != QProcess::NotRunning)
    return;
  if (m_awdlRelay->state() != QProcess::NotRunning) {
    m_awdlRelay->kill();
    m_awdlRelay->waitForFinished(1000);
  }
  m_awdlArguments = arguments;
  m_awdlListenersReady = 0;
  if (!arguments.isEmpty())
    m_awdlRelay->start(QCoreApplication::applicationDirPath() + QStringLiteral("/orbit-ble-relay"), arguments);
}

bool MainWindow::prepareAwdlRoute(const QString &address)
{
  QHostAddress host(address);
  bool numeric = false;
  const auto index = host.scopeId().toInt(&numeric);
  if (numeric)
    host.setScopeId(QNetworkInterface::interfaceFromIndex(index).name());
  updateAwdlRelay({QStringLiteral("awdl-connect"), host.toString()});
  return m_awdlListenersReady == 2;
}

QString MainWindow::activeClientRouteKind() const
{
  if (m_coreProcess.mode() != CoreMode::Client || m_coreProcess.connectionState() != ConnectionState::Connected)
    return {};
  const auto peer = QHostAddress(m_routePeerAddress);
  const auto localRaw = QHostAddress(m_routeLocalAddress);
  if (localRaw.isLoopback() &&
      (peer.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4) ||
       m_routeEndpoint == kBluetoothEndpoint)) {
    return QStringLiteral("Bluetooth");
  }
  auto local = localRaw;
  const auto scope = local.scopeId();
  local.setScopeId({});
  if (local.isNull())
    return {};
  if (local == QHostAddress::LocalHostIPv6 && m_routeEndpoint == kAwdlEndpoint)
    return QStringLiteral("AWDL");
  for (const auto &interface : QNetworkInterface::allInterfaces()) {
    if (!scope.isEmpty() && scope != interface.name() && scope != QString::number(interface.index()))
      continue;
    if (!std::ranges::any_of(interface.addressEntries(), [&](const auto &entry) {
          auto ifaceIp = entry.ip();
          ifaceIp.setScopeId({});
          return ifaceIp.isEqual(local, QHostAddress::ConvertV4MappedToIPv4);
        }))
      continue;
    if (orbit::discovery::isThunderboltBridgeInterface(interface.name()))
      return QStringLiteral("Thunderbolt");
    if (interface.name().startsWith(QStringLiteral("awdl")))
      return QStringLiteral("AWDL");
    if (interface.type() == QNetworkInterface::Ethernet)
      return QStringLiteral("Ethernet");
    if (interface.type() == QNetworkInterface::Wifi)
      return QStringLiteral("WiFi");
    return interface.name();
  }
  return {};
}

void MainWindow::publishDataRoutes()
{
  if (m_coreProcess.mode() != CoreMode::Client || m_coreProcess.connectionState() != ConnectionState::Connected) {
    return;
  }

  // Strict data-channel priority: Thunderbolt -> AWDL -> LAN -> Bluetooth
  QStringList thunderbolt;
  QStringList awdl;
  QStringList lan;
  QStringList bluetooth;

  auto addUnique = [](QStringList &bucket, const QString &ep) {
    if (!ep.isEmpty() && !bucket.contains(ep)) {
      bucket.append(ep);
    }
  };

  auto isThunderboltAddress = [](const QString &address) -> bool {
    const QHostAddress host(address);
    if (!host.scopeId().isEmpty()) {
      bool numeric = false;
      const int idx = host.scopeId().toInt(&numeric);
      const QString ifName = numeric ? QNetworkInterface::interfaceFromIndex(idx).name() : host.scopeId();
      if (orbit::discovery::isThunderboltBridgeInterface(ifName)) {
        return true;
      }
    }
    QHostAddress clean = host;
    clean.setScopeId({});
    for (const auto &iface : QNetworkInterface::allInterfaces()) {
      if (!orbit::discovery::isThunderboltBridgeInterface(iface.name())) {
        continue;
      }
      for (const auto &entry : iface.addressEntries()) {
        if (entry.ip().protocol() == clean.protocol() && entry.prefixLength() > 0 &&
            clean.isInSubnet(entry.ip(), entry.prefixLength())) {
          return true;
        }
      }
    }
    return false;
  };

  const QString activeKind = activeClientRouteKind();
  if (!m_routeEndpoint.isEmpty()) {
    if (activeKind == QStringLiteral("Thunderbolt")) {
      addUnique(thunderbolt, m_routeEndpoint);
    } else if (activeKind == QStringLiteral("AWDL")) {
      addUnique(awdl, m_routeEndpoint);
    } else if (activeKind == QStringLiteral("Bluetooth")) {
      addUnique(bluetooth, m_routeEndpoint);
    } else if (!activeKind.isEmpty()) {
      addUnique(lan, m_routeEndpoint);
    }
  }

  if (m_browser) {
    const auto selected = ui->lineHostname->text().trimmed();
    const auto servers = m_browser->servers();
    auto server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
      return m_routeFingerprint.isValid() && candidate.matchesFingerprint(m_routeFingerprint.data);
    });
    if (server == servers.cend()) {
      server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
        return candidate.matches(selected) || candidate.address() == m_routeServer;
      });
    }
    if (server != servers.cend()) {
      for (const auto &address : server->addresses) {
#ifdef Q_OS_MACOS
        if (isAwdlAddress(address)) {
          if (prepareAwdlRoute(address)) {
            addUnique(awdl, kAwdlEndpoint);
          }
          continue;
        }
#endif
        const QString ep = server->endpoint(address);
        if (isThunderboltAddress(address)) {
          addUnique(thunderbolt, ep);
        } else {
          addUnique(lan, ep);
        }
      }
    }
  }

  if (bluetoothRouteRtt()) {
    addUnique(bluetooth, kBluetoothEndpoint);
  }

  QStringList ordered;
  for (const auto *bucket : {&thunderbolt, &awdl, &lan, &bluetooth}) {
    for (const auto &ep : *bucket) {
      if (!ordered.contains(ep)) {
        ordered.append(ep);
      }
    }
  }

  if (!ordered.isEmpty()) {
    m_coreProcess.sendDataRoutes(ordered);
  }
}

void MainWindow::updateAwdlDiscoveryState()
{
  if (!m_browser)
    return;
  bool needAwdl = true;
  bool onThunderbolt = false;
  if (m_coreProcess.mode() == CoreMode::Client && !m_startupRoutes) {
    if (m_coreProcess.connectionState() == ConnectionState::Connected) {
      const auto kind = activeClientRouteKind();
      onThunderbolt = (kind == QStringLiteral("Thunderbolt"));
      if (onThunderbolt || kind == QStringLiteral("Ethernet")) {
        needAwdl = false;
      } else if (kind == QStringLiteral("WiFi") && !m_activeWifiUnstable && !m_bulkTransferActive &&
                 !(m_awdlBulkCooldownTimer && m_awdlBulkCooldownTimer->isActive())) {
        needAwdl = false;
      }
    } else if (m_awdlDisconnectExpired) {
      needAwdl = false;
    }
  }
  m_browser->setAwdlEnabled(needAwdl);
  if (!needAwdl && !m_awdlArguments.isEmpty() && m_awdlArguments.first() == QStringLiteral("awdl-connect")) {
    updateAwdlRelay({});
  }
  if (m_routeRefreshTimer && m_coreProcess.mode() == CoreMode::Client &&
      m_coreProcess.connectionState() == ConnectionState::Connected) {
    if (onThunderbolt)
      m_routeRefreshTimer->stop();
    else if (!m_routeRefreshTimer->isActive())
      m_routeRefreshTimer->start();
  }
  publishDataRoutes();
}
#endif

void MainWindow::updateAdvertising()
{
  const bool serving =
      m_coreProcess.mode() == CoreMode::Server && m_coreProcess.processState() == ProcessState::Started;
  if (!serving) {
    m_advertiser->stop();
    m_remoteListener->stop();
#ifdef Q_OS_MACOS
    if (!m_awdlArguments.isEmpty() && m_awdlArguments.first() == QStringLiteral("awdl-listen"))
      updateAwdlRelay({});
#endif
    return;
  }
  if (!m_advertiser->isActive()) {
    const auto name = Settings::value(Settings::Core::ComputerName).toString();
    const auto port = static_cast<quint16>(Settings::value(Settings::Core::Port).toInt());
    // other Orbits can ask this server to become their client
    if (!m_remoteListener->isListening() && generateCertificate())
      m_remoteListener->start(
          orbit::remote::controlPort(port), Settings::value(Settings::Security::Certificate).toString()
      );
#ifdef Q_OS_MACOS
    if (m_remoteListener->isListening() && Settings::value(Settings::Core::Interface).toString().isEmpty())
      updateAwdlRelay({QStringLiteral("awdl-listen"), QString::number(port), QString::number(m_remoteListener->port())});
#endif
    const auto shortFp = m_fingerprint.isValid()
                             ? QString::fromLatin1(m_fingerprint.data.left(8).toHex())
                             : QString{};
    m_advertiser->start(name, port, m_remoteListener->port(), shortFp);
  }
}

void MainWindow::updateServerPicker()
{
  enum Kind
  {
    Found,
    Current,
    Placeholder,
    Manual
  };
  constexpr int kKindRole = Qt::UserRole;
  constexpr int kAddressRole = Qt::UserRole + 1;

  const auto current = ui->lineHostname->text().trimmed();
  const auto ownName = Settings::value(Settings::Core::ComputerName).toString();

  QSignalBlocker blocker(m_serverPicker);
  m_serverPicker->clear();
  int selected = -1;
  QString serverName;

  for (const auto &server : m_browser->servers()) {
    if (server.name.compare(ownName, Qt::CaseInsensitive) == 0)
      continue;
    m_serverPicker->addItem(server.name);
    const int row = m_serverPicker->count() - 1;
    m_serverPicker->setItemData(row, Found, kKindRole);
    m_serverPicker->setItemData(row, server.address(), kAddressRole);
    auto details = server.host;
    if (!server.addresses.isEmpty())
      details += QStringLiteral(" (%1)").arg(server.addresses.join(QStringLiteral(", ")));
    m_serverPicker->setItemData(row, details, Qt::ToolTipRole);
    const bool fpMatch = m_routeFingerprint.isValid() && server.matchesFingerprint(m_routeFingerprint.data);
    if (fpMatch || (selected < 0 && server.matches(current))) {
      selected = row;
      serverName = server.name;
    }
  }
  const bool foundAny = m_serverPicker->count() > 0;

  // keep showing the configured server while it is not found on the network
  if (selected < 0 && !current.isEmpty() && !m_manualHostEntry) {
    m_serverPicker->insertItem(0, current);
    m_serverPicker->setItemData(0, Current, kKindRole);
    m_serverPicker->setItemData(0, current, kAddressRole);
    m_serverPicker->setItemData(0, tr("Not found on the network right now"), Qt::ToolTipRole);
    selected = 0;
  }

  if (!foundAny) {
    m_serverPicker->addItem(tr("Searching for Macs…"));
    const int row = m_serverPicker->count() - 1;
    m_serverPicker->setItemData(row, Placeholder, kKindRole);
    if (auto *model = qobject_cast<QStandardItemModel *>(m_serverPicker->model()))
      model->item(row)->setEnabled(false);
    if (selected < 0 && !m_manualHostEntry)
      selected = row;
  }

  m_serverPicker->insertSeparator(m_serverPicker->count());
  m_serverPicker->addItem(tr("Enter address…"));
  const int manualRow = m_serverPicker->count() - 1;
  m_serverPicker->setItemData(manualRow, Manual, kKindRole);
  if (m_manualHostEntry)
    selected = manualRow;

  m_serverPicker->setCurrentIndex(selected);
  ui->lineHostname->setVisible(m_manualHostEntry);
  m_statusBar->setServerName(serverName);
  updatePanel();
}

void MainWindow::startCoreIfReady()
{
  // there is no start button: the server starts when its mode is chosen, a
  // client as soon as it has a server
  m_startWhenStopped = true;
  QTimer::singleShot(0, this, &MainWindow::tryAutoStart);
}

void MainWindow::tryAutoStart()
{
  if (!m_startWhenStopped)
    return;
  const auto mode = m_coreProcess.mode();
  const bool ready =
      mode == CoreMode::Server || (mode == CoreMode::Client && !ui->lineHostname->text().trimmed().isEmpty());
  const auto state = m_coreProcess.processState();
  if (!ready || state != ProcessState::Stopping)
    m_startWhenStopped = false; // only wait while the previous core stops
  if (ready && state == ProcessState::Stopped)
    startCore();
}

void MainWindow::serverPicked(int index)
{
  constexpr int kKindRole = Qt::UserRole;
  constexpr int kAddressRole = Qt::UserRole + 1;
  enum Kind
  {
    Found,
    Current,
    Placeholder,
    Manual
  };

  const auto kind = m_serverPicker->itemData(index, kKindRole).toInt();
  if (kind == Manual) {
    m_manualHostEntry = true;
    ui->lineHostname->setVisible(true);
    ui->lineHostname->setFocus();
    ui->lineHostname->selectAll();
    return;
  }
  if (kind != Found)
    return;

  m_manualHostEntry = false;
  connectToServer(m_serverPicker->itemData(index, kAddressRole).toString());
}

void MainWindow::connectToServer(const QString &address)
{
  const bool changed = address != ui->lineHostname->text().trimmed();
  if (changed)
    ui->lineHostname->setText(address); // saves it and updates the core's address
  updateServerPicker();

  // picking a server connects to it
  if (m_coreProcess.processState() == ProcessState::Stopped)
    startCore();
  else if (changed)
    m_coreProcess.restart();
}

void MainWindow::scheduleRouteRetry()
{
  if (m_coreProcess.mode() == CoreMode::Client &&
      m_coreProcess.processState() == ProcessState::Started &&
      m_coreProcess.connectionState() != ConnectionState::Connected &&
      m_routeFingerprint.isValid()) {
    m_routeProbeTimer->start(m_routeProbeBackoffMs);
    m_routeProbeBackoffMs = std::min(m_routeProbeBackoffMs * 2, 60'000);
  }
}

bool MainWindow::bluetoothProximityBlocked() const
{
#ifdef Q_OS_MACOS
  return m_coreProcess.mode() == CoreMode::Client &&
         Settings::value(Settings::Gui::BluetoothRoutes).toBool() &&
         (m_bluetoothPermissionRequested || !orbit::bluetooth::permissionNeedsRequest()) &&
         Settings::value(Settings::Gui::BluetoothProximity).toBool() && !m_bluetoothNearby;
#else
  return false;
#endif
}

std::optional<qint64> MainWindow::bluetoothRouteRtt() const
{
#ifdef Q_OS_MACOS
  if (Settings::value(Settings::Gui::BluetoothRoutes).toBool() && m_bluetoothRtt && m_routeFingerprint.isValid() && m_bluetoothFingerprint == m_routeFingerprint.data)
    return m_bluetoothRtt;
#endif
  return std::nullopt;
}

#ifdef Q_OS_MACOS
void MainWindow::confirmBluetoothPeer(const QString &hex, const QString &name)
{
  const auto mode = m_coreProcess.mode();
  const Fingerprint peer{QCryptographicHash::Sha256, QByteArray::fromHex(hex.toLatin1())};
  if (!m_bluetoothPairing || m_bluetoothTrustPromptOpen || m_bluetoothRejected.contains(hex) || peer == m_fingerprint ||
      (mode == CoreMode::Client && m_coreProcess.connectionState() == ConnectionState::Connected))
    return;
  forceAppActive();
  QMessageBox confirmation(QMessageBox::Question, tr("Pair over Bluetooth"),
                           tr("Trust %1 for keyboard and mouse sharing?\n\nCertificate fingerprint: %2")
                               .arg(name.isEmpty() ? tr("the nearby Mac") : name, hex),
                           QMessageBox::Yes | QMessageBox::No, this);
  confirmation.setTextFormat(Qt::PlainText);
  confirmation.setDefaultButton(QMessageBox::No);
  m_bluetoothTrustPromptOpen = true;
  const auto response = confirmation.exec();
  m_bluetoothTrustPromptOpen = false;
  if (!m_bluetoothPairing || m_coreProcess.mode() != mode)
    return;
  if (response != QMessageBox::Yes) {
    m_bluetoothRejected.insert(hex);
    updateBluetoothRelay();
    updatePanel();
    return;
  }

  const auto databasePath = trustedFingerprintDatabase();
  FingerprintDatabase database;
  database.read(databasePath);
  database.addTrusted(peer);
  if (!database.write(databasePath)) {
    updateBluetoothRelay();
    QMessageBox::warning(this, tr("Pair over Bluetooth"), tr("Could not save the trusted fingerprint."));
    return;
  }

  Settings::setValue(Settings::Gui::BluetoothRoutes, true);
  ++m_bluetoothTrustRevision;
  if (mode == CoreMode::Client) {
    ui->lineHostname->setText(kBluetoothEndpoint);
    m_routeFingerprint = peer;
    m_coreProcess.setRouteOverride(kBluetoothEndpoint, peer.data);
    Settings::setValue(Settings::Client::RoutePeer, kBluetoothEndpoint + QLatin1Char('\n') + hex.toLower());
    if (m_coreProcess.isStarted())
      m_coreProcess.stop();
    startCoreIfReady();
  }
  Settings::save();
  updateBluetoothRelay();
  updatePanel();
}

void MainWindow::setBluetoothNearby(bool nearby)
{
  m_bluetoothNearby = nearby;
  if (m_bluetoothClientWanted && Settings::value(Settings::Gui::BluetoothProximity).toBool() &&
      m_coreProcess.mode() == CoreMode::Client) {
    if (!nearby) {
      m_startupRoutes.reset();
      m_routeProbeTimer->stop();
      m_routeRefreshTimer->stop();
      m_routeChangeTimer->stop();
      m_routeEndpoint.clear();
      m_coreProcess.setRouteOverride({});
      if (m_coreProcess.processState() != ProcessState::Stopped &&
          m_coreProcess.processState() != ProcessState::Stopping)
        m_coreProcess.stop();
    } else if (m_coreProcess.processState() == ProcessState::Stopped && !m_startupRoutes) {
      startCore();
    } else if (m_coreProcess.processState() == ProcessState::Stopping) {
      m_startWhenStopped = true;
    }
  }
  updatePanel();
}

void MainWindow::updateBluetoothRelay()
{
  QStringList arguments;
  auto environment = QProcessEnvironment::systemEnvironment();
  const bool bluetoothRoutes = Settings::value(Settings::Gui::BluetoothRoutes).toBool();
  const bool awaitingOptIn = !m_bluetoothPermissionRequested && orbit::bluetooth::permissionNeedsRequest();
  if ((!bluetoothRoutes || awaitingOptIn) && Settings::value(Settings::Gui::BluetoothProximity).toBool()) {
    Settings::setValue(Settings::Gui::BluetoothProximity, false);
    Settings::save();
  }
  const bool proximity = m_coreProcess.mode() == CoreMode::Client &&
                         Settings::value(Settings::Gui::BluetoothProximity).toBool();
  const bool enabled = bluetoothRoutes && m_coreProcess.mode() != CoreMode::None;
  m_bluetoothPairing = enabled && (m_coreProcess.mode() == CoreMode::Server ||
      (m_coreProcess.mode() == CoreMode::Client && !m_routeFingerprint.isValid() &&
       m_coreProcess.connectionState() != ConnectionState::Connected));
  if (enabled && m_bluetoothAvailable && m_bluetoothPairing && !generateCertificate())
    return;
  if (enabled && m_bluetoothPermission == nullptr &&
      (m_bluetoothPermissionRequested || !orbit::bluetooth::permissionNeedsRequest())) {
    m_bluetoothPermission = orbit::bluetooth::watchPermission(this, [this](orbit::bluetooth::State state) {
      using orbit::bluetooth::State;
      m_bluetoothAvailable = state == State::Ready;
      switch (state) {
      case State::Starting: m_bluetoothStatus = QT_TR_NOOP("Checking Bluetooth…"); break;
      case State::Ready: m_bluetoothStatus = nullptr; break;
      case State::PermissionNeeded: m_bluetoothStatus = QT_TR_NOOP("Allow Orbit to use Bluetooth when macOS asks."); break;
      case State::Denied: m_bluetoothStatus = QT_TR_NOOP("Allow Orbit in System Settings → Privacy & Security → Bluetooth."); break;
      case State::Off: m_bluetoothStatus = QT_TR_NOOP("Turn on Bluetooth in System Settings."); break;
      case State::Unsupported: m_bluetoothStatus = QT_TR_NOOP("This Mac does not support Bluetooth LE."); break;
      }
      const bool disableProximity = state == State::Off &&
          Settings::value(Settings::Gui::BluetoothProximity).toBool();
      if (disableProximity) {
        Settings::setValue(Settings::Gui::BluetoothProximity, false);
        Settings::save();
      }
      updateBluetoothRelay();
      if (disableProximity && m_bluetoothClientWanted)
        startCoreIfReady();
      updatePanel();
    });
  } else if (!enabled && m_bluetoothPermission != nullptr) {
    delete std::exchange(m_bluetoothPermission, nullptr);
    m_bluetoothAvailable = false;
    m_bluetoothStatus = nullptr;
    m_bluetoothRelayError = nullptr;
  }
  if (enabled && m_bluetoothAvailable) {
    environment.insert(QStringLiteral("ORBIT_BLE_TRUST_REVISION"), QString::number(m_bluetoothTrustRevision));
    if (m_coreProcess.mode() == CoreMode::Server && m_coreProcess.processState() == ProcessState::Started) {
      arguments << QStringLiteral("tunnel-listen");
      environment.insert(QStringLiteral("ORBIT_BLE_SERVER_PORT"), Settings::value(Settings::Core::Port).toString());
    } else if (m_coreProcess.mode() == CoreMode::Client &&
               (m_bluetoothPairing || (m_bluetoothClientWanted && m_routeFingerprint.isValid()))) {
      arguments << QStringLiteral("tunnel-probe");
      environment.insert(QStringLiteral("ORBIT_BLE_ROUTE_PROBES"), QStringLiteral("1"));
      if (proximity)
        environment.insert(QStringLiteral("ORBIT_BLE_PROXIMITY"), QStringLiteral("1"));
      if (!m_bluetoothPairing)
        environment.insert(QStringLiteral("ORBIT_BLE_EXPECTED_PEER"), QString::fromLatin1(m_routeFingerprint.data.toHex()));
    }
  }
  if (m_bluetoothPairing) {
    environment.insert(QStringLiteral("ORBIT_BLE_PAIRING"), QStringLiteral("1"));
    auto rejected = m_bluetoothRejected.values();
    rejected.sort();
    environment.insert(QStringLiteral("ORBIT_BLE_REJECTED_PEERS"), rejected.join(QLatin1Char(',')));
  }
  m_bluetoothRelayArguments = arguments;
  m_bluetoothRelayEnvironment = environment;
  if (m_bluetoothRelay->state() != QProcess::NotRunning) {
    if (arguments != m_bluetoothRelay->arguments() || environment != m_bluetoothRelay->processEnvironment()) {
      m_bluetoothRtt.reset();
      m_bluetoothFingerprint.clear();
      m_bluetoothRelay->terminate();
      if (m_bluetoothNearby)
        setBluetoothNearby(false);
    }
    return;
  }
  if (arguments.isEmpty())
    return;
  m_bluetoothRelay->setProcessEnvironment(environment);
  m_bluetoothRelay->start(QCoreApplication::applicationDirPath() + QStringLiteral("/orbit-ble-relay"), arguments);
}
#endif

void MainWindow::probeStartupRoutes()
{
  const auto round = m_startupRoutes;
  if (!round)
    return;
  if (m_routeFingerprint.isValid()) {
    if (const auto last = loadLastRoute(m_routeFingerprint.data); last && !round->seen.contains(last->endpoint)) {
      round->seen.insert(last->endpoint);
      ++round->outstanding;
      const auto endpoint = last->endpoint;
      round->cancels.push_back(orbit::remote::probe(
          last->probeHost, last->controlPort, m_routeFingerprint, this,
          [this, round, endpoint](std::optional<RouteSample> rtt, const QHostAddress &) {
            if (round != m_startupRoutes)
              return;
            --round->outstanding;
            if (rtt) {
              recordVerifiedRoute(endpoint);
              round->candidates.insert(endpoint, *rtt);
              qInfo().noquote() << "startup route: fast-connect via last route" << endpoint;
              finishStartupRoutes();
            }
          }
      ));
    }
  }
  if (bluetoothRouteRtt() && !round->seen.contains(kBluetoothEndpoint)) {
    round->seen.insert(kBluetoothEndpoint);
    ++round->outstanding;
    auto cancel = requestBluetoothRouteProbe([this, round](std::optional<RouteSample> rtt) {
      --round->outstanding;
      if (round == m_startupRoutes) {
        if (rtt) {
          recordVerifiedRoute(kBluetoothEndpoint);
          round->candidates.insert(kBluetoothEndpoint, *rtt);
        }
      } else if (round->started && rtt && !m_startupRoutes) {
        if (m_coreProcess.connectionState() == ConnectionState::Connecting)
          m_lateStartupRoute = true;
        else
          m_routeChangeTimer->start(150);
      }
    });
    if (cancel)
      round->cancels.push_back(std::move(cancel));
  }
  const auto selected = ui->lineHostname->text().trimmed();
  const auto servers = m_browser->servers();
  auto server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
    return m_routeFingerprint.isValid() && candidate.matchesFingerprint(m_routeFingerprint.data);
  });
  if (server == servers.cend()) {
    server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
      return candidate.matches(selected) || candidate.address() == m_routeServer;
    });
  }
  if (server == servers.cend() || server->controlPort == 0)
    return;

  m_routeServer = server->address();
#ifdef Q_OS_MACOS
  bool foundAwdl = false;
#endif
  for (const auto &address : server->addresses) {
    auto endpoint = server->endpoint(address);
    auto probeHost = address;
    auto probePort = server->controlPort;
#ifdef Q_OS_MACOS
    if (isAwdlAddress(address)) {
      if (std::exchange(foundAwdl, true) || !prepareAwdlRoute(address))
        continue;
      endpoint = kAwdlEndpoint;
      probeHost = QStringLiteral("::1");
      probePort = kAwdlProbePort;
    }
#endif
    if (round->seen.contains(endpoint))
      continue;
    round->seen.insert(endpoint);
    ++round->outstanding;
    round->cancels.push_back(orbit::remote::probe(probeHost, probePort, m_routeFingerprint, this,
                         [this, round, endpoint](std::optional<RouteSample> rtt, const QHostAddress &) {
      if (round != m_startupRoutes) {
        if (rtt && round->started && !m_startupRoutes &&
            m_coreProcess.mode() == CoreMode::Client && m_coreProcess.processState() != ProcessState::Stopped) {
          if (m_coreProcess.connectionState() == ConnectionState::Connecting)
            m_lateStartupRoute = true;
          else
            m_routeChangeTimer->start(150);
        }
        return;
      }
      if (rtt) {
        recordVerifiedRoute(endpoint);
        round->candidates.insert(endpoint, *rtt);
      }
      --round->outstanding;
    }));
  }
}

void MainWindow::finishStartupRoutes()
{
  const auto round = std::exchange(m_startupRoutes, {});
  if (!round || m_coreProcess.mode() != CoreMode::Client || bluetoothProximityBlocked())
    return;
  round->started = true;
  qInfo("startup route: candidates=%lld pending=%d", static_cast<long long>(round->seen.size()), round->outstanding);
  if (!bluetoothRouteRtt())
    round->candidates.remove(kBluetoothEndpoint);
  const auto endpoint = bestRoute(round->candidates);
  if (!endpoint.isEmpty()) {
    m_routeEndpoint = endpoint;
    qInfo().noquote() << "switching Orbit connection to" << m_routeEndpoint;
    m_coreProcess.setRouteOverride(m_routeEndpoint, m_routeFingerprint.data);
  }
  m_coreProcess.start();
}

std::function<void()> MainWindow::requestBluetoothRouteProbe(std::function<void(std::optional<RouteSample>)> completion)
{
#ifdef Q_OS_MACOS
  if (m_bluetoothRelay->state() == QProcess::Running && !m_bluetoothProbeCompletion) {
    const auto id = ++m_bluetoothProbeID;
    m_bluetoothProbeCompletion = std::move(completion);
    if (m_bluetoothRelay->write(QByteArray::number(id) + '\n') >= 0) {
      return [this, id] {
        if (id == m_bluetoothProbeID) {
          if (auto completed = std::exchange(m_bluetoothProbeCompletion, {}))
            completed(std::nullopt);
        }
      };
    }
    completion = std::exchange(m_bluetoothProbeCompletion, {});
  }
#endif
  completion(std::nullopt);
  return {};
}

bool MainWindow::recordVerifiedRoute(const QString &endpoint)
{
  const auto it = m_verifiedRoutes.find(endpoint);
  if (it == m_verifiedRoutes.end()) {
    m_verifiedRoutes.insert(endpoint, QElapsedTimer{});
    return true;
  }
  const bool newlyAvailable = it->isValid() &&
                              it->hasExpired(kRouteRediscoveryGraceMs);
  it->invalidate();
  return newlyAvailable;
}

void MainWindow::probeServerRoutes()
{
  const auto selected = ui->lineHostname->text().trimmed();
  if (selected.isEmpty() || m_startupRoutes || bluetoothProximityBlocked() || m_coreProcess.mode() != CoreMode::Client ||
      m_coreProcess.processState() != ProcessState::Started)
    return;
  if (m_routeProbeRunning || !m_handoffRouteEndpoint.isEmpty())
    return;
  m_routeProbeTimer->stop();

  const auto servers = m_browser->servers();
  auto server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
    return m_routeFingerprint.isValid() && candidate.matchesFingerprint(m_routeFingerprint.data);
  });
  if (server == servers.cend()) {
    server = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &candidate) {
      return m_routeServer.isEmpty() ? candidate.matches(selected) : candidate.address() == m_routeServer;
    });
  }
  auto tcpAddresses = server != servers.cend() && server->controlPort != 0 ? server->addresses : QStringList{};
  if (server != servers.cend())
    m_routeServer = server->address();
  const bool connected = m_coreProcess.connectionState() == ConnectionState::Connected;
  const auto peerAddress = QHostAddress(m_routePeerAddress);
  auto currentEndpoint = m_routeEndpoint.isEmpty() ? selected : m_routeEndpoint;
  const bool activeBluetooth = connected && QHostAddress(m_routeLocalAddress).isLoopback() &&
      (peerAddress.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4) ||
       currentEndpoint == kBluetoothEndpoint);
#ifdef Q_OS_MACOS
  bool foundAwdl = false;
  tcpAddresses.removeIf([&](const auto &address) {
    return isAwdlAddress(address) &&
           ((connected && currentEndpoint == kAwdlEndpoint) || std::exchange(foundAwdl, true) ||
            !prepareAwdlRoute(address));
  });
#endif
  if (connected && !activeBluetooth) {
    tcpAddresses.removeIf([&](const auto &address) {
      const QHostAddress candidate(address);
      const bool sameRoute = candidate.scopeId() == peerAddress.scopeId() &&
                             candidate.isEqual(peerAddress, QHostAddress::ConvertV4MappedToIPv4);
      if (sameRoute)
        currentEndpoint = server->endpoint(address);
      return sameRoute;
    });
  }
  const bool probeBluetooth = !activeBluetooth && bluetoothRouteRtt().has_value();
  if (!m_routeFingerprint.isValid() || (connected && peerAddress.isNull())) {
    return;
  }
  if (!connected && tcpAddresses.isEmpty() && m_browser && m_browser->isActive() &&
      (!m_lastBrowserRefreshTime.isValid() || m_lastBrowserRefreshTime.hasExpired(30'000))) {
    m_lastBrowserRefreshTime.restart();
    qInfo("bonjour: no TCP routes visible while disconnected; refreshing browser");
    m_browser->stop();
    m_browser->start();
  }
  // When disconnected and no peer is visible on Bonjour or Bluetooth, stay idle
  // (zero timer wakeups) until networkTopologyChanged / serversChanged / Bluetooth
  // wakes m_routeChangeTimer.
  if (!connected && tcpAddresses.isEmpty() && !probeBluetooth) {
    m_routeProbeTimer->stop();
    return;
  }

  struct Round
  {
    int outstanding;
    RouteProbeCancels cancels;
    QHash<QString, std::optional<RouteSample>> candidates;
    std::optional<RouteSample> current;
  };
  auto round = std::make_shared<Round>();
  round->outstanding = tcpAddresses.size() + int(probeBluetooth) + int(connected);
  m_routeProbeRunning = true;
  const auto fingerprint = m_routeFingerprint;
  const auto routeServer = m_routeServer;
  const auto scoreRoute = [this, round, selected, routeServer, currentEndpoint, fingerprint, connected, peerAddress](
                              const QString &endpoint, std::optional<RouteSample> sample, bool current) {
  if (current)
    round->current = sample;
  else
    round->candidates.insert(endpoint, sample);

  if (--round->outstanding != 0)
    return;
  m_routeProbeRunning = false;
  scheduleRouteRetry();
  if (std::exchange(m_routeChangePending, false))
    m_routeChangeTimer->start(150);
  if (m_routeFingerprint != fingerprint || m_routeServer != routeServer ||
      ui->lineHostname->text().trimmed() != selected || m_coreProcess.mode() != CoreMode::Client ||
      (m_startupRoutes || bluetoothProximityBlocked() || m_coreProcess.processState() != ProcessState::Started) ||
      (m_coreProcess.connectionState() == ConnectionState::Connected) != connected ||
      (connected && QHostAddress(m_routePeerAddress) != peerAddress))
    return;

  if (connected) {
    recordVerifiedRoute(currentEndpoint);
#ifdef Q_OS_MACOS
    const auto kind = activeClientRouteKind();
    if (kind == QStringLiteral("WiFi")) {
      constexpr qint64 kStableWifiMaxJitterNs = 5'000'000;
      constexpr qint64 kStableWifiMaxRttNs = 15'000'000;
      constexpr int kWifiRecoveryRounds = 2;
      const bool unstable = !round->current ||
                            round->current->jitter > kStableWifiMaxJitterNs ||
                            round->current->rtt > kStableWifiMaxRttNs;
      if (unstable) {
        m_activeWifiUnstable = true;
        m_stableWifiRounds = 0;
      } else if (m_activeWifiUnstable && ++m_stableWifiRounds >= kWifiRecoveryRounds) {
        m_activeWifiUnstable = false;
        m_stableWifiRounds = 0;
      }
    } else {
      m_activeWifiUnstable = false;
      m_stableWifiRounds = 0;
    }
    updateAwdlDiscoveryState();
#endif
  }
  for (auto it = m_verifiedRoutes.begin(); it != m_verifiedRoutes.end(); ++it) {
    if ((connected && it.key() == currentEndpoint) || round->candidates.value(it.key()))
      continue;
    if (!it->isValid())
      it->start();
  }
  QHash<QString, RouteSample> available;
  QSet<QString> newlyAvailable;
  for (auto it = round->candidates.cbegin(); it != round->candidates.cend(); ++it) {
    if (!it.value() || (connected && it.key() == currentEndpoint) ||
        (it.key() == kBluetoothEndpoint && !bluetoothRouteRtt()))
      continue;
    if (recordVerifiedRoute(it.key()))
      newlyAvailable.insert(it.key());
    if (!connected || (round->current && it.value()->jitter - round->current->jitter <= kRouteJitterToleranceNs))
      available.insert(it.key(), *it.value());
  }
  const auto bestEndpoint = bestRoute(available);
  const bool candidateAvailable = !bestEndpoint.isEmpty();
  const auto best = available.value(bestEndpoint);
  if (connected) {
    const bool moreStable = candidateAvailable && round->current &&
        round->current->jitter - best.jitter > kRouteJitterToleranceNs;
    const bool faster = candidateAvailable && round->current &&
        round->current->rtt - best.rtt > kMinimumRouteImprovementNs;
    if (!moreStable && !faster) {
      m_leadingRouteEndpoint.clear();
      m_leadingRouteRounds = 0;
      return;
    }

    const bool immediate = newlyAvailable.contains(bestEndpoint) && round->current && best.worstRtt > 0 &&
        round->current->rtt - best.worstRtt > kMinimumRouteImprovementNs;
    if (m_leadingRouteEndpoint != bestEndpoint) {
      m_leadingRouteEndpoint = bestEndpoint;
      m_leadingRouteRounds = 0;
    }
    if (!immediate && ++m_leadingRouteRounds < kRouteConfirmationRounds)
      return;

    m_leadingRouteEndpoint.clear();
    m_leadingRouteRounds = 0;
    if (m_coreProcess.requestRouteHandoff(bestEndpoint))
      m_handoffRouteEndpoint = bestEndpoint;
    return;
  }
  if (candidateAvailable) {
    const bool sameEndpoint = (bestEndpoint == currentEndpoint && bestEndpoint == m_routeEndpoint);
    if (sameEndpoint) {
      // Avoid thrash-restarting orbit-core on the same endpoint while it is
      // already trying to connect. Only break out of orbit-core's internal
      // reconnect backoff when the route just became newly available (after a
      // 3s guard) or after a longer cooldown (30s).
      const qint64 minRestartMs = newlyAvailable.contains(bestEndpoint) ? 3000 : 30'000;
      if (m_lastRouteRestartTime.isValid() && !m_lastRouteRestartTime.hasExpired(minRestartMs)) {
        return;
      }
    } else {
      m_routeProbeBackoffMs = 4000;
    }
    m_routeEndpoint = bestEndpoint;
    m_lastRouteRestartTime.restart();
    qInfo().noquote() << "switching Orbit connection to" << m_routeEndpoint;
    m_coreProcess.setRouteOverride(m_routeEndpoint, fingerprint.data);
    m_coreProcess.restart();
  }
  };
  for (const auto &address : tcpAddresses) {
    auto endpoint = server->endpoint(address);
    auto probeHost = address;
    auto probePort = server->controlPort;
#ifdef Q_OS_MACOS
    if (isAwdlAddress(address)) {
      endpoint = kAwdlEndpoint;
      probeHost = QStringLiteral("::1");
      probePort = kAwdlProbePort;
    }
#endif
    round->cancels.push_back(orbit::remote::probe(probeHost, probePort, fingerprint, this,
        [scoreRoute, endpoint](std::optional<RouteSample> rtt, const QHostAddress &) {
          scoreRoute(endpoint, rtt, false);
        }));
  }
  if (probeBluetooth) {
    auto cancel = requestBluetoothRouteProbe([scoreRoute](std::optional<RouteSample> rtt) {
      scoreRoute(kBluetoothEndpoint, rtt, false);
    });
    if (cancel)
      round->cancels.push_back(std::move(cancel));
  }
  if (connected) {
    const auto id = ++m_activeRouteProbeId;
    if (m_coreProcess.requestActiveRouteProbe(id)) {
      m_activeRouteProbeCompletion = [scoreRoute](std::optional<RouteSample> rtt) {
        scoreRoute({}, rtt, true);
      };
      round->cancels.push_back([this, id] {
        if (id == m_activeRouteProbeId) {
          if (auto complete = std::exchange(m_activeRouteProbeCompletion, {}))
            complete(std::nullopt);
        }
      });
    } else {
      scoreRoute({}, std::nullopt, true);
    }
  }
  QTimer::singleShot(kRouteProbeRoundTimeoutMs, Qt::PreciseTimer, this, [round = std::weak_ptr(round)] {
    if (const auto active = round.lock())
      cancelRouteProbes(active->cancels);
  });
}

void MainWindow::setAsClient(const QString &address)
{
  if (m_remoteSender->isBusy())
    return;

  const auto servers = m_browser->servers();
  const auto found = std::find_if(servers.cbegin(), servers.cend(), [&](const auto &server) {
    return server.address() == address;
  });
  m_setAsClientAddress = address;
  m_setAsClientError.clear();
  if (found == servers.cend() || found->controlPort == 0) {
    setAsClientFinished(false, tr("This Mac's Orbit can't be set as client: update it first"));
    return;
  }
  if (!generateCertificate()) {
    setAsClientFinished(false, tr("This Mac has no certificate"));
    return;
  }
  m_setAsClientName = found->name;
  updatePanel();

  // the other Mac connects here by name, so a new address doesn't matter
  const auto port = static_cast<quint16>(Settings::value(Settings::Core::Port).toInt());
  auto server = orbit::remote::localHostName();
  if (constexpr quint16 kDefaultPort = 24800; port != kDefaultPort)
    server += QStringLiteral(":%1").arg(port);
  const auto host = found->addresses.isEmpty() ? found->host : found->addresses.first();
  m_remoteSender->sendBecomeClient(
      host, found->controlPort, Settings::value(Settings::Core::ComputerName).toString(), server,
      Settings::value(Settings::Security::Certificate).toString()
  );
}

void MainWindow::setAsClientFinished(bool ok, const QString &error)
{
  if (!ok) {
    m_setAsClientError = error.isEmpty() ? tr("It refused") : error;
    updatePanel();
    // the error goes after a while, unless another try replaced it
    const auto address = m_setAsClientAddress;
    QTimer::singleShot(10000, this, [this, address] {
      if (m_remoteSender->isBusy() || m_setAsClientAddress != address)
        return;
      m_setAsClientAddress.clear();
      m_setAsClientError.clear();
      updatePanel();
    });
    return;
  }

  qInfo().noquote() << m_setAsClientName << "becomes a client of this Mac";
  m_setAsClientAddress.clear();
  m_setAsClientError.clear();

  // asked from here: trust it as a client, so it doesn't have to be accepted
  if (const auto fingerprint = m_remoteSender->peerFingerprint(); fingerprint.isValid()) {
    FingerprintDatabase db;
    db.read(Settings::tlsTrustedClientsDb());
    if (!db.isTrusted(fingerprint)) {
      db.addTrusted(fingerprint);
      if (!db.write(Settings::tlsTrustedClientsDb()))
        qWarning().noquote() << "unable to write fingerprint to db:" << Settings::tlsTrustedClientsDb();
    }
  }

  // this Mac shares its keyboard and mouse with it now; it connects once
  // its server has stopped
  m_expectingClient = true;
  if (m_coreProcess.mode() != CoreMode::Server)
    ui->rbModeServer->setChecked(true);
  else if (m_coreProcess.isStarted())
    showClientConnecting(kSetAsClientConnectTime);
  updatePanel();
}

void MainWindow::handleBecomeClientRequest(orbit::remote::Request *request)
{
  QPointer<orbit::remote::Request> guard(request);
  const auto ownName = Settings::value(Settings::Core::ComputerName).toString();
  const auto name = request->name().isEmpty() ? request->server() : request->name();
  const auto fingerprint = request->fingerprint();

  // a server this Mac already trusts may take it; another one is asked for
  FingerprintDatabase db;
  db.read(Settings::tlsTrustedServersDb());
  if (!db.isTrusted(fingerprint)) {
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(kAppName);
    box.setText(tr("Use the keyboard and mouse of %1?").arg(name));
    box.setInformativeText(tr("%1 asks this Mac to become its client.").arg(name));
    auto *allow = box.addButton(tr("Allow"), QMessageBox::AcceptRole);
    box.setDefaultButton(allow);
    box.setEscapeButton(box.addButton(tr("Refuse"), QMessageBox::RejectRole));
#ifdef Q_OS_MACOS
    forceAppActive();
#endif
    box.raise();
    box.activateWindow();
    box.exec();
    if (!guard)
      return; // the other Mac gave up meanwhile
    if (box.clickedButton() != allow) {
      qInfo().noquote() << "refused to become a client of" << name;
      request->reply(false, tr("Refused on %1").arg(ownName));
      return;
    }
    db.addTrusted(fingerprint);
    if (!db.write(Settings::tlsTrustedServersDb())) {
      qCritical().noquote() << "unable to write fingerprint to db:" << Settings::tlsTrustedServersDb();
      request->reply(false, tr("%1 could not save the trust").arg(ownName));
      return;
    }
  }

  const auto server = request->server();
  request->reply(true);
  // after the answer has gone: becoming a client stops this server
  QTimer::singleShot(0, this, [this, server] { becomeClientOf(server); });
}

void MainWindow::becomeClientOf(const QString &server)
{
  qInfo().noquote() << "becoming a client of" << server;
  m_manualHostEntry = false;
  if (m_coreProcess.mode() == CoreMode::Client) {
    connectToServer(server);
    return;
  }
  // the client starts with this address once the server has stopped
  ui->lineHostname->setText(server);
  ui->rbModeClient->setChecked(true);
}

void MainWindow::updatePanel()
{
  // coalesce: many changes come together
  if (m_panelUpdatePending || !m_panel)
    return;
  m_panelUpdatePending = true;
  QTimer::singleShot(0, this, &MainWindow::sendPanelState);
}

void MainWindow::sendPanelState()
{
  m_panelUpdatePending = false;
  using IconState = OrbitStatusIcon::State;

  QJsonObject state;
  const auto mode = m_coreProcess.mode();
  state[QStringLiteral("mode")] = mode == CoreMode::Server   ? QStringLiteral("server")
                                  : mode == CoreMode::Client ? QStringLiteral("client")
                                                             : QStringLiteral("none");
  switch (m_statusBar->statusIconState()) {
  case IconState::Idle:
    state[QStringLiteral("phase")] = QStringLiteral("idle");
    break;
  case IconState::Waiting:
    state[QStringLiteral("phase")] = QStringLiteral("waiting");
    break;
  case IconState::Connecting:
    state[QStringLiteral("phase")] = QStringLiteral("connecting");
    break;
  case IconState::Connected:
    state[QStringLiteral("phase")] = QStringLiteral("connected");
    break;
  }
  auto status = m_statusBar->statusText();
  const auto endpoint = m_routeEndpoint.isEmpty() ? ui->lineHostname->text().trimmed() : m_routeEndpoint;
  const bool connectedOverBluetooth = mode == CoreMode::Client &&
      m_coreProcess.connectionState() == ConnectionState::Connected && QHostAddress(m_routeLocalAddress).isLoopback() &&
      (QHostAddress(m_routePeerAddress).isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4) ||
       endpoint == kBluetoothEndpoint);
  state[QStringLiteral("connectedOverBluetooth")] = connectedOverBluetooth;
  QStringList links;
  if (m_coreProcess.connectionState() == ConnectionState::Connected) {
    if (connectedOverBluetooth) {
      links.append(QStringLiteral("Bluetooth"));
    } else {
      const auto addresses = mode == CoreMode::Server ? m_serverRouteAddresses : QStringList{m_routeLocalAddress};
      const auto interfaces = QNetworkInterface::allInterfaces();
      for (const auto &value : addresses) {
        QHostAddress address(value);
        const auto scope = address.scopeId();
        address.setScopeId({});
        if (address.isNull())
          continue;
#ifdef Q_OS_MACOS
        if (address == QHostAddress::LocalHostIPv6) {
          links.append(QStringLiteral("AWDL"));
          continue;
        }
#endif
        if (mode == CoreMode::Server &&
            address.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4) &&
            Settings::value(Settings::Gui::BluetoothRoutes).toBool()) {
          links.append(QStringLiteral("Bluetooth"));
          continue;
        }
        for (const auto &interface : interfaces) {
          if (!scope.isEmpty() && scope != interface.name() && scope != QString::number(interface.index()))
            continue;
          if (!std::ranges::any_of(interface.addressEntries(), [&](const auto &entry) {
                auto local = entry.ip();
                local.setScopeId({});
                return local.isEqual(address, QHostAddress::ConvertV4MappedToIPv4);
              }))
            continue;
          if (orbit::discovery::isThunderboltBridgeInterface(interface.name()))
            links.append(QStringLiteral("Thunderbolt"));
          else if (interface.name().startsWith(QStringLiteral("awdl")))
            links.append(QStringLiteral("AWDL"));
          else if (interface.type() == QNetworkInterface::Wifi || interface.type() == QNetworkInterface::Ethernet)
            links.append(QStringLiteral("LAN"));
          else
            links.append(interface.name());
          break;
        }
      }
    }
  }
  links.removeDuplicates();
  QString dataLink;
  if (m_coreProcess.connectionState() == ConnectionState::Connected && !m_dataChannelEndpoint.isEmpty()) {
#ifdef Q_OS_MACOS
    if (m_dataChannelEndpoint == kAwdlEndpoint) {
      dataLink = QStringLiteral("AWDL");
    } else
#endif
    if (m_dataChannelEndpoint == kBluetoothEndpoint) {
      dataLink = QStringLiteral("Bluetooth");
    } else {
      QString hostPart = m_dataChannelEndpoint;
      if (hostPart.startsWith(QLatin1Char('['))) {
        const auto close = hostPart.indexOf(QLatin1Char(']'));
        if (close > 1)
          hostPart = hostPart.mid(1, close - 1);
      } else if (hostPart.count(QLatin1Char(':')) == 1) {
        hostPart = hostPart.section(QLatin1Char(':'), 0, 0);
      }
      QHostAddress dataAddr(hostPart);
      QHostAddress clean = dataAddr;
      clean.setScopeId({});
      bool isV4Mapped = false;
      if (const auto v4 = clean.toIPv4Address(&isV4Mapped); isV4Mapped) {
        clean = QHostAddress(v4);
      }
      if (clean == QHostAddress::LocalHostIPv6) {
        dataLink = QStringLiteral("AWDL");
      } else if (clean.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4)) {
        dataLink = QStringLiteral("Bluetooth");
      } else {
        bool isTb = false;
        bool isAwdl = false;
        if (!dataAddr.scopeId().isEmpty()) {
          bool numeric = false;
          const int idx = dataAddr.scopeId().toInt(&numeric);
          const QString ifName = numeric ? QNetworkInterface::interfaceFromIndex(idx).name() : dataAddr.scopeId();
          isTb = orbit::discovery::isThunderboltBridgeInterface(ifName);
          isAwdl = ifName.startsWith(QStringLiteral("awdl"));
        } else {
          for (const auto &iface : QNetworkInterface::allInterfaces()) {
            if (!orbit::discovery::isThunderboltBridgeInterface(iface.name()))
              continue;
            for (const auto &entry : iface.addressEntries()) {
              if (entry.ip().protocol() == clean.protocol() && entry.prefixLength() > 0 &&
                  clean.isInSubnet(entry.ip(), entry.prefixLength())) {
                isTb = true;
                break;
              }
            }
            if (isTb)
              break;
          }
        }
        if (isTb)
          dataLink = QStringLiteral("Thunderbolt");
        else if (isAwdl)
          dataLink = QStringLiteral("AWDL");
        else
          dataLink = QStringLiteral("LAN");
      }
    }
  }
  if (status.startsWith(QStringLiteral("Orbit "))) {
    status.remove(0, 6);
  }
  const QString ctrlLinks = links.join(QStringLiteral(" / "));
  if (!links.isEmpty() && !dataLink.isEmpty()) {
    if (links.size() == 1 && links.first() == dataLink) {
      status += QStringLiteral(" · ") + dataLink;
    } else {
      status += QStringLiteral(" · ") + ctrlLinks + QStringLiteral(" / ") + dataLink;
    }
    state[QStringLiteral("statusTooltip")] = tr("Control %1 / Data %2").arg(ctrlLinks, dataLink);
  } else if (!links.isEmpty()) {
    status += QStringLiteral(" · ") + ctrlLinks;
  }
  state[QStringLiteral("statusText")] = status;
  state[QStringLiteral("language")] = I18N::currentLanguage() == QStringLiteral("zh_CN")
                                         ? QStringLiteral("zh-Hans") : QStringLiteral("en");
  state[QStringLiteral("bluetoothProximity")] = Settings::value(Settings::Gui::BluetoothProximity).toBool();
  const bool bluetoothRoutes = Settings::value(Settings::Gui::BluetoothRoutes).toBool();
  state[QStringLiteral("bluetoothRoutes")] = bluetoothRoutes;
#ifdef Q_OS_MACOS
  const bool awaitingOptIn = !m_bluetoothPermissionRequested && orbit::bluetooth::permissionNeedsRequest();
  if (!bluetoothRoutes || awaitingOptIn)
    state[QStringLiteral("bluetoothProximity")] = false;
  if (awaitingOptIn)
    state[QStringLiteral("bluetoothRoutes")] = false;
  if (bluetoothProximityBlocked())
    state[QStringLiteral("bluetoothProximityStatus")] = tr("Waiting for the other Mac to be nearby…");

  if (bluetoothRoutes) {
    auto bluetoothStatus = m_bluetoothStatus ? tr(m_bluetoothStatus) : QString{};
    if (awaitingOptIn)
      bluetoothStatus = tr("Turn on Bluetooth connections to allow Orbit to use Bluetooth.");
    if (bluetoothStatus.isEmpty() && m_bluetoothRelayError)
      bluetoothStatus = tr(m_bluetoothRelayError);
    if (bluetoothStatus.isEmpty() && m_bluetoothPairing && mode == CoreMode::Client)
      bluetoothStatus = tr("Looking for the other Mac over Bluetooth…");
    if (bluetoothStatus.isEmpty() && m_bluetoothAvailable && mode == CoreMode::Client) {
      if (bluetoothRouteRtt())
        bluetoothStatus = tr("Trusted Mac found over Bluetooth.");
      else if (!m_routeFingerprint.isValid())
        bluetoothStatus = tr("Establish trust with the other Mac before using Bluetooth.");
      else
        bluetoothStatus = tr("Looking for the trusted Mac over Bluetooth…");
    }
    state[QStringLiteral("bluetoothStatus")] = bluetoothStatus;
  }
#endif
  state[QStringLiteral("animatedMenuBarIcon")] = Settings::value(Settings::Gui::AnimatedMenuBarIcon).toBool();

  state[QStringLiteral("server")] = QJsonObject{
      {QStringLiteral("trackpadGestures"), Settings::value(Settings::Server::TrackpadGestures).toBool()},
      {QStringLiteral("fileDragDrop"), Settings::value(Settings::Server::EnableFileDragDrop).toBool()},
      {QStringLiteral("clipboard"), Settings::value(Settings::Server::EnableClipboard).toBool()},
      {QStringLiteral("touchIdInMenuBar"), Settings::value(Settings::Server::TouchIdInMenuBar).toBool()},
  };
  const auto host = ui->lineHostname->text().trimmed();
  QJsonObject client{
      {QStringLiteral("invertHorizontalScroll"), Settings::value(Settings::Client::InvertXScroll).toBool()},
      {QStringLiteral("invertVerticalScroll"), Settings::value(Settings::Client::InvertYScroll).toBool()},
      {QStringLiteral("host"), host},
  };
#ifdef Q_OS_MACOS
  QPointer<MainWindow> self(this);
  client[QStringLiteral("screenUnlock")] = screenunlock::hasPassword([self](bool) {
    QMetaObject::invokeMethod(
        qApp,
        [self]() {
          if (self)
            self->updatePanel();
        },
        Qt::QueuedConnection
    );
  });
  if (!m_screenUnlockError.isEmpty())
    client[QStringLiteral("screenUnlockError")] = m_screenUnlockError;
#endif
  state[QStringLiteral("client")] = client;

  const auto ownName = Settings::value(Settings::Core::ComputerName).toString();
  QJsonArray servers;
  for (const auto &server : m_browser->servers()) {
    if (server.name.compare(ownName, Qt::CaseInsensitive) == 0)
      continue;
    auto detail = server.host;
    if (!server.addresses.isEmpty())
      detail += QStringLiteral(" (%1)").arg(server.addresses.join(QStringLiteral(", ")));
    servers.append(QJsonObject{
        {QStringLiteral("name"), server.name},
        {QStringLiteral("address"), server.address()},
        {QStringLiteral("detail"), detail},
        {QStringLiteral("canSetAsClient"), server.controlPort != 0},
    });
    const bool fpMatch = m_routeFingerprint.isValid() && server.matchesFingerprint(m_routeFingerprint.data);
    if (fpMatch || (!state.contains(QStringLiteral("selectedServer")) && server.matches(host)))
      state[QStringLiteral("selectedServer")] = server.address();
  }
  state[QStringLiteral("servers")] = servers;
  if (!m_setAsClientAddress.isEmpty()) {
    QJsonObject request{{QStringLiteral("address"), m_setAsClientAddress}};
    if (!m_setAsClientError.isEmpty())
      request[QStringLiteral("error")] = m_setAsClientError;
    state[QStringLiteral("setAsClient")] = request;
  }

  const int columns = Settings::value(Settings::Server::GridWidth).toInt();
  const int rows = Settings::value(Settings::Server::GridHeight).toInt();
  QJsonArray computers;
  const auto &list = std::as_const(m_serverConfig).computers();
  for (int i = 0; i < list.size(); ++i) {
    const auto &computer = list[i];
    if (computer.isNull())
      continue;
    const bool isServer = computer.name() == m_serverConfig.getServerName();
    computers.append(QJsonObject{
        {QStringLiteral("name"), computer.name()},
        {QStringLiteral("column"), i % columns},
        {QStringLiteral("row"), i / columns},
        {QStringLiteral("isServer"), isServer},
        {QStringLiteral("isConnected"), m_connectedClients.contains(computer.name())},
    });
  }
  state[QStringLiteral("arrangement")] = QJsonObject{
      {QStringLiteral("columns"), columns},
      {QStringLiteral("rows"), rows},
      {QStringLiteral("computers"), computers},
  };

  m_panel->setState(state);
}

void MainWindow::handlePanelAction(const QString &name, const QJsonObject &arguments)
{
  if (name == QStringLiteral("selectMode")) {
    const auto mode = arguments.value(QStringLiteral("mode")).toString();
    if (mode == QStringLiteral("server"))
      ui->rbModeServer->setChecked(true);
    else if (mode == QStringLiteral("client"))
      ui->rbModeClient->setChecked(true);
  } else if (name == QStringLiteral("setLanguage")) {
    const auto selected = arguments.value(QStringLiteral("language")).toString();
    if (selected != QStringLiteral("zh-Hans") && selected != QStringLiteral("en"))
      return;
    const auto language = selected == QStringLiteral("zh-Hans") ? QStringLiteral("zh_CN") : QStringLiteral("en");
    I18N::setLanguage(language);
    Settings::setValue(Settings::Core::Language, language);
    Settings::save();
    updateStatus();
    updatePanel();
  } else if (name == QStringLiteral("setOption")) {
    static const QHash<QString, QString> keys = {
        {QStringLiteral("trackpadGestures"), Settings::Server::TrackpadGestures},
        {QStringLiteral("fileDragDrop"), Settings::Server::EnableFileDragDrop},
        {QStringLiteral("clipboard"), Settings::Server::EnableClipboard},
        {QStringLiteral("touchIdInMenuBar"), Settings::Server::TouchIdInMenuBar},
        {QStringLiteral("invertHorizontalScroll"), Settings::Client::InvertXScroll},
        {QStringLiteral("invertVerticalScroll"), Settings::Client::InvertYScroll},
    };
    const auto option = arguments.value(QStringLiteral("key")).toString();
#ifdef Q_OS_MACOS
    if (option == QStringLiteral("bluetoothProximity")) {
      const bool enabled = arguments.value(QStringLiteral("value")).toBool();
      Settings::setValue(Settings::Gui::BluetoothProximity, enabled);
      if (enabled) {
        m_bluetoothPermissionRequested = true;
        Settings::setValue(Settings::Gui::BluetoothRoutes, true);
      }
      Settings::save();
      setBluetoothNearby(false);
      updateBluetoothRelay();
      if (!enabled && m_bluetoothClientWanted)
        startCoreIfReady();
      return;
    }
    if (option == QStringLiteral("bluetoothRoutes")) {
      const bool enabled = arguments.value(QStringLiteral("value")).toBool();
      const bool wasProximityBlocked = bluetoothProximityBlocked();
      m_bluetoothPermissionRequested = enabled;
      Settings::setValue(Settings::Gui::BluetoothRoutes, enabled);
      if (!enabled)
        m_bluetoothPairing = false;
      if (!enabled)
        Settings::setValue(Settings::Gui::BluetoothProximity, false);
      Settings::save();
      updateBluetoothRelay();
      if (wasProximityBlocked && !enabled && m_bluetoothClientWanted)
        startCoreIfReady();
      updatePanel();
      return;
    }
#endif
    if (option == QStringLiteral("animatedMenuBarIcon")) {
      Settings::setValue(Settings::Gui::AnimatedMenuBarIcon, arguments.value(QStringLiteral("value")).toBool());
      Settings::save();
      updatePanel(); // the panel's menu bar icon follows this setting
      return;
    }
    const auto key = keys.value(option);
    if (key.isEmpty())
      return;
    Settings::setValue(key, arguments.value(QStringLiteral("value")).toBool());
    Settings::save();
    updatePanel();
    // the core takes its options again without disconnecting
    m_coreProcess.reloadConfig();
  } else if (name == QStringLiteral("pickServer")) {
    m_manualHostEntry = false;
    connectToServer(arguments.value(QStringLiteral("address")).toString().trimmed());
  } else if (name == QStringLiteral("setAsClient")) {
    setAsClient(arguments.value(QStringLiteral("address")).toString());
  } else if (name == QStringLiteral("moveComputer")) {
    const int columns = Settings::value(Settings::Server::GridWidth).toInt();
    const int rows = Settings::value(Settings::Server::GridHeight).toInt();
    const auto index = [&](const QString &column, const QString &row) {
      const int c = arguments.value(column).toInt(-1);
      const int r = arguments.value(row).toInt(-1);
      return (c < 0 || r < 0 || c >= columns || r >= rows) ? -1 : r * columns + c;
    };
    const int from = index(QStringLiteral("fromColumn"), QStringLiteral("fromRow"));
    const int to = index(QStringLiteral("toColumn"), QStringLiteral("toRow"));
    // move there, swapping with the computer already in that place
    if (from == to || !m_serverConfig.moveComputer(from, to))
      return;
    m_serverConfig.commit();
    Settings::save();
    updatePanel();
    // the server takes the new arrangement without dropping the clients
    m_coreProcess.reloadConfig();
#ifdef Q_OS_MACOS
  } else if (name == QStringLiteral("setScreenUnlockPassword")) {
    // the client types it into its lock screen after Touch ID on the server
    auto password = arguments.value(QStringLiteral("password")).toString();
    QPointer<MainWindow> self(this);
    screenunlock::storePasswordAsync(password, [self](bool ok, const QString &error) {
      QMetaObject::invokeMethod(
          qApp,
          [self, ok, error]() {
            if (!self)
              return;
            self->m_screenUnlockError = ok ? QString() : error;
            self->updatePanel();
          },
          Qt::QueuedConnection
      );
    });
    password.fill(QChar(u'\0'));
  } else if (name == QStringLiteral("removeScreenUnlockPassword")) {
    QPointer<MainWindow> self(this);
    screenunlock::removePasswordAsync([self]() {
      QMetaObject::invokeMethod(
          qApp,
          [self]() {
            if (!self)
              return;
            self->m_screenUnlockError.clear();
            self->updatePanel();
          },
          Qt::QueuedConnection
      );
    });
#endif
  } else if (name == QStringLiteral("restart")) {
    resetCore();
  } else if (name == QStringLiteral("quit")) {
    quit();
  }
}

void MainWindow::remoteHostChanged(const QString &newRemoteHost)
{
  m_verifiedRoutes.clear();
  m_leadingRouteEndpoint.clear();
  m_leadingRouteRounds = 0;
  m_lateStartupRoute = false;
  if (std::exchange(m_startupRoutes, {}))
    updateStatus();
  m_coreProcess.setRouteOverride({});
  m_routeServer.clear();
  m_routeEndpoint.clear();
  m_handoffRouteEndpoint.clear();
  m_routeFingerprint = {};
#ifdef Q_OS_MACOS
  m_bluetoothNearby = false;
  updateBluetoothRelay();
#endif
  m_routeLocalAddress.clear();
  m_coreProcess.setAddress(newRemoteHost);
  toggleCanRunCore(!newRemoteHost.isEmpty() && ui->rbModeClient->isChecked());
  if (newRemoteHost.isEmpty()) {
    Settings::setValue(Settings::Client::RemoteHost);
  } else {
    Settings::setValue(Settings::Client::RemoteHost, newRemoteHost);
  }
}

void MainWindow::updateIpLabel(const QStringList &addresses)
{
  const auto mode = m_coreProcess.mode();
  if (mode == CoreMode::None) {
    return;
  }

  static const auto colorText = QStringLiteral(R"(<span style="color:%1;">%2</span>)");
  const bool serverStarted = m_coreProcess.isStarted();
  const bool fixedIP = !Settings::value(Settings::Core::Interface).toString().isEmpty();

  if (!fixedIP && addresses.isEmpty() && !serverStarted || (serverStarted && m_serverStartSuggestedIP.isEmpty())) {
    ui->lblIpAddresses->setText(colorText.arg(palette().linkVisited().color().name(), tr("No IP Detected")));
    ui->lblIpAddresses->setToolTip(tr("Unable to detect an IP address. Check your network connection is active."));
    return;
  }

  QString labelText = fixedIP ? tr("Using IP: ") : tr("Suggested IP: ");
  QString toolTipText = tr("<p>If connecting via the hostname fails, try %1</p>");

  const bool filterIpList = (serverStarted || fixedIP);
  const QRegularExpression ipListFilter(filterIpList ? QStringLiteral("(%1)").arg(m_serverStartIPs.join("|")) : "");
  const QStringList ipList = addresses.filter(ipListFilter);

  bool IPValid = true;
  if (filterIpList && (m_serverStartSuggestedIP != m_currentIpAddress) || !ipList.contains(m_serverStartSuggestedIP)) {
    IPValid = !ipList.isEmpty();
  }

  if (IPValid) {
    m_currentIpAddress = ipList.first();
    labelText.append(m_currentIpAddress);
  } else {
    labelText.append(colorText.arg(palette().linkVisited().color().name(), m_serverStartSuggestedIP));
    toolTipText.append(tr("\nA bound IP is now invalid, you may need to restart the server."));
  }

  if (ipList.count() < 2 || fixedIP) {
    toolTipText = toolTipText.arg(tr("the suggested IP."));
  } else {
    toolTipText = toolTipText.arg(tr("one of the following IPs:<br/>%1").arg(ipList.join("<br/>")));
  }

  ui->lblIpAddresses->setText(labelText);
  ui->lblIpAddresses->setToolTip(mode == CoreMode::Server ? toolTipText : QString());
}

void MainWindow::updateTimeoutDelay(int newDelay)
{
  m_statusBar->setConnectionInterval(newDelay);
}

void MainWindow::setHelpFilePath()
{
  const QString appPath = QCoreApplication::applicationDirPath();
  auto buildPath = QString("%1/../docs/HelpMain.md").arg(appPath);
  auto installPath = QString("%1/../share/doc/%2/HelpMain.md").arg(appPath, kAppId);
  if (deskflow::platform::isMac()) {
    installPath = QString("%1/../Resources/docs/HelpMain.md").arg(appPath);
    buildPath = QString("%1/../../../../docs/HelpMain.md").arg(appPath);
  } else if (deskflow::platform::isWindows()) {
    installPath = QString("%1/docs/HelpMain.md").arg(appPath);
  }

  buildPath = QDir::cleanPath(buildPath);
  installPath = QDir::cleanPath(installPath);

  if (QFile::exists(installPath))
    m_helpPath = QUrl::fromLocalFile(installPath);
  else if (QFile::exists(buildPath))
    m_helpPath = QUrl::fromLocalFile(buildPath);
  else
    m_helpPath = kUrlWiki;
}

void MainWindow::showHelpViewer() const
{
  if (m_helpPath.isLocalFile()) {
    HelpDialog dialogHelp(this->centralWidget(), m_helpPath);
    dialogHelp.exec();
  } else {
    QDesktopServices::openUrl(m_helpPath);
  }
}

bool MainWindow::canRunCore() const
{
  const auto mode = m_coreProcess.mode();
  const bool isServer = mode == Settings::CoreMode::Server;
  const bool isClient = mode == Settings::CoreMode::Client;
  return ((isServer || isClient) && (isClient && !ui->lineHostname->text().isEmpty()) || isServer);
}
