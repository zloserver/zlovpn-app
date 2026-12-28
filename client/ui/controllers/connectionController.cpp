#include "connectionController.h"

#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
#include <QGuiApplication>
#else
#include <QApplication>
#endif
#include <QTimer>
#include <QtConcurrent>

#include <algorithm>

#include "core/controllers/vpnConfigurationController.h"
#include "core/enums/apiEnums.h"
#include "version.h"

#include "amnezia_application.h"

namespace {
    constexpr int FIRST_RECONNECT_DELAY_MS = 1000;
    constexpr int MAX_RECONNECT_DELAY_MS = 30000;
    constexpr int SAME_SERVER_ATTEMPTS = 2;
    // the slowest one, Windows, takes about 10 seconds
    constexpr int CONNECTING_TIMEOUT_MS = 60000;
    // a connection that lives less is brought back with a growing delay
    constexpr int STABLE_CONNECTION_MS = 60000;
    // the tunnel gives up on a server in about 35 seconds; without any result by this time there is nothing to wait for
    constexpr int SERVER_CHECK_TIMEOUT_MS = 60000;
    // how long to wait for the API when there are saved configs to connect with
    constexpr int API_ANSWER_TIMEOUT_MS = 7000;
}

ConnectionController::ConnectionController(const QSharedPointer<ImportController> importController,
                                           const QSharedPointer<AuthController> authController,
                                           const QSharedPointer<RoutingProfileController> &routingProfileController,
                                           const QSharedPointer<RegionsModel> regionsModel,
                                           const QSharedPointer<ServersModel> &serversModel,
                                           const QSharedPointer<ContainersModel> &containersModel,
                                           const QSharedPointer<ClientManagementModel> &clientManagementModel,
                                           const QSharedPointer<VpnConnection> &vpnConnection,
                                           const std::shared_ptr<Settings> &settings, QObject *parent) :
    QObject(parent), m_importController(importController), m_authController(authController),
    m_routingProfileController(routingProfileController), m_regionsModel(regionsModel), m_serversModel(serversModel),
    m_containersModel(containersModel), m_clientManagementModel(clientManagementModel), m_vpnConnection(vpnConnection),
    m_settings(settings) {
    connect(m_vpnConnection.get(), &VpnConnection::connectionStateChanged, this,
            &ConnectionController::onConnectionStateChanged);
    connect(this, &ConnectionController::connectToVpn, m_vpnConnection.get(), &VpnConnection::connectToVpn,
            Qt::QueuedConnection);
    connect(this, &ConnectionController::disconnectFromVpn, m_vpnConnection.get(), &VpnConnection::disconnectFromVpn,
            Qt::QueuedConnection);
    connect(this, &ConnectionController::connectionAbandoned, m_vpnConnection.get(),
            &VpnConnection::releaseStoppedConnection, Qt::QueuedConnection);
    connect(m_vpnConnection.get(), &VpnConnection::providerRoutingUnavailable, this, [this]() {
        m_routingProfileController->onProviderRoutingUnavailable();
        emit connectionNoticeOccurred(tr("Failed to turn on ZloVPN exclusions, connecting without them"));
    });
    connect(m_vpnConnection.get(), &VpnConnection::serverChecked, this, &ConnectionController::onServerChecked);
    connect(m_vpnConnection.get(), &VpnConnection::splitTunnelingFailed, this, [this]() {
        qWarning() << "The VPN is turned off: split tunneling by apps can't be started";
        emit splitTunnelingFailed();
        closeConnection();
    });

    connect(this, &ConnectionController::configFromApiUpdated, this, &ConnectionController::continueConnection);

    connect(m_importController.get(), qOverload<const QString &, bool>(&ImportController::importErrorOccurred), this,
            [this](const QString &errorMessage, bool goToPageHome) {
                if (m_state != Vpn::ConnectionState::Preparing && !m_isAutoReconnecting)
                    return;

                emit connectionErrorOccurred(errorMessage);
                emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
            });

    connect(m_importController.get(), qOverload<ErrorCode, bool>(&ImportController::importErrorOccurred), this,
            [this](const ErrorCode errorCode, bool goToHome) {
                if (m_state != Vpn::ConnectionState::Preparing && !m_isAutoReconnecting)
                    return;

                emit connectionErrorOccurred(errorCode);
                emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
            });

    connect(m_importController.get(), &ImportController::importFinished, this, [this]() {
        m_serversModel->setDefaultServerIndex(0);
        m_serversModel->setProcessedServerIndex(0);
        continueConnection();
    });

    connect(m_authController.get(), &AuthController::tokenUpdated, this, [this]() {
        if (!m_authController->isAuthenticated()) {
            if (isConnected() || isConnectionInProgress())
                qWarning() << "The VPN is turned off: the account is logged out";
            closeConnection();
        }
    });

    connect(m_authController.get(), &AuthController::regionsUpdated, this, [this]() {
        // The home page asks for regions before the session is checked. Auto-connecting on those would race the
        // token refresh with the old token (401 and a logout), so wait for regions loaded with a checked session.
        if (!m_authController->isAuthenticated() && !m_authController->isOfflineMode())
            return;

        // the session may be checked late, when the user has already connected
        if (m_isFirstStart && m_settings->isAutoConnect() && !isConnected() && !isConnectionInProgress()) {
            openConnection();
        }

        m_isFirstStart = false;
    });

    m_autoReconnectTimer.setSingleShot(true);
    connect(&m_autoReconnectTimer, &QTimer::timeout, this, &ConnectionController::autoReconnect);
    m_connectingTimer.setSingleShot(true);
    m_connectingTimer.setInterval(CONNECTING_TIMEOUT_MS);
    connect(&m_connectingTimer, &QTimer::timeout, this, [this]() {
        qWarning() << "Auto reconnect: no result of connecting in" << CONNECTING_TIMEOUT_MS / 1000 << "s";
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Disconnected);
    });

    m_serverCheckTimer.setSingleShot(true);
    m_serverCheckTimer.setInterval(SERVER_CHECK_TIMEOUT_MS);
    connect(&m_serverCheckTimer, &QTimer::timeout, this, [this]() {
        qWarning() << "Server check: no result from the tunnel in" << SERVER_CHECK_TIMEOUT_MS / 1000 << "s";
        m_connectionStateText = connectedStateText();
        emit connectionStateChanged();
    });

    m_state = Vpn::ConnectionState::Disconnected;
}

