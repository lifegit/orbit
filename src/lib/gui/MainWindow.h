/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2024 - 2026 Chris Rizzitello <sithord48@gmail.com>
 * SPDX-FileCopyrightText: (C) 2012 - 2024 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2008 Volker Lanz <vl@fidra.de>
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <functional>
#include <memory>
#include <optional>

#include <QMainWindow>
#include <QProcess>
#include <QHash>
#include <QElapsedTimer>
#include "OrbitRemoteControl.h"
#include <QRegularExpression>
#include <QSystemTrayIcon>
#include <QUrl>

#include "VersionChecker.h"
#include "common/Constants.h"
#include "config/ServerConfig.h"
#include "gui/core/CoreProcess.h"
#include "gui/core/NetworkMonitor.h"
#include "net/Fingerprint.h"

#include <QTimer>

#ifdef Q_OS_MACOS
#include "gui/OSXHelpers.h"
#endif

class QAction;
class QMenu;
class QLocalServer;

class DeskflowApplication;
class LogDock;
class ModeCard;
class QComboBox;
class OrbitPanel;
namespace orbit::discovery {
class Advertiser;
class Browser;
} // namespace orbit::discovery
namespace orbit::remote {
class Listener;
class Request;
class Sender;
} // namespace orbit::remote
class StatusBar;

namespace Ui {
class MainWindow;
}

namespace deskflow::gui::ipc {
class DaemonIpcClient;
}

class MainWindow : public QMainWindow
{
  using ConnectionState = deskflow::core::ConnectionState;
  using CoreMode = Settings::CoreMode;
  using CoreProcess = deskflow::gui::CoreProcess;
  using NetworkMonitor = deskflow::gui::NetworkMonitor;
  using ProcessState = deskflow::core::ProcessState;

  Q_OBJECT

public:
  enum class LogLevel
  {
    Error,
    Info
  };

public:
  explicit MainWindow();
  ~MainWindow() override;

  [[nodiscard]] CoreMode coreMode() const
  {
    return m_coreProcess.mode();
  }
  void open();
  ServerConfig &serverConfig()
  {
    return m_serverConfig;
  }

  void hide();

protected:
  void changeEvent(QEvent *e) override;
  bool eventFilter(QObject *obj, QEvent *event) override;

private:
  /**
   * @brief updateText Update all text not in the UI
   */
  void updateText();
  void toggleLogVisible(bool visible);

  void settingsChanged(const QString &key = QString());
  void serverConfigSaving();
  void coreProcessError(CoreProcess::Error error);
  void coreConnectionStateChanged(ConnectionState state);
  void coreProcessStateChanged(ProcessState state);

  void trayIconActivated(QSystemTrayIcon::ActivationReason reason);
  void serverConnectionConfigureClient(const QString &clientName);

  void clearSettings();
  void openAboutDialog();
  void openGetNewVersionUrl() const;
  void openSettings();
  void startCore();
  void updateServerPicker();
  void serverPicked(int index);
  void updateAdvertising();
  void updateConfigureButtons();
  void startCoreIfReady();
  void tryAutoStart();
  void updatePanel();
  void sendPanelState();
  void handlePanelAction(const QString &name, const QJsonObject &arguments);
  void connectToServer(const QString &address);
  void probeServerRoutes();
  std::function<void()> requestBluetoothRouteProbe(std::function<void(std::optional<orbit::remote::RouteSample>)> completion);
  void probeStartupRoutes();
#ifdef Q_OS_MACOS
  void updateBluetoothRelay();
  void confirmBluetoothPeer(const QString &hex, const QString &name);
  bool m_bluetoothPairing = false;
  QSet<QString> m_bluetoothRejected;
  bool m_bluetoothTrustPromptOpen = false;
  unsigned m_bluetoothTrustRevision = 0;
  void setBluetoothNearby(bool nearby);
  bool m_bluetoothNearby = false;
#endif
  std::optional<qint64> bluetoothRouteRtt() const;
  bool bluetoothProximityBlocked() const;
  void finishStartupRoutes();
  void scheduleRouteRetry();
  //! Asks the Orbit server at @p address (found with Bonjour) to become a
  //! client of this Mac, which becomes the server
  void setAsClient(const QString &address);
  void setAsClientFinished(bool ok, const QString &error);
  //! Server: shows that a computer is connecting, for at least @p ms
  void showClientConnecting(int ms);
  void clientConnectingEnded();
  //! Another Orbit asks this Mac to become its client
  void handleBecomeClientRequest(orbit::remote::Request *request);
  void becomeClientOf(const QString &server);
  void stopCore();
  bool saveServerConfig();
  void resetCore();

