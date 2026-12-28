#include "routingProfileController.h"

#include <QCoreApplication>
#include <QDebug>
#include <QTimer>

#include <utility>

namespace {
    // how long to wait for a new version of the exclusions when the previous one is saved
    constexpr int SAVED_PROFILE_TIMEOUT_MS = 5000;
}

RoutingProfileController::RoutingProfileController(const QSharedPointer<AuthController> &authController,
                                                   const QSharedPointer<RegionsModel> &regionsModel,
                                                   const QSharedPointer<SitesModel> &sitesModel,
                                                   const QSharedPointer<RoutingProfileRulesModel> &rulesModel,
                                                   const std::shared_ptr<Settings> &settings, QObject *parent) :
    QObject(parent), m_authController(authController), m_regionsModel(regionsModel), m_sitesModel(sitesModel),
    m_rulesModel(rulesModel), m_settings(settings) {
    connect(m_regionsModel.get(), &RegionsModel::selectedRegionChanged, this,
            [this]() { syncCurrentProfile(true); });
    connect(m_authController.get(), &AuthController::regionsUpdated, this,
            [this]() { syncCurrentProfile(true); });
    connect(m_authController.get(), &AuthController::userInfoUpdated, this,
            [this]() { syncCurrentProfile(!m_authController->isOfflineMode()); });
    connect(m_authController.get(), &AuthController::offlineModeChanged, this,
            [this]() { syncCurrentProfile(!m_authController->isOfflineMode()); });
    connect(m_authController.get(), &AuthController::tokenUpdated, this, [this]() {
        if (!m_authController->isAuthenticated()) {
            m_inFlight.clear();
            m_hasActiveConnectionContext = false;
            m_toggledWhileConnectedWithoutContext = false;
            m_activeServerProfileRef.reset();
            m_appliedActive = false;
            m_appliedProfileId.clear();
            m_appliedRulesCount = 0;
            m_settings->setLastAppliedRouting({});
            m_currentRef.reset();
            m_loadedProfile.reset();
            m_isLoading = false;
            m_loadErrorText.clear();
            m_rulesModel->clear();
            emit stateChanged();
        } else {
            syncCurrentProfile(true);
        }
    });
    connect(m_sitesModel.get(), &SitesModel::splitTunnelingToggled, this, [this]() { emit stateChanged(); });
    connect(m_sitesModel.get(), &SitesModel::routeModeChanged, this, [this]() { emit stateChanged(); });

    syncCurrentProfile(false);
}

bool RoutingProfileController::isBlockedByUserSplitTunneling() const {
    return m_settings->isSitesSplitTunnelingEnabled() &&
           m_settings->routeMode() == Settings::RouteMode::VpnOnlyForwardSites;
}

bool RoutingProfileController::effectivePreferenceFor(const RoutingProfileRef &ref) const {
    if (!ref.isValid())
        return false;
    const std::optional<bool> explicitPref = m_settings->providerRoutingEnabled(ref.id);
    return explicitPref.has_value() ? *explicitPref : ref.defaultEnabled;
}

bool RoutingProfileController::shouldApplyProfile(const RoutingProfileRef &ref) const {
    if (!XrayRouting::isPlatformSupported())
        return false;
    if (!ref.isValid())
        return false;
    if (isBlockedByUserSplitTunneling())
        return false;
    return effectivePreferenceFor(ref);
}

bool RoutingProfileController::isEnabled() const {
    if (!m_currentRef || !isSupportedOnPlatform())
        return false;
    return effectivePreferenceFor(*m_currentRef);
}

bool RoutingProfileController::isEffectivelyEnabled() const {
    if (!m_currentRef)
        return false;
    return shouldApplyProfile(*m_currentRef);
}

bool RoutingProfileController::needsReconnect() const {
    if (m_connectionState != Vpn::ConnectionState::Connected)
        return false;
    if (!isSupportedOnPlatform())
        return false;
    if (!m_hasActiveConnectionContext) {
        return m_toggledWhileConnectedWithoutContext && m_currentRef.has_value();
    }
    if (!m_activeServerProfileRef)
        return false;

    const bool desiredActive = isEffectivelyEnabled();
    if (m_appliedActive != desiredActive)
        return true;

    if (m_appliedActive && m_currentRef && m_appliedProfileId != m_currentRef->id)
        return true;

    return false;
}

