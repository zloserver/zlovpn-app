#ifndef ROUTINGPROFILECONTROLLER_H
#define ROUTINGPROFILECONTROLLER_H

#include <QHash>
#include <QObject>
#include <QSharedPointer>
#include <QString>

#include <functional>
#include <memory>
#include <optional>

#include "core/routingProfile.h"
#include "errorParser.h"
#include "protocols/vpnprotocol.h"
#include "settings.h"
#include "ui/controllers/authController.h"
#include "ui/models/regionsModel.h"
#include "ui/models/routingProfileRulesModel.h"
#include "ui/models/sites_model.h"

class RoutingProfileController : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool hasProfile READ hasProfile NOTIFY stateChanged)
    Q_PROPERTY(bool isSupportedOnPlatform READ isSupportedOnPlatform CONSTANT)
    Q_PROPERTY(bool isBlockedByUserSplitTunneling READ isBlockedByUserSplitTunneling NOTIFY stateChanged)
    Q_PROPERTY(bool isEnabled READ isEnabled WRITE setEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool isEffectivelyEnabled READ isEffectivelyEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool isApplied READ isApplied NOTIFY stateChanged)
    Q_PROPERTY(bool needsReconnect READ needsReconnect NOTIFY stateChanged)
    Q_PROPERTY(bool isLoading READ isLoading NOTIFY stateChanged)
    Q_PROPERTY(bool isLoaded READ isLoaded NOTIFY stateChanged)
    Q_PROPERTY(bool hasLoadError READ hasLoadError NOTIFY stateChanged)
    Q_PROPERTY(QString loadErrorText READ loadErrorText NOTIFY stateChanged)
    Q_PROPERTY(QString profileId READ profileId NOTIFY stateChanged)
    Q_PROPERTY(QString profileName READ profileName NOTIFY stateChanged)
    Q_PROPERTY(int profileVersion READ profileVersion NOTIFY stateChanged)
    Q_PROPERTY(int rulesCount READ rulesCount NOTIFY stateChanged)
    Q_PROPERTY(int domainCount READ domainCount NOTIFY stateChanged)
    Q_PROPERTY(int ipCount READ ipCount NOTIFY stateChanged)
    Q_PROPERTY(QString summaryText READ summaryText NOTIFY stateChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY stateChanged)

public:
    using FetchCallback = std::function<void(std::optional<RoutingProfile> profile, std::optional<Errors> error,
                                             bool fromStaleCache)>;

    explicit RoutingProfileController(const QSharedPointer<AuthController> &authController,
                                      const QSharedPointer<RegionsModel> &regionsModel,
                                      const QSharedPointer<SitesModel> &sitesModel,
                                      const QSharedPointer<RoutingProfileRulesModel> &rulesModel,
                                      const std::shared_ptr<Settings> &settings, QObject *parent = nullptr);

    bool hasProfile() const { return m_currentRef.has_value(); }
    bool isSupportedOnPlatform() const { return XrayRouting::isPlatformSupported(); }
    bool isBlockedByUserSplitTunneling() const;
    bool isEnabled() const;
    bool isEffectivelyEnabled() const;
    bool isApplied() const { return m_appliedActive; }
    bool needsReconnect() const;
    bool isLoading() const { return m_isLoading; }
    bool isLoaded() const { return m_loadedProfile.has_value(); }
    bool hasLoadError() const { return !m_loadErrorText.isEmpty(); }
    QString loadErrorText() const { return m_loadErrorText; }

    QString profileId() const { return m_currentRef ? m_currentRef->id : QString(); }
    QString profileName() const { return m_currentRef ? m_currentRef->name : QString(); }
    int profileVersion() const { return m_currentRef ? m_currentRef->version : 0; }
    int rulesCount() const;
    int domainCount() const { return m_loadedProfile ? m_loadedProfile->domains.size() : 0; }
    int ipCount() const { return m_loadedProfile ? m_loadedProfile->ips.size() : 0; }

    QString summaryText() const;
    QString statusText() const;

    // Evaluation helpers for ConnectionController
    bool effectivePreferenceFor(const RoutingProfileRef &ref) const;
    bool shouldApplyProfile(const RoutingProfileRef &ref) const;

    // Fetches a profile (or serves immediately from ConfigCache when version matches).
    // On network/5xx failure falls back to an older cached version of the same profile (fromStaleCache=true).
    // On 404 forgets the stale profile binding and cache.
    void resolveProfile(const RoutingProfileRef &ref, FetchCallback callback);
    void prefetchProfile(const RoutingProfileRef &ref);

    // Tracks the actually applied state of the running tunnel
    void onConnectionStarting(const std::optional<RoutingProfileRef> &serverProfileRef,
                              const std::optional<RoutingProfile> &appliedProfile, bool inlineFallback);
    void onConnectionStateChanged(Vpn::ConnectionState state);
    // The rules were dropped from the connection being set up
    void onProviderRoutingUnavailable();

public slots:
    void setEnabled(bool enabled);
    void refreshCurrentProfile();
    void onTranslationsUpdated();
    void onSettingsCleared();

signals:
    void stateChanged();

private:
    struct InFlightFetch {
        int requestedVersion{0};
        bool isSlow{false};
        QList<FetchCallback> callbacks;
    };

    std::optional<RoutingProfileRef> computeCurrentRef() const;
    void syncCurrentProfile(bool allowNetworkFetch);
    void applyLoadedProfileForCurrentRef();
    void restoreConnectionContext();
    static QString localizeRuleCount(int count);

    QSharedPointer<AuthController> m_authController;
    QSharedPointer<RegionsModel> m_regionsModel;
    QSharedPointer<SitesModel> m_sitesModel;
    QSharedPointer<RoutingProfileRulesModel> m_rulesModel;
    std::shared_ptr<Settings> m_settings;

    Vpn::ConnectionState m_connectionState{Vpn::ConnectionState::Disconnected};
    bool m_hasActiveConnectionContext{false};
    bool m_toggledWhileConnectedWithoutContext{false};
    std::optional<RoutingProfileRef> m_activeServerProfileRef;
    bool m_appliedActive{false};
    QString m_appliedProfileId;
    int m_appliedRulesCount{0};

    std::optional<RoutingProfileRef> m_currentRef;
    std::optional<RoutingProfile> m_loadedProfile;
    bool m_isLoading{false};
    QString m_loadErrorText;

    QHash<QString, InFlightFetch> m_inFlight;
};

#endif // ROUTINGPROFILECONTROLLER_H