void ConnectionController::openConnection() {
    stopAutoReconnect();
    startConnection();
}

void ConnectionController::startConnection() {
    // #if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
    //     if (!Utils::processIsRunning(Utils::executable(SERVICE_NAME, false), true))
    //     {
    //         emit connectionErrorOccurred(ErrorCode::AmneziaServiceNotRunning);
    //         return;
    //     }
    // #endif

    /*int serverIndex = m_serversModel->getDefaultServerIndex();
    QJsonObject serverConfig = m_serversModel->getServerConfig(serverIndex);
    auto configVersion = serverConfig.value(config_key::configVersion).toInt();*/

    m_isFirstStart = false;
    emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Preparing);

    ++m_connectionAttemptId;
    m_reconnectPending = false;
    m_serversModel->clearServers();
    m_cachedCandidates.clear();
    clearPendingConfig();

    QString selectedRegionId = m_regionsModel->getSelectedRegionId();
    if (selectedRegionId.isEmpty()) {
        emit connectionErrorOccurred(tr("Region not selected"));
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Disconnected);
        return;
    }

    if (m_authController->isOfflineMode()) {
        connectFromCache(selectedRegionId, false);
        return;
    }

    m_apiAttempts = 0;
    requestConfig(selectedRegionId, m_connectionAttemptId);
}