int RoutingProfileController::rulesCount() const {
    if (m_loadedProfile)
        return m_loadedProfile->totalRulesCount();
    if (m_appliedActive && m_appliedRulesCount > 0)
        return m_appliedRulesCount;
    return 0;
}

QString RoutingProfileController::localizeRuleCount(int count) {
    if (count == 1)
        return QCoreApplication::translate("RoutingProfileCount1", "%1 rule").arg(count);

    const int lastDigit = count % 10;
    const int secondToLast = (count / 10) % 10;

    if (lastDigit == 1 && secondToLast != 1)
        return QCoreApplication::translate("RoutingProfileCount1", "%1 rules").arg(count);
    if ((lastDigit == 2 || lastDigit == 3 || lastDigit == 4) && secondToLast != 1)
        return QCoreApplication::translate("RoutingProfileCount234", "%1 rules").arg(count);
    return QCoreApplication::translate("RoutingProfileCount", "%1 rules").arg(count);
}

QString RoutingProfileController::summaryText() const {
    if (!isSupportedOnPlatform()) {
        return tr("Not available on this platform");
    }
    if (isBlockedByUserSplitTunneling()) {
        return tr("Inactive in \"only selected sites\" mode");
    }
    const QString stateLabel = isEnabled() ? tr("Enabled") : tr("Disabled");
    const int count = rulesCount();
    if (count > 0) {
        return QStringLiteral("%1 · %2").arg(stateLabel, localizeRuleCount(count));
    }
    return stateLabel;
}

QString RoutingProfileController::statusText() const {
    if (!isSupportedOnPlatform()) {
        return tr("ZloVPN exclusions are not available on this platform yet.");
    }
    if (isBlockedByUserSplitTunneling()) {
        return tr("ZloVPN exclusions are inactive while \"only selected sites through VPN\" mode is enabled.");
    }

    if (m_connectionState == Vpn::ConnectionState::Connected) {
        if (needsReconnect()) {
            if (m_appliedActive && !isEffectivelyEnabled()) {
                return tr("Rules are still active. They will be disabled after reconnecting.");
            }
            return tr("Rules are currently disabled. They will be enabled after reconnecting.");
        }
        if (m_appliedActive) {
            return tr("ZloVPN exclusions are active. Addresses from this list open directly.");
        }
        return tr("ZloVPN exclusions are disabled. The list is saved.");
    }

    if (isEffectivelyEnabled()) {
        return tr("ZloVPN exclusions are enabled. Addresses from this list will open directly when connected.");
    }
    return tr("ZloVPN exclusions are disabled. The list is saved.");
}

void RoutingProfileController::setEnabled(bool enabled) {
    if (!isSupportedOnPlatform() || !m_currentRef)
        return;

    if (effectivePreferenceFor(*m_currentRef) == enabled)
        return;

    m_settings->setProviderRoutingEnabled(m_currentRef->id, enabled);
    if (m_connectionState == Vpn::ConnectionState::Connected && !m_hasActiveConnectionContext) {
        m_toggledWhileConnectedWithoutContext = true;
    }
    emit stateChanged();
}

void RoutingProfileController::refreshCurrentProfile() {
    if (!m_currentRef)
        return;

    const RoutingProfileRef ref = *m_currentRef;
    if (auto exact = m_authController->configCache().routingProfile(ref.id, ref.version)) {
        m_loadedProfile = exact;
        m_loadErrorText.clear();
        m_isLoading = false;
        m_rulesModel->setProfile(m_loadedProfile);
        emit stateChanged();
        return;
    }

    m_loadErrorText.clear();
    m_isLoading = true;
    emit stateChanged();

    resolveProfile(ref, [this, ref](std::optional<RoutingProfile> profile, std::optional<Errors> error,
                                    bool /*fromStaleCache*/) {
        m_isLoading = false;
        if (!m_currentRef || m_currentRef->id != ref.id) {
            emit stateChanged();
            return;
        }
        if (profile) {
            m_loadedProfile = profile;
            m_loadErrorText.clear();
            m_rulesModel->setProfile(m_loadedProfile);
        } else if (error) {
            m_loadErrorText = error->errorMessage.isEmpty() ? tr("Failed to load the exclusions list")
                                                            : error->errorMessage;
        }
        emit stateChanged();
    });
}

void RoutingProfileController::onTranslationsUpdated() {
    m_rulesModel->onTranslationsUpdated();
    emit stateChanged();
}

