#include "routingProfileRulesModel.h"

RoutingProfileRulesModel::RoutingProfileRulesModel(QObject *parent) : QAbstractListModel(parent) {}

int RoutingProfileRulesModel::rowCount(const QModelIndex &parent) const {
    if (parent.isValid())
        return 0;
    return m_filteredIndices.size();
}

QVariant RoutingProfileRulesModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_filteredIndices.size())
        return {};

    const auto &source = (m_category == QStringLiteral("ip")) ? m_ipRules : m_domainRules;
    const int sourceIdx = m_filteredIndices.at(index.row());
    if (sourceIdx < 0 || sourceIdx >= source.size())
        return {};

    const XrayRouting::FormattedRule &rule = source.at(sourceIdx);
    switch (role) {
        case LabelRole:
            return rule.label;
        case SubtitleRole:
            return rule.subtitle;
        case RawRole:
            return rule.raw;
        default:
            return {};
    }
}

void RoutingProfileRulesModel::setCategory(const QString &category) {
    const QString normalized = (category == QStringLiteral("ip")) ? QStringLiteral("ip") : QStringLiteral("domain");
    if (m_category == normalized)
        return;
    m_category = normalized;
    emit categoryChanged();
    rebuildFiltered();
}

void RoutingProfileRulesModel::setSearchQuery(const QString &query) {
    if (m_searchQuery == query)
        return;
    m_searchQuery = query;
    emit searchQueryChanged();
    rebuildFiltered();
}

void RoutingProfileRulesModel::setProfile(const std::optional<RoutingProfile> &profile) {
    if (m_profile == profile)
        return;
    m_profile = profile;
    rebuildFormattedRules();
    emit rulesChanged();
    rebuildFiltered();
}

void RoutingProfileRulesModel::clear() { setProfile(std::nullopt); }

void RoutingProfileRulesModel::onTranslationsUpdated() {
    if (!m_profile)
        return;
    rebuildFormattedRules();
    rebuildFiltered();
}

QHash<int, QByteArray> RoutingProfileRulesModel::roleNames() const {
    return {
        {LabelRole, "label"},
        {SubtitleRole, "subtitle"},
        {RawRole, "raw"},
    };
}

void RoutingProfileRulesModel::rebuildFormattedRules() {
    m_domainRules.clear();
    m_ipRules.clear();
    if (!m_profile)
        return;

    m_domainRules.reserve(m_profile->domains.size());
    for (const QString &raw : m_profile->domains) {
        m_domainRules.append(XrayRouting::formatDomainRule(raw));
    }

    m_ipRules.reserve(m_profile->ips.size());
    for (const QString &raw : m_profile->ips) {
        m_ipRules.append(XrayRouting::formatIpRule(raw));
    }
}

void RoutingProfileRulesModel::rebuildFiltered() {
    beginResetModel();
    m_filteredIndices.clear();

    const auto &source = (m_category == QStringLiteral("ip")) ? m_ipRules : m_domainRules;
    const QString query = m_searchQuery.trimmed().toLower();
    m_filteredIndices.reserve(source.size());

    for (int i = 0; i < source.size(); ++i) {
        if (query.isEmpty() || source.at(i).searchText.contains(query)) {
            m_filteredIndices.append(i);
        }
    }

    endResetModel();
    emit filterChanged();
}