void ConnectionController::requestConfig(const QString &regionId, quint64 attemptId) {
    m_apiAttempts++;

    // asking for the same server again after it turned out to be unsupported would change nothing
    const QString preferredServerId = m_apiAttempts == 1 ? m_regionsModel->getRequestedServerId() : QString();

    ServerStringRequest *request = new ServerStringRequest(this);
    connect(request, &ServerStringRequest::errorOccurred, this,
            [this, request, regionId, attemptId](const Errors errors) {
                request->deleteLater();
                if (attemptId != m_connectionAttemptId)
                    return;

                // no answer from the API is not a reason to stay offline when we have configs that worked before
                bool apiUnreachable = errors.kind == Errors::Kind::Network || errors.kind == Errors::Kind::Server;
                if (apiUnreachable && !m_authController->configCache().servers(regionId).isEmpty()) {
                    connectFromCache(regionId, true);
                    return;
                }

                // logged out or not paid: more attempts won't help, and the user has to see why
                if (errors.statusCode == 401 || errors.statusCode == 402)
                    stopAutoReconnect();

                emit connectionErrorOccurred(errors.errorMessage);
                emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
            });
    connect(request, &ServerStringRequest::connectionArrived, this,
            [this, request, regionId, attemptId, preferredServerId](const ConnectResult &result) {
                request->deleteLater();
                if (attemptId != m_connectionAttemptId)
                    return;

                // the API picks a random server of the region and may pick one the Xray client can't run
                if (!ConfigCache::isSupported(result.url)) {
                    qWarning() << "Unsupported server config for region" << regionId << ", attempt" << m_apiAttempts;
                    if (m_apiAttempts < MAX_API_ATTEMPTS) {
                        requestConfig(regionId, attemptId);
                        return;
                    }
                    emit connectionErrorOccurred(tr("The servers of this region are not supported by the app"));
                    emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
                    return;
                }

                // the API picks another server when the chosen one is gone from the region
                if (!preferredServerId.isEmpty() && !result.serverId.isEmpty() &&
                    result.serverId != preferredServerId) {
                    emit connectionNoticeOccurred(tr("Server %1 is unavailable, connecting to %2")
                                                          .arg(preferredServerId, result.serverId));
                }

                const bool hasProfileRef = result.routingProfile.has_value() && result.routingProfile->isValid();
                const bool wantProviderRouting =
                        hasProfileRef && m_routingProfileController->shouldApplyProfile(*result.routingProfile);

                if (!wantProviderRouting) {
                    if (hasProfileRef) {
                        // Prefetch quietly so the user can inspect the list even when exclusions are disabled
                        m_routingProfileController->prefetchProfile(*result.routingProfile);
                    }
                    connectWithConfig(regionId, result.url, result.url, result.serverId, result.routingProfile,
                                      std::nullopt, false);
                    return;
                }

                const RoutingProfileRef profileRef = *result.routingProfile;
                m_routingProfileController->resolveProfile(
                        profileRef,
                        [this, attemptId, regionId, result](std::optional<RoutingProfile> profile,
                                                            std::optional<Errors> error, bool fromStaleCache) {
                            if (attemptId != m_connectionAttemptId)
                                return;

                            if (profile) {
                                if (fromStaleCache) {
                                    emit connectionNoticeOccurred(
                                            tr("Failed to update ZloVPN exclusions, using the saved list"));
                                }
                                connectWithConfig(regionId, result.url, result.url, result.serverId,
                                                  result.routingProfile, *profile, false);
                                return;
                            }

                            if (error && (error->statusCode == 401 || error->statusCode == 402)) {
                                stopAutoReconnect();
                                emit connectionErrorOccurred(error->errorMessage);
                                emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
                                return;
                            }

                            if (error && error->statusCode == 404) {
                                emit connectionNoticeOccurred(
                                        tr("ZloVPN exclusions are unavailable for this server, connecting without them"));
                                connectWithConfig(regionId, result.url, result.url, result.serverId, std::nullopt,
                                                  std::nullopt, false);
                                return;
                            }

                            // Transient error and no local cache: retry connect with inline rules on the same server
                            if (XrayRouting::isPlatformSupported() && !result.serverId.isEmpty()) {
                                requestInlineFallback(attemptId, regionId, result);
                                return;
                            }

                            emit connectionNoticeOccurred(
                                    tr("Failed to load ZloVPN exclusions, connecting without them"));
                            connectWithConfig(regionId, result.url, result.url, result.serverId, result.routingProfile,
                                              std::nullopt, false);
                        });
            });

    m_authController->getServerConnectionString(regionId, request, QStringLiteral("profile"), preferredServerId);

    // A blocked API often doesn't refuse but keeps silent. The timer goes away together with the answered request
    const QList<ConfigCache::Server> saved = m_authController->configCache().servers(regionId);
    const bool canUseSaved =
            std::any_of(saved.begin(), saved.end(), [&preferredServerId](const ConfigCache::Server &server) {
                return preferredServerId.isEmpty() || server.serverId == preferredServerId;
            });
    if (canUseSaved) {
        QTimer::singleShot(API_ANSWER_TIMEOUT_MS, request, [this, regionId, attemptId]() {
            if (attemptId != m_connectionAttemptId)
                return;
            qWarning() << "No answer from the API in" << API_ANSWER_TIMEOUT_MS << "ms";
            ++m_connectionAttemptId; // a late answer is not needed
            connectFromCache(regionId, true);
        });
    }
}