void RoutingProfileController::onSettingsCleared() {
    m_rulesModel->clear();
    syncCurrentProfile(false);
}

void RoutingProfileController::resolveProfile(const RoutingProfileRef &ref, FetchCallback callback) {
    if (!ref.isValid()) {
        if (callback)
            callback(std::nullopt, std::nullopt, false);
        return;
    }

    auto &cache = m_authController->configCache();
    if (auto exact = cache.routingProfile(ref.id, ref.version)) {
        if (callback)
            callback(exact, std::nullopt, false);
        return;
    }

    const std::optional<RoutingProfile> fallbackCached = cache.routingProfile(ref.id);

    if (m_authController->isOfflineMode() || !m_authController->isAuthenticated() || !m_authController->isSpikeReady()) {
        if (fallbackCached) {
            if (callback)
                callback(fallbackCached, std::nullopt, true);
        } else {
            Errors offlineErr{};
            offlineErr.kind = Errors::Kind::Network;
            offlineErr.errorMessage = tr("No connection to the ZloVPN server");
            if (callback)
                callback(std::nullopt, offlineErr, false);
        }
        return;
    }

    const QString fetchKey = QStringLiteral("%1#%2").arg(ref.id).arg(ref.version);
    auto it = m_inFlight.find(fetchKey);
    if (it != m_inFlight.end()) {
        if (callback && it->isSlow && fallbackCached)
            callback(fallbackCached, std::nullopt, true);
        else if (callback)
            it->callbacks.append(std::move(callback));
        return;
    }

    InFlightFetch &entry = m_inFlight[fetchKey];
    entry.requestedVersion = ref.version;
    if (callback)
        entry.callbacks.append(std::move(callback));

    const QString ifNoneMatch = fallbackCached ? fallbackCached->ref().etag() : QString();
    auto *request = new RoutingProfileRequest(this);

    auto completeAll = [this, fetchKey](std::optional<RoutingProfile> profile, std::optional<Errors> error,
                                        bool fromStaleCache) {
        const auto callbacks = m_inFlight.take(fetchKey).callbacks;
        for (const auto &cb : callbacks) {
            if (cb)
                cb(profile, error, fromStaleCache);
        }
    };

    connect(request, &RoutingProfileRequest::profileArrived, this,
            [this, request, ref, fetchKey, completeAll](const RoutingProfile &profile) {
                request->deleteLater();
                if (!m_inFlight.contains(fetchKey))
                    return;
                m_authController->configCache().saveRoutingProfile(profile);
                qInfo() << "Cached routing profile" << profile.id << "v" << profile.version
                        << "domains:" << profile.domains.size() << "ips:" << profile.ips.size();

                if (m_currentRef && m_currentRef->id == profile.id) {
                    m_loadedProfile = profile;
                    m_loadErrorText.clear();
                    m_rulesModel->setProfile(m_loadedProfile);
                    emit stateChanged();
                }
                completeAll(profile, std::nullopt, false);
            });

    connect(request, &RoutingProfileRequest::notModified, this,
            [this, request, ref, fetchKey, completeAll]() {
                request->deleteLater();
                if (!m_inFlight.contains(fetchKey))
                    return;
                auto cached = m_authController->configCache().routingProfile(ref.id);
                if (cached) {
                    if (m_currentRef && m_currentRef->id == cached->id) {
                        m_loadedProfile = cached;
                        m_loadErrorText.clear();
                        m_rulesModel->setProfile(m_loadedProfile);
                        emit stateChanged();
                    }
                    completeAll(cached, std::nullopt, false);
                } else {
                    Errors err{};
                    err.kind = Errors::Kind::Server;
                    err.errorMessage = tr("Failed to load the exclusions list");
                    completeAll(std::nullopt, err, false);
                }
            });

    connect(request, &RoutingProfileRequest::errorOccurred, this,
            [this, request, ref, fetchKey, completeAll](const Errors &errors) {
                request->deleteLater();
                if (!m_inFlight.contains(fetchKey))
                    return;
                qWarning() << "Failed to fetch routing profile" << ref.id << "status" << errors.statusCode
                           << errors.errorMessage;

                if (errors.statusCode == 404) {
                    m_authController->forgetRoutingProfile(ref.id);
                    if (m_currentRef && m_currentRef->id == ref.id) {
                        m_currentRef.reset();
                        m_loadedProfile.reset();
                        m_rulesModel->clear();
                        emit stateChanged();
                    }
                    completeAll(std::nullopt, errors, false);
                    return;
                }

                const bool transient =
                        errors.kind == Errors::Kind::Network || errors.kind == Errors::Kind::Server;
                if (transient) {
                    if (auto cached = m_authController->configCache().routingProfile(ref.id)) {
                        qInfo() << "Using cached routing profile" << cached->id << "v" << cached->version
                                << "after transient fetch error";
                        if (m_currentRef && m_currentRef->id == cached->id) {
                            m_loadedProfile = cached;
                            m_loadErrorText.clear();
                            m_rulesModel->setProfile(m_loadedProfile);
                            emit stateChanged();
                        }
                        completeAll(cached, errors, true);
                        return;
                    }
                }

                completeAll(std::nullopt, errors, false);
            });

    m_authController->fetchRoutingProfile(ref.id, request, ifNoneMatch);

    // The user waits for the VPN. The download goes on and the new list is saved for the next time. The timer goes away
    // together with the answered request
    if (fallbackCached) {
        QTimer::singleShot(SAVED_PROFILE_TIMEOUT_MS, request, [this, ref, fetchKey, fallbackCached]() {
            const auto fetch = m_inFlight.find(fetchKey);
            if (fetch == m_inFlight.end())
                return;
            fetch->isSlow = true;
            qInfo() << "Routing profile" << ref.id << "is slow to load, using the saved version"
                    << fallbackCached->version;
            const auto callbacks = std::exchange(fetch->callbacks, {});
            for (const auto &callback : callbacks)
                callback(fallbackCached, std::nullopt, true);
        });
    }
}