  void showMyFingerprint();
  void updateSecurityIcon(bool visible);
  void updateNetworkInfo();

  void coreModeToggled(bool checked);
  void updateModeControls();
  void updateModeControlLabels();
  std::unique_ptr<Ui::MainWindow> ui;

  void createMenuBar();
  void setupTrayIcon();
  void applyConfig();
  void setTrayIcon();
  void handleUnrecognisedClient(const QString &clientName);
  void handleConnectionRefused(deskflow::core::ConnectionRefusal reason);
  void handlePeerFingerprint(const QString &fingerprint);
  //! Asks whether to trust a computer connecting for the first time
  bool askToTrustPeer(bool isClient, const QString &peerName);
  void handleMissingKeyboardLayouts(const QString &layouts);
  void closeEvent(QCloseEvent *event) override;
  //! Quits Orbit, whatever "close to tray" says
  void quit();
  bool m_quitting = false;
  bool maybeHideToTray();
  void secureSocket(bool secureSocket);
  void connectSlots();
  void handleLogLine(const QString &line);
  void updateFingerprintButton();
  void updateComputerName();
  void saveSettings() const;
  void showConfigureServer(const QString &message);
  void showConfigureClient();
  void restoreWindow();
  void setupControls();
  void showFirstConnectedMessage();
  void updateStatus();
  void showAndActivate();
  void showHostNameEditor();
  void setHostName();
  void daemonIpcClientConnectionFailed();
  void toggleCanRunCore(bool enableButtons);
  void remoteHostChanged(const QString &newRemoteHost);
  void updateIpLabel(const QStringList &addresses);
  void updateTimeoutDelay(int newDelay);
#ifdef Q_OS_MACOS
  void onSystemWake();
#endif
  void setHelpFilePath();
  void showHelpViewer() const;

  bool canRunCore() const;

  /**
   * @brief trustedFingerprintDatabase get the FingerprintDatabase for the trusted clients or trusted servers.
   * @return The path to the trusted fingerprint file
   */
  QString trustedFingerprintDatabase() const;

  /**
   * @brief generateCertificate Generate a new certificate
   * @return true when successful
   */
  bool generateCertificate();

  Fingerprint m_fingerprint;

  void serverClientsChanged(const QStringList &clients);

  inline static const auto m_guiSocketName = QStringLiteral("%1-gui").arg(kAppId);
  inline static const auto m_nameRegEx = QRegularExpression(QStringLiteral("^[\\w\\-_\\.]{0,255}$"));

  VersionChecker m_versionChecker;
  bool m_secureSocket = false;
  bool m_saveOnExit = true;
  bool m_clientErrorVisible = false;
  ServerConfig m_serverConfig;
  deskflow::gui::CoreProcess m_coreProcess;
  QSet<QString> m_ignoredClients;
  bool m_newClientPromptShowing = false;
  bool m_serverConfigDialogVisible = false;
  QSize m_expandedSize = QSize();
  QStringList m_checkedClients;
  QStringList m_checkedServers;
  QSystemTrayIcon *m_trayIcon = nullptr;
  QLocalServer *m_guiDupeChecker = nullptr;
  deskflow::gui::ipc::DaemonIpcClient *m_daemonIpcClient = nullptr;

  LogDock *m_logDock;
  ModeCard *m_serverCard = nullptr;
  ModeCard *m_clientCard = nullptr;