void ConnectionController::requestInlineFallback(quint64 attemptId, const QString &regionId,
                                                 const ConnectResult &baseResult) {
    ServerStringRequest *inlineRequest = new ServerStringRequest(this);
    connect(inlineRequest, &ServerStringRequest::errorOccurred, this,
            [this, inlineRequest, attemptId, regionId, baseResult](const Errors &errors) {
                inlineRequest->deleteLater();
                if (attemptId != m_connectionAttemptId)
                    return;

                qWarning() << "Inline routing fallback failed:" << errors.statusCode << errors.errorMessage;
                emit connectionNoticeOccurred(tr("Failed to load ZloVPN exclusions, connecting without them"));
                connectWithConfig(regionId, baseResult.url, baseResult.url, baseResult.serverId,
                                  baseResult.routingProfile, std::nullopt, false);
            });
    connect(inlineRequest, &ServerStringRequest::connectionArrived, this,
            [this, inlineRequest, attemptId, regionId, baseResult](const ConnectResult &inlineResult) {
                inlineRequest->deleteLater();
                if (attemptId != m_connectionAttemptId)
                    return;

                if (inlineResult.url.isEmpty() || !ConfigCache::isSupported(inlineResult.url)) {
                    emit connectionNoticeOccurred(tr("Failed to load ZloVPN exclusions, connecting without them"));
                    connectWithConfig(regionId, baseResult.url, baseResult.url, baseResult.serverId,
                                      baseResult.routingProfile, std::nullopt, false);
                    return;
                }

                // Keep clean baseResult.url for ConfigCache while using inlineResult.url for this session
                connectWithConfig(regionId, baseResult.url, inlineResult.url, baseResult.serverId,
                                  baseResult.routingProfile, std::nullopt, true);
            });

    m_authController->getServerConnectionString(regionId, inlineRequest, QStringLiteral("inline"), baseResult.serverId);
}

void ConnectionController::connectFromCache(const QString &regionId, bool announce) {
    m_cachedCandidates = m_authController->configCache().servers(regionId);
    if (m_cachedCandidates.isEmpty()) {
        emit connectionErrorOccurred(tr("No saved settings for this region"));
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
        return;
    }

    const QString preferredServerId = m_regionsModel->getRequestedServerId();
    const auto preferred = std::find_if(
            m_cachedCandidates.begin(), m_cachedCandidates.end(),
            [&preferredServerId](const ConfigCache::Server &server) { return server.serverId == preferredServerId; });

    if (!preferredServerId.isEmpty() && preferred == m_cachedCandidates.end()) {
        emit connectionNoticeOccurred(
                tr("No saved settings for server %1, connecting to another one of this region").arg(preferredServerId));
    } else {
        // the chosen server goes first, the rest stay as a fallback
        if (!preferredServerId.isEmpty())
            std::rotate(m_cachedCandidates.begin(), preferred, preferred + 1);
        if (announce)
            emit connectionNoticeOccurred(tr("No connection to the ZloVPN server, connecting with saved settings"));
    }

    m_cachedRegionId = regionId;
    connectNextCachedServer();
}

bool ConnectionController::connectNextCachedServer() {
    if (m_cachedCandidates.isEmpty())
        return false;

    ConfigCache::Server server = m_cachedCandidates.takeFirst();
    qInfo() << "Connecting with a saved config of" << server.host << "for region" << m_cachedRegionId;
    m_serversModel->clearServers();

    std::optional<RoutingProfile> appliedProfile;
    if (server.routingProfile && m_routingProfileController->shouldApplyProfile(*server.routingProfile)) {
        auto cachedProfile = m_authController->configCache().routingProfile(server.routingProfile->id);
        if (cachedProfile) {
            appliedProfile = cachedProfile;
        } else {
            emit connectionNoticeOccurred(tr("Saved ZloVPN exclusions are unavailable, connecting without them"));
        }
    }

    connectWithConfig(m_cachedRegionId, server.url, server.url, server.serverId, server.routingProfile, appliedProfile,
                      false);
    return true;
}

void ConnectionController::connectWithConfig(const QString &regionId, const QString &cacheUrl,
                                             const QString &connectUrl, const QString &serverId,
                                             const std::optional<RoutingProfileRef> &routingProfileRef,
                                             const std::optional<RoutingProfile> &appliedProfile, bool inlineFallback) {
    m_pendingRegionId = regionId;
    m_pendingUrl = cacheUrl;
    m_pendingConnectUrl = connectUrl;
    m_pendingServerId = serverId;
    m_pendingRoutingProfileRef = routingProfileRef;
    m_pendingAppliedProfile = appliedProfile;
    m_pendingInlineFallback = inlineFallback;

    if (!m_importController->extractConfigFromData(connectUrl)) {
        emit connectionErrorOccurred(tr("Failed to import config"));
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
        return;
    }

    m_importController->importConfig();
}

