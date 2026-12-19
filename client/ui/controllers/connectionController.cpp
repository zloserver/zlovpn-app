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
    connect(m_vpnConnection.get(), &VpnConnection::providerRoutingUnavailable, this, [this]() {
        m_routingProfileController->onProviderRoutingUnavailable();
        emit connectionNoticeOccurred(tr("Failed to turn on ZloVPN exclusions, connecting without them"));
    });
    connect(m_vpnConnection.get(), &VpnConnection::splitTunnelingFailed, this, [this]() {
        emit splitTunnelingFailed();
        closeConnection();
    });

    connect(this, &ConnectionController::configFromApiUpdated, this, &ConnectionController::continueConnection);

    connect(m_importController.get(), qOverload<const QString &, bool>(&ImportController::importErrorOccurred), this,
            [this](const QString &errorMessage, bool goToPageHome) {
                if (m_vpnConnection->connectionState() != Vpn::ConnectionState::Preparing)
                    return;

                emit connectionErrorOccurred(errorMessage);
                emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Error, false);
            });

    connect(m_importController.get(), qOverload<ErrorCode, bool>(&ImportController::importErrorOccurred), this,
            [this](const ErrorCode errorCode, bool goToHome) {
                if (m_vpnConnection->connectionState() != Vpn::ConnectionState::Preparing)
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
            closeConnection();
        }
    });

    connect(m_authController.get(), &AuthController::regionsUpdated, this, [this]() {
        // The home page asks for regions before the session is checked. Auto-connecting on those would race the
        // token refresh with the old token (401 and a logout), so wait for regions loaded with a checked session.
        if (!m_authController->isAuthenticated() && !m_authController->isOfflineMode())
            return;

        if (m_isFirstStart && m_settings->isAutoConnect()) {
            openConnection();
        }

        m_isFirstStart = false;
    });

    m_state = Vpn::ConnectionState::Disconnected;
}

void ConnectionController::openConnection() {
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

    emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Preparing);

    ++m_connectionAttemptId;
    m_reconnectPending = false;
    m_serversModel->clearServers();
    m_cachedCandidates.clear();
    m_pendingUrl.clear();
    m_pendingServerId.clear();
    m_pendingRoutingProfileRef.reset();
    m_pendingAppliedProfile.reset();
    m_pendingInlineFallback = false;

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
    ++m_connectionAttemptId;
    m_reconnectPending = false;
    m_cachedCandidates.clear();
    emit disconnectFromVpn();
}

void ConnectionController::reconnect() {
    if (isConnected() || isConnectionInProgress()) {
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
    m_state = state;

    m_isConnected = false;
    m_connectionStateText = tr("Connecting...");
    switch (state) {
        case Vpn::ConnectionState::Connected: {
            amnApp->resetNetworkConnections();
            // the config worked: remember it for connecting without the API
            if (!m_pendingUrl.isEmpty()) {
                m_authController->configCache().rememberServer(m_pendingRegionId, m_pendingUrl, m_pendingServerId,
                                                               m_pendingRoutingProfileRef);
                qInfo() << "Saved config of" << ConfigCache::hostOf(m_pendingUrl) << "for region" << m_pendingRegionId;
                m_pendingUrl.clear();
                m_pendingServerId.clear();
                m_pendingRoutingProfileRef.reset();
                m_pendingAppliedProfile.reset();
                m_pendingInlineFallback = false;
            }
            m_cachedCandidates.clear();
            m_isConnectionInProgress = false;
            m_isConnected = true;
            m_connectionStateText = tr("Connected");
            break;
        }
        case Vpn::ConnectionState::Connecting: {
            m_isConnectionInProgress = true;
            break;
        }
        case Vpn::ConnectionState::Reconnecting: {
            m_isConnectionInProgress = true;
            m_connectionStateText = tr("Reconnecting...");
            break;
        }
        case Vpn::ConnectionState::Disconnected: {
            amnApp->resetNetworkConnections();
            m_isConnectionInProgress = false;
            m_connectionStateText = tr("Connect");
            if (m_reconnectPending) {
                m_reconnectPending = false;
                QTimer::singleShot(0, this, &ConnectionController::openConnection);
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
                QTimer::singleShot(0, this, [this]() {
                    emit m_vpnConnection->connectionStateChanged(Vpn::ConnectionState::Preparing);
                    connectNextCachedServer();
                });
                break;
            }
            if (getLastError)
                emit connectionErrorOccurred(getLastConnectionError());
            break;
        }
        case Vpn::ConnectionState::Unknown: {
            m_reconnectPending = false;
            m_isConnectionInProgress = false;
            m_connectionStateText = tr("Connect");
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
    if (m_state == Vpn::ConnectionState::Preparing) {
        emit preparingConfig();
        return;
    }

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
    ErrorCode errorCode = updateProtocolConfig(container, credentials, containerConfig, serverController);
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