  // Bonjour: a server advertises itself, a client lists the servers it finds
  orbit::discovery::Advertiser *m_advertiser = nullptr;
  orbit::discovery::Browser *m_browser = nullptr;
  QTimer *m_routeProbeTimer = nullptr;
  QTimer *m_routeRefreshTimer = nullptr;
  QTimer *m_awdlBulkCooldownTimer = nullptr;
  QTimer *m_awdlDisconnectTimer = nullptr;
  bool m_bulkTransferActive = false;
  bool m_awdlDisconnectExpired = false;
  int m_routeProbeBackoffMs = 4000;
  QElapsedTimer m_lastRouteRestartTime;
  QElapsedTimer m_lastBrowserRefreshTime;
  QString m_dataChannelEndpoint;
  QTimer *m_routeChangeTimer = nullptr;
  bool m_routeChangePending = false;
  QString m_routeServer;
  QString m_routeEndpoint;
  QString m_handoffRouteEndpoint;
  QString m_leadingRouteEndpoint;
  int m_leadingRouteRounds = 0;
  QHash<QString, QElapsedTimer> m_verifiedRoutes;
  bool recordVerifiedRoute(const QString &endpoint);
  quint64 m_bluetoothProbeID = 0;
  std::function<void(std::optional<orbit::remote::RouteSample>)> m_bluetoothProbeCompletion;
#ifdef Q_OS_MACOS
  QObject *m_bluetoothPermission = nullptr;
  bool m_bluetoothAvailable = false;
  bool m_bluetoothPermissionRequested = false;
  const char *m_bluetoothStatus = nullptr;
  const char *m_bluetoothRelayError = nullptr;
  QProcess *m_bluetoothRelay = nullptr;
  QProcess *m_awdlRelay = nullptr;
  QStringList m_awdlArguments;
  int m_awdlListenersReady = 0;
  void updateAwdlRelay(const QStringList &arguments);
  bool prepareAwdlRoute(const QString &address);
  QString activeClientRouteKind() const;
  void publishDataRoutes();
  void updateAwdlDiscoveryState();
  bool m_activeWifiUnstable = false;
  int m_stableWifiRounds = 0;
  bool m_bluetoothClientWanted = false;
  QStringList m_bluetoothRelayArguments;
  QProcessEnvironment m_bluetoothRelayEnvironment;
  QByteArray m_bluetoothFingerprint;
  std::optional<qint64> m_bluetoothRtt;
#endif
  QString m_routeLocalAddress;
  QStringList m_serverRouteAddresses;
  QString m_routePeerAddress;
  quint64 m_activeRouteProbeId = 0;
  std::function<void(std::optional<orbit::remote::RouteSample>)> m_activeRouteProbeCompletion;
  Fingerprint m_routeFingerprint;
  bool m_routeProbeRunning = false;
  struct StartupRoutes;
  std::shared_ptr<StartupRoutes> m_startupRoutes;
  bool m_lateStartupRoute = false;

  QComboBox *m_serverPicker = nullptr;
  bool m_manualHostEntry = false;
  // a server takes commands from other Orbits; "Set as client" sends one
  orbit::remote::Listener *m_remoteListener = nullptr;
  orbit::remote::Sender *m_remoteSender = nullptr;
  QString m_setAsClientAddress; // the found server asked, while waiting or failed
  QString m_setAsClientError;
  QString m_setAsClientName;
  // server: a computer is connecting, until it is connected or this times out
  QTimer *m_clientConnectingTimer = nullptr;
  bool m_expectingClient = false; // set as client: it connects once this server runs
  static constexpr int kSetAsClientConnectTime = 30000;
  bool m_startWhenStopped = false; // start the core once the previous one has stopped

  // the menu bar panel holds the whole interface; this window stays hidden
  OrbitPanel *m_panel = nullptr;
  QStringList m_connectedClients;
  bool m_panelUpdatePending = false;
  // why the screen unlock password was not stored, shown in the panel
  QString m_screenUnlockError;
  StatusBar *m_statusBar = nullptr;

  // Window Menu
  QMenu *m_menuFile = nullptr;
  QMenu *m_menuEdit = nullptr;
  QMenu *m_menuView = nullptr;
  QMenu *m_menuHelp = nullptr;

  // Window Actions
  QAction *m_actionAbout = nullptr;
  QAction *m_actionMinimize = nullptr;
  QAction *m_actionQuit = nullptr;
  QAction *m_actionTrayQuit = nullptr;
  QAction *m_actionRestore = nullptr;
  QAction *m_actionSettings = nullptr;
  QAction *m_actionStartCore = nullptr;
  QAction *m_actionRestartCore = nullptr;
  QAction *m_actionStopCore = nullptr;
  QAction *m_actionShowHelp = nullptr;

  // Network monitoring
  NetworkMonitor *m_networkMonitor = nullptr;
  QString m_currentIpAddress;

  // Server IP strategy optimization
  QStringList m_serverStartIPs;
  QString m_serverStartSuggestedIP;
  QUrl m_helpPath;
};