void ConnectionController::closeConnection() {
    const bool isNothingStarted = m_isAutoReconnecting || m_state == Vpn::ConnectionState::Preparing;
    stopAutoReconnect();
    ++m_connectionAttemptId;
    m_reconnectPending = false;
    m_cachedCandidates.clear();
    // "Connected" may be on its way already, it must not start auto reconnect again
    clearPendingConfig();
    emit disconnectFromVpn();
    // the VPN is off already, nobody else will report that
    if (isNothingStarted)
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Disconnected);
}

void ConnectionController::clearPendingConfig() {
    m_pendingUrl.clear();
    m_pendingServerId.clear();
    m_pendingRoutingProfileRef.reset();
    m_pendingAppliedProfile.reset();
    m_pendingInlineFallback = false;
    m_isPendingServerChecked = false;
}

void ConnectionController::onServerChecked(const QString &serverId, ServerCheck::State state) {
    // a late answer about the previous connection must not vouch for the server of this one
    if (!m_pendingUrl.isEmpty() ? serverId != m_pendingServerId : m_activeConfig && serverId != m_activeConfig->serverId)
        return;
    if (state == m_serverCheck)
        return;
    m_serverCheck = state;
    if (state != ServerCheck::State::Unknown && state != ServerCheck::State::Checking)
        m_serverCheckTimer.stop();

    if (state == ServerCheck::State::NoAnswer)
        qWarning() << "Server check:" << serverId << state;
    else
        qInfo() << "Server check:" << serverId << state;

    if (m_pendingUrl.isEmpty() && m_activeConfig && m_activeConfig->isServerChecked) {
        if (state == ServerCheck::State::Answered)
            rememberConnectedServer();
        else if (state == ServerCheck::State::NoAnswer)
            m_authController->configCache().moveServerToEnd(m_activeConfig->regionId, m_activeConfig->cacheUrl);
    }

    if (m_state == Vpn::ConnectionState::Connected) {
        m_connectionStateText = connectedStateText();
        emit connectionStateChanged();
    }
}

void ConnectionController::rememberConnectedServer() {
    m_authController->configCache().rememberServer(m_activeConfig->regionId, m_activeConfig->cacheUrl,
                                                   m_activeConfig->serverId, m_activeConfig->routingProfileRef);
    qInfo() << "Saved config of" << m_activeConfig->serverId << "for region" << m_activeConfig->regionId;
}

QString ConnectionController::connectedStateText() const {
    switch (m_serverCheck) {
        case ServerCheck::State::NoAnswer: return tr("The server doesn't answer");
        case ServerCheck::State::NoInternet: return tr("No internet");
        case ServerCheck::State::Answered: return tr("Connected");
        case ServerCheck::State::Unknown:
        case ServerCheck::State::Checking: break;
    }
    return m_serverCheckTimer.isActive() ? tr("Checking the server...") : tr("Connected");
}

bool ConnectionController::isAutoReconnecting() const { return m_isAutoReconnecting; }

void ConnectionController::stopAutoReconnect() {
    m_autoReconnectTimer.stop();
    m_connectingTimer.stop();
    m_isAutoReconnecting = false;
    m_autoReconnectAttempts = 0;
    m_activeConfig.reset();
}

bool ConnectionController::isUnexpectedStop(Vpn::ConnectionState state) const {
#ifdef AMNEZIA_DESKTOP
    // the config is forgotten when the user turns the VPN off
    return m_activeConfig && !m_reconnectPending && m_settings->isAutoReconnect() &&
            (state == Vpn::ConnectionState::Disconnected || state == Vpn::ConnectionState::Error ||
             state == Vpn::ConnectionState::Unknown);
#else
    Q_UNUSED(state);
    return false;
#endif
}

void ConnectionController::scheduleAutoReconnect() {
    // a failure may be reported by several signals
    if (m_autoReconnectTimer.isActive())
        return;

    if (m_connectedTimer.isValid() && m_connectedTimer.elapsed() > STABLE_CONNECTION_MS)
        m_autoReconnectAttempts = 0;
    m_connectedTimer.invalidate();
    m_connectingTimer.stop();
    m_isAutoReconnecting = true;

    const int delay = std::min(MAX_RECONNECT_DELAY_MS, FIRST_RECONNECT_DELAY_MS << std::min(m_autoReconnectAttempts, 5));
    ++m_autoReconnectAttempts;
    qWarning() << "Auto reconnect: the VPN has stopped by itself, state" << m_state << "error" << getLastConnectionError()
               << ", attempt" << m_autoReconnectAttempts << "in" << delay << "ms";
    m_autoReconnectTimer.start(delay);

    // after everybody has got the state that is being handled now
    QTimer::singleShot(0, this, [this]() {
        if (m_isAutoReconnecting && m_autoReconnectTimer.isActive())
            emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Reconnecting);
    });
}