void RoutingProfileController::prefetchProfile(const RoutingProfileRef &ref) {
    if (!ref.isValid())
        return;
    if (m_authController->configCache().routingProfile(ref.id, ref.version).has_value())
        return;
    if (m_authController->isOfflineMode() || !m_authController->isAuthenticated() || !m_authController->isSpikeReady())
        return;

    resolveProfile(ref, nullptr);
}

void RoutingProfileController::onConnectionStarting(const std::optional<RoutingProfileRef> &serverProfileRef,
                                                    const std::optional<RoutingProfile> &appliedProfile,
                                                    bool inlineFallback) {
    m_hasActiveConnectionContext = true;
    m_toggledWhileConnectedWithoutContext = false;
    m_activeServerProfileRef = serverProfileRef;

    if (appliedProfile && appliedProfile->isValid()) {
        qInfo() << "ZloVPN exclusions: profile" << appliedProfile->id << "version" << appliedProfile->version << "with"
                << appliedProfile->domains.size() << "domains and" << appliedProfile->ips.size() << "networks";
    } else if (inlineFallback) {
        qInfo() << "ZloVPN exclusions: the rules that came with the config, the profile isn't loaded";
    } else if (serverProfileRef) {
        qInfo() << "ZloVPN exclusions: profile" << serverProfileRef->id << "isn't used, switched on:"
                << effectivePreferenceFor(*serverProfileRef) << "only listed sites:" << isBlockedByUserSplitTunneling();
    } else {
        qInfo() << "ZloVPN exclusions: the server has no profile";
    }

    if (appliedProfile && appliedProfile->isValid()) {
        m_appliedActive = true;
        m_appliedProfileId = appliedProfile->id;
        m_appliedRulesCount = appliedProfile->totalRulesCount();
    } else if (inlineFallback && serverProfileRef && serverProfileRef->isValid()) {
        m_appliedActive = true;
        m_appliedProfileId = serverProfileRef->id;
        m_appliedRulesCount = 0;
    } else {
        m_appliedActive = false;
        m_appliedProfileId.clear();
        m_appliedRulesCount = 0;
    }

    QJsonObject applied { { "active", m_appliedActive }, { "profileId", m_appliedProfileId }, { "rules", m_appliedRulesCount } };
    if (serverProfileRef)
        applied["server"] = serverProfileRef->toJson();
    m_settings->setLastAppliedRouting(applied);

    syncCurrentProfile(false);
}

