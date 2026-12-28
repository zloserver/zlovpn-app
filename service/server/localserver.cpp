#include <QCoreApplication>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>

#include "ipc.h"
#include "localserver.h"
#include "utilities.h"

#include "logger.h"
#include "router.h"

#ifdef Q_OS_WIN
#include "tapcontroller_win.h"

#include <QTimer>

#include <atomic>
#include <chrono>
#include <thread>
#endif

#ifdef Q_OS_MAC
#include "../../client/platforms/macos/daemon/macosfirewall.h"

#include <iostream>
#endif

namespace {
Logger logger("WgDaemonServer");
}

LocalServer::LocalServer(QObject *parent) : QObject(parent), m_ipcServer(this) {
  // Create the server and listen outside of QtRO
  m_server = QSharedPointer<QLocalServer>(new QLocalServer(this));
  m_server->setSocketOptions(QLocalServer::WorldAccessOption);

  if (!m_server->listen(amnezia::getIpcServiceUrl())) {
    qDebug() << QString("Unable to start the server: %1.")
                    .arg(m_server->errorString());
    return;
  }

  // a local domains rule left by a crashed service: on Windows it is in the registry
  Router::setLocalDomainsResolver(false);

  // the rest of what it may have left: a TUN that leads nowhere and a closed firewall
  Utils::killProcessByName(amnezia::permittedProcessPath(amnezia::PermittedProcess::Tun2Socks));
  Router::cleanUpAfterCrash();
#ifdef Q_OS_MAC
  if (MacOSFirewall::isInstalled())
    m_ipcServer.disableKillSwitch();
#endif
#ifdef Q_OS_WIN
  startWatchdog();
#endif

  QObject::connect(
      m_server.data(), &QLocalServer::newConnection, this, [this]() {
        qDebug() << "LocalServer new connection";
        QLocalSocket *socket = m_server->nextPendingConnection();
        m_connectionCount++;
        QObject::connect(socket, &QLocalSocket::disconnected, this, [this]() {
          if (m_connectionCount > 0)
            m_connectionCount--;
          // The app has quit, crashed or was killed. When it only reconnects, the new connection comes before the old
          // one is closed
          if (m_connectionCount == 0)
            cleanupTunnel();
        });

        m_serverNode.addHostSideConnection(socket);

        if (!m_isRemotingEnabled) {
          m_isRemotingEnabled = true;
          m_serverNode.enableRemoting(&m_ipcServer);
          m_serverNode.enableRemoting(&m_tun2socks);
        }
      });

  // Init Mozilla Wireguard Daemon
  if (!server.initialize()) {
    logger.error() << "Failed to initialize the server";
    return;
  }

#ifdef Q_OS_LINUX
  // Signal handling for a proper shutdown.
  QObject::connect(qApp, &QCoreApplication::aboutToQuit,
                   []() { LinuxDaemon::instance()->deactivate(); });
#endif

#ifdef Q_OS_MAC
  // Signal handling for a proper shutdown. The service quits when its launcher is gone
  // (see KeepAliveController.swift), so drop the kill switch and the xray tunnel too.
  QObject::connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() {
    cleanupTunnel();
    MacOSDaemon::instance()->deactivate();
  });
#endif
}

LocalServer::~LocalServer() {
  // the Windows service stops here; a second instance that failed to listen must not touch the tunnel of the first
  if (m_server->isListening()) {
#ifdef Q_OS_WIN
    cleanupTunnel();
    daemon.deactivate();
#else
    Router::setLocalDomainsResolver(false);
#endif
  }
  qDebug() << "Local server stopped";
}

// Gives the computer its network back, whatever state the tunnel is in
void LocalServer::cleanupTunnel() {
  m_ipcServer.amneziaKilled();
  m_tun2socks.stop();
}

#ifdef Q_OS_WIN
// A hung service keeps the filters of the kill switch, and there is no network until a restart of the computer. Windows
// removes them together with the process, ends tun2socks (see Utils::endWithThisProcess) and starts the service again.
// Counts its own seconds, not the clock: sleep of the computer is not a hang
void LocalServer::startWatchdog() {
  static constexpr int kHangSeconds = 60;
  static std::atomic<int> silentSeconds{0};

  auto *timer = new QTimer(this);
  QObject::connect(timer, &QTimer::timeout, this, []() { silentSeconds = 0; });
  timer->start(5000);

  std::thread([]() {
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      // nothing is written to the log: the service may hang in it
      if (++silentSeconds > kHangSeconds)
        TerminateProcess(GetCurrentProcess(), 1);
    }
  }).detach();
}
#endif