void ConnectionController::autoReconnect() {
    if (!m_activeConfig)
        return;

    // The same server at once, without the API: it may be out of reach while the VPN is down. If that doesn't help, the
    // usual way: the API picks a server, saved ones are tried without it
    if (m_autoReconnectAttempts > SAME_SERVER_ATTEMPTS) {
        startConnection();
        return;
    }
    ++m_connectionAttemptId;
    m_cachedCandidates.clear();
    m_serversModel->clearServers();
    const ActiveConfig config = *m_activeConfig;
    connectWithConfig(config.regionId, config.cacheUrl, config.connectUrl, config.serverId, config.routingProfileRef,
                      config.appliedProfile, config.inlineFallback);
}

void ConnectionController::reconnect() {
    if (m_isAutoReconnecting && (m_autoReconnectTimer.isActive() || m_state == Vpn::ConnectionState::Preparing)) {
        openConnection(); // between the attempts there is no connection to wait for
    } else if (isConnected() || isConnectionInProgress()) {
        ++m_connectionAttemptId;
        m_reconnectPending = true;
        m_cachedCandidates.clear();
        emit disconnectFromVpn();
    } else {
        openConnection();
    }
}

ErrorCode ConnectionController::getLastConnectionError() { return m_vpnConnection->lastError(); }

void ConnectionController::onConnectionStateChanged(Vpn::ConnectionState state, bool getLastError) {
    // iOS reports "Disconnected" for every saved configuration at the start, and a reset kills the requests in flight
    if (state != m_state && (state == Vpn::ConnectionState::Connected || state == Vpn::ConnectionState::Disconnected))
        amnApp->resetNetworkConnections();
    m_state = state;

    // Moving to another network ("Reconnecting") doesn't make the server unknown. The result may come before "Connected"
    if (state != Vpn::ConnectionState::Connected && state != Vpn::ConnectionState::Reconnecting) {
        m_serverCheck = ServerCheck::State::Unknown;
        m_serverCheckTimer.stop();
    }

    m_isConnected = false;
    m_connectionStateText = tr("Connecting...");
    switch (state) {
        case Vpn::ConnectionState::Connected: {
            if (!m_pendingUrl.isEmpty()) {
                m_activeConfig = ActiveConfig { m_pendingRegionId, m_pendingUrl, m_pendingConnectUrl, m_pendingServerId,
                                                m_pendingRoutingProfileRef, m_pendingAppliedProfile,
                                                m_pendingInlineFallback, m_isPendingServerChecked };
                clearPendingConfig();
                // Remember the config for connecting without the API once it is known to work. Where nobody checks that,
                // "connected" has to be enough
                if (!m_activeConfig->isServerChecked || m_serverCheck == ServerCheck::State::Answered)
                    rememberConnectedServer();
                else
                    m_serverCheckTimer.start();
            }
            m_cachedCandidates.clear();
            if (m_isAutoReconnecting)
                qInfo() << "Auto reconnect: the VPN is back";
            m_isAutoReconnecting = false;
            m_autoReconnectTimer.stop();
            m_connectingTimer.stop();
            m_connectedTimer.start();
            m_isConnectionInProgress = false;
            m_isConnected = true;
            m_connectionStateText = connectedStateText();
            break;
        }
        case Vpn::ConnectionState::Connecting: {
            m_isConnectionInProgress = true;
            if (m_isAutoReconnecting)
                m_connectingTimer.start();
            break;
        }
        case Vpn::ConnectionState::Reconnecting: {
            m_isConnectionInProgress = true;
            m_connectionStateText = tr("Reconnecting...");
            break;
        }
        case Vpn::ConnectionState::Disconnected: {
            m_isConnectionInProgress = false;
            m_connectionStateText = tr("Connect");
            if (m_reconnectPending) {
                m_reconnectPending = false;
                QTimer::singleShot(0, this, &ConnectionController::openConnection);
            } else if (isUnexpectedStop(state)) {
                scheduleAutoReconnect();
            } else {
                emit connectionAbandoned();
            }
            break;
        }
        case Vpn::ConnectionState::Disconnecting: {
            m_isConnectionInProgress = true;
            m_connectionStateText = tr("Disconnecting...");
            break;
        }
        case Vpn::ConnectionState::Preparing: {
            m_isConnectionInProgress = true;
            m_connectionStateText = tr("Preparing...");
            break;
        }
        case Vpn::ConnectionState::Error: {
            m_reconnectPending = false;
            m_isConnectionInProgress = false;
            m_connectionStateText = tr("Connect");
            // a saved server of the region failed: try the next saved one before reporting
            if (!m_cachedCandidates.isEmpty()) {
                m_autoReconnectTimer.stop(); // the same failure may have started it
                QTimer::singleShot(0, this, [this, attemptId = m_connectionAttemptId]() {
                    if (attemptId != m_connectionAttemptId)
                        return;
                    emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Preparing);
                    connectNextCachedServer();
                });
                break;
            }
            if (isUnexpectedStop(state)) {
                scheduleAutoReconnect();
                break;
            }
            if (getLastError)
                emit connectionErrorOccurred(getLastConnectionError());
            emit connectionAbandoned();
            break;
        }
        case Vpn::ConnectionState::Unknown: {
            m_reconnectPending = false;
            m_isConnectionInProgress = false;
            m_connectionStateText = tr("Connect");
            if (isUnexpectedStop(state)) {
                scheduleAutoReconnect();
                break;
            }
            if (getLastError)
                emit connectionErrorOccurred(getLastConnectionError());
            break;
        }
    }
    m_routingProfileController->onConnectionStateChanged(state);
    emit connectionStateChanged();
}