// The connection was started before the app was opened, or the system has brought it back: the config is the same
void RoutingProfileController::restoreConnectionContext() {
    const QJsonObject applied = m_settings->lastAppliedRouting();
    if (applied.isEmpty())
        return;

    m_hasActiveConnectionContext = true;
    m_appliedActive = applied.value("active").toBool();
    m_appliedProfileId = applied.value("profileId").toString();
    m_appliedRulesCount = applied.value("rules").toInt();
    if (applied.contains("server"))
        m_activeServerProfileRef = RoutingProfileRef::fromJson(applied.value("server").toObject());
}

void RoutingProfileController::onProviderRoutingUnavailable() {
    m_appliedActive = false;
    m_appliedProfileId.clear();
    m_appliedRulesCount = 0;
    emit stateChanged();
}

void RoutingProfileController::onConnectionStateChanged(Vpn::ConnectionState state) {
    m_connectionState = state;
    if (state == Vpn::ConnectionState::Disconnected || state == Vpn::ConnectionState::Error ||
        state == Vpn::ConnectionState::Unknown) {
        m_hasActiveConnectionContext = false;
        m_toggledWhileConnectedWithoutContext = false;
        m_activeServerProfileRef.reset();
        m_appliedActive = false;
        m_appliedProfileId.clear();
        m_appliedRulesCount = 0;
    } else if (state == Vpn::ConnectionState::Connected && !m_hasActiveConnectionContext) {
        restoreConnectionContext();
    }
    syncCurrentProfile(false);
}

std::optional<RoutingProfileRef> RoutingProfileController::computeCurrentRef() const {
    if (m_hasActiveConnectionContext &&
        (m_connectionState == Vpn::ConnectionState::Connected ||
         m_connectionState == Vpn::ConnectionState::Connecting ||
         m_connectionState == Vpn::ConnectionState::Reconnecting ||
         m_connectionState == Vpn::ConnectionState::Preparing)) {
        return m_activeServerProfileRef;
    }

    const QString selectedRegionId = m_regionsModel->getSelectedRegionId();
    if (selectedRegionId.isEmpty())
        return std::nullopt;

    const RegionInfo region = m_regionsModel->getRegionInfo(selectedRegionId);
    if (!region.routingProfiles.isEmpty())
        return region.routingProfiles.first();

    // Fallback in offline mode: check saved servers of this region
    const auto savedServers = m_authController->configCache().servers(selectedRegionId);
    for (const auto &server : savedServers) {
        if (server.routingProfile && server.routingProfile->isValid())
            return server.routingProfile;
    }

    return std::nullopt;
}

void RoutingProfileController::syncCurrentProfile(bool allowNetworkFetch) {
    const std::optional<RoutingProfileRef> nextRef = computeCurrentRef();
    const bool refChanged = m_currentRef != nextRef;
    m_currentRef = nextRef;

    if (!m_currentRef) {
        m_loadedProfile.reset();
        m_isLoading = false;
        m_loadErrorText.clear();
        m_rulesModel->clear();
        emit stateChanged();
        return;
    }

    if (refChanged) {
        m_loadErrorText.clear();
    }

    applyLoadedProfileForCurrentRef();

    if (allowNetworkFetch) {
        // If a newer version of the current profile arrived in /regions while connected, quietly prefetch it
        // into ConfigCache so it is ready on the next manual reconnect without prompting mid-session.
        RoutingProfileRef fetchTarget = *m_currentRef;
        const QString selectedRegionId = m_regionsModel->getSelectedRegionId();
        if (!selectedRegionId.isEmpty()) {
            const RegionInfo region = m_regionsModel->getRegionInfo(selectedRegionId);
            for (const RoutingProfileRef &regionRef : region.routingProfiles) {
                if (regionRef.id == fetchTarget.id && regionRef.version > fetchTarget.version) {
                    fetchTarget = regionRef;
                    break;
                }
            }
        }
        if (!m_authController->configCache().routingProfile(fetchTarget.id, fetchTarget.version)) {
            prefetchProfile(fetchTarget);
        }
    }

    emit stateChanged();
}

void RoutingProfileController::applyLoadedProfileForCurrentRef() {
    if (!m_currentRef)
        return;

    auto &cache = m_authController->configCache();
    std::optional<RoutingProfile> cached = cache.routingProfile(m_currentRef->id, m_currentRef->version);
    if (!cached) {
        cached = cache.routingProfile(m_currentRef->id);
    }

    m_loadedProfile = cached;
    m_rulesModel->setProfile(m_loadedProfile);
}
