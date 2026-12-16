#ifndef ROUTINGPROFILERULESMODEL_H
#define ROUTINGPROFILERULESMODEL_H

#include <QAbstractListModel>
#include <QList>
#include <QString>

#include <optional>

#include "core/routingProfile.h"

class RoutingProfileRulesModel : public QAbstractListModel {
    Q_OBJECT

    Q_PROPERTY(QString category READ category WRITE setCategory NOTIFY categoryChanged)
    Q_PROPERTY(QString searchQuery READ searchQuery WRITE setSearchQuery NOTIFY searchQueryChanged)
    Q_PROPERTY(int domainCount READ domainCount NOTIFY rulesChanged)
    Q_PROPERTY(int ipCount READ ipCount NOTIFY rulesChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY rulesChanged)
    Q_PROPERTY(int visibleCount READ rowCount NOTIFY filterChanged)

public:
    enum Roles {
        LabelRole = Qt::UserRole + 1,
        SubtitleRole,
        RawRole,
    };

    explicit RoutingProfileRulesModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    QString category() const { return m_category; }
    void setCategory(const QString &category);

    QString searchQuery() const { return m_searchQuery; }
    void setSearchQuery(const QString &query);

    int domainCount() const { return m_domainRules.size(); }
    int ipCount() const { return m_ipRules.size(); }
    int totalCount() const { return m_domainRules.size() + m_ipRules.size(); }

    void setProfile(const std::optional<RoutingProfile> &profile);
    void clear();

public slots:
    void onTranslationsUpdated();

signals:
    void categoryChanged();
    void searchQueryChanged();
    void rulesChanged();
    void filterChanged();

protected:
    QHash<int, QByteArray> roleNames() const override;

private:
    void rebuildFormattedRules();
    void rebuildFiltered();

    std::optional<RoutingProfile> m_profile;
    QString m_category{QStringLiteral("domain")};
    QString m_searchQuery;

    QList<XrayRouting::FormattedRule> m_domainRules;
    QList<XrayRouting::FormattedRule> m_ipRules;
    QList<int> m_filteredIndices;
};

#endif // ROUTINGPROFILERULESMODEL_H