void ConnectionController::onCurrentContainerUpdated() {
    if (m_isConnected || m_isConnectionInProgress) {
        emit reconnectWithUpdatedContainer(tr("Settings updated successfully, reconnnection..."));
        openConnection();
    } else {
        emit reconnectWithUpdatedContainer(tr("Settings updated successfully"));
    }
}

void ConnectionController::onTranslationsUpdated() {
    // get translated text of current state
    onConnectionStateChanged(getCurrentConnectionState());
}

Vpn::ConnectionState ConnectionController::getCurrentConnectionState() { return m_state; }

QString ConnectionController::connectionStateText() const { return m_connectionStateText; }

void ConnectionController::toggleConnection() {
    qInfo() << "Connect button pressed in state" << m_state << "in progress" << m_isConnectionInProgress << "offline mode"
            << m_authController->isOfflineMode();
    if (isConnectionInProgress()) {
        closeConnection();
    } else if (isConnected()) {
        closeConnection();
    } else {
        openConnection();
    }
}

bool ConnectionController::isConnectionInProgress() const { return m_isConnectionInProgress; }

bool ConnectionController::isConnected() const { return m_isConnected; }

bool ConnectionController::isProtocolConfigExists(const QJsonObject &containerConfig, const DockerContainer container) {
    for (Proto protocol: ContainerProps::protocolsForContainer(container)) {
        QString protocolConfig = containerConfig.value(ProtocolProps::protoToString(protocol))
                                         .toObject()
                                         .value(config_key::last_config)
                                         .toString();

        if (protocolConfig.isEmpty()) {
            return false;
        }
    }
    return true;
}

void ConnectionController::continueConnection() {
    int serverIndex = m_serversModel->getDefaultServerIndex();
    QJsonObject serverConfig = m_serversModel->getServerConfig(serverIndex);
    auto configVersion = serverConfig.value(config_key::configVersion).toInt();

    if (!m_serversModel->data(serverIndex, ServersModel::Roles::HasInstalledContainers).toBool()) {
        emit noInstalledContainers();
        emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Disconnected);
        return;
    }

    DockerContainer container = qvariant_cast<DockerContainer>(
            m_serversModel->data(serverIndex, ServersModel::Roles::DefaultContainerRole));

    if (!m_containersModel->isSupportedByCurrentPlatform(container)) {
        emit connectionErrorOccurred(tr("The selected protocol is not supported on the current platform"));
        return;
    }

    if (container == DockerContainer::None) {
        emit connectionErrorOccurred(tr("VPN Protocols is not installed.\n Please install VPN container at first"));
        return;
    }

    QSharedPointer<ServerController> serverController(new ServerController(m_settings));
    VpnConfigurationsController vpnConfigurationController(m_settings, serverController);

    QJsonObject containerConfig = m_containersModel->getContainerConfig(container);
    ServerCredentials credentials = m_serversModel->getServerCredentials(serverIndex);
    const quint64 attemptId = m_connectionAttemptId;
    ErrorCode errorCode = updateProtocolConfig(container, credentials, containerConfig, serverController);
    if (attemptId != m_connectionAttemptId)
        return; // it runs an event loop, and the user has cancelled this attempt meanwhile
    if (errorCode != ErrorCode::NoError) {
        emit connectionErrorOccurred(errorCode);
        return;
    }

    auto dns = m_serversModel->getDnsPair(serverIndex);

    auto vpnConfiguration =
            vpnConfigurationController.createVpnConfiguration(dns, serverConfig, containerConfig, container, errorCode);
    if (errorCode != ErrorCode::NoError) {
        emit connectionErrorOccurred(tr("unable to create configuration"));
        return;
    }

    // Apply or strip provider routing strictly on the transient vpnConfiguration copy (never mutating saved config)
    const QString xrayKey = ProtocolProps::key_proto_config_data(Proto::Xray);
    const QString ssXrayKey = ProtocolProps::key_proto_config_data(Proto::SSXray);
    const QString activeXrayKey = vpnConfiguration.contains(xrayKey)     ? xrayKey
                                  : vpnConfiguration.contains(ssXrayKey) ? ssXrayKey
                                                                         : QString();
    std::optional<RoutingProfile> actualAppliedProfile;
    bool actualInlineFallback = false;
    if (!activeXrayKey.isEmpty()) {
        const bool onlyForwardMode = m_settings->isSitesSplitTunnelingEnabled() &&
                                     m_settings->routeMode() == Settings::RouteMode::VpnOnlyForwardSites;
        const bool canApplyProviderRouting = XrayRouting::isPlatformSupported() && !onlyForwardMode;

        QJsonObject xrayData = vpnConfiguration.value(activeXrayKey).toObject();
        if (m_pendingInlineFallback && canApplyProviderRouting) {
            actualInlineFallback = true;
        } else if (m_pendingAppliedProfile && m_pendingAppliedProfile->isValid() && canApplyProviderRouting) {
            xrayData = XrayRouting::applyProviderRouting(xrayData, *m_pendingAppliedProfile);
            actualAppliedProfile = m_pendingAppliedProfile;
        } else {
            xrayData = XrayRouting::stripProviderRouting(xrayData);
        }
        vpnConfiguration.insert(activeXrayKey, xrayData);
    }
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    m_isPendingServerChecked = !activeXrayKey.isEmpty();
#endif
    // the log of the tunnel names the server by it, not by its address
    vpnConfiguration.insert(config_key::serverId, m_pendingServerId);

    m_routingProfileController->onConnectionStarting(m_pendingRoutingProfileRef, actualAppliedProfile,
                                                     actualInlineFallback);

    emit connectToVpn(serverIndex, credentials, container, vpnConfiguration);
}

ErrorCode ConnectionController::updateProtocolConfig(const DockerContainer container,
                                                     const ServerCredentials &credentials, QJsonObject &containerConfig,
                                                     QSharedPointer<ServerController> serverController) {
    QFutureWatcher<ErrorCode> watcher;

    if (serverController.isNull()) {
        serverController.reset(new ServerController(m_settings));
    }

    QFuture<ErrorCode> future =
            QtConcurrent::run([this, container, &credentials, &containerConfig, &serverController]() {
                ErrorCode errorCode = ErrorCode::NoError;
                if (!isProtocolConfigExists(containerConfig, container)) {
                    VpnConfigurationsController vpnConfigurationController(m_settings, serverController);
                    errorCode = vpnConfigurationController.createProtocolConfigForContainer(credentials, container,
                                                                                            containerConfig);
                    if (errorCode != ErrorCode::NoError) {
                        return errorCode;
                    }
                    m_serversModel->updateContainerConfig(container, containerConfig);

                    errorCode = m_clientManagementModel->appendClient(
                            container, credentials, containerConfig,
                            QString("Admin [%1]").arg(QSysInfo::prettyProductName()), serverController);
                    if (errorCode != ErrorCode::NoError) {
                        return errorCode;
                    }
                }
                return errorCode;
            });

    QEventLoop wait;
    connect(&watcher, &QFutureWatcher<ErrorCode>::finished, &wait, &QEventLoop::quit);
    watcher.setFuture(future);
    wait.exec();

    return watcher.result();
}
