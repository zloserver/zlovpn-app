#include "xrayTrafficLog.h"

#include <QDebug>
#include <QRegularExpression>

namespace
{
    constexpr int kMaxWrittenFailures = 5;
    constexpr int kMinUnansweredRequests = 5;
    constexpr qsizetype kMaxLineSize = 64 * 1024;
    constexpr qsizetype kMaxReasonSize = 200;

    const QLatin1String kOutboundFailed("failed to process outbound traffic > ");
    const QLatin1String kDirectFailed("proxy/freedom: failed to open connection to ");

    // "from tcp:127.0.0.1:54753 accepted tcp:1.2.3.4:443 [direct]", with the inbound's tag "[socks -> direct]"
    QString outboundOf(const QString &line)
    {
        const qsizetype bracket = line.lastIndexOf(QLatin1Char('['));
        if (bracket < 0 || !line.endsWith(QLatin1Char(']'))) {
            return {};
        }
        return line.mid(bracket + 1, line.size() - bracket - 2).section(QLatin1Char(' '), -1);
    }

    // "... > dial tcp 1.2.3.4:443: connect: no route to host] > common/retry: all retry attempts failed"
    QString reasonOf(const QString &line)
    {
        static const QRegularExpression dialError(QStringLiteral(R"(dial (?:tcp|udp)\S* \S+: ([^\]>]+?)(?= transport/|\]| >|$))"));
        const QRegularExpressionMatch match = dialError.match(line);
        return (match.hasMatch() ? match.captured(1) : line.section(kDirectFailed, 1)).left(kMaxReasonSize);
    }
}

QJsonObject XrayTrafficLog::enable(QJsonObject xrayConfig)
{
    // without "access" and "error" Xray writes to its standard output
    xrayConfig.insert(QStringLiteral("log"), QJsonObject { { QStringLiteral("loglevel"), QStringLiteral("info") } });
    return xrayConfig;
}

bool XrayTrafficLog::isEnabled(const QJsonObject &xrayConfig)
{
    return xrayConfig.value(QStringLiteral("log")).toObject()
            == enable({}).value(QStringLiteral("log")).toObject();
}

void XrayTrafficLog::addOutput(const QByteArray &output)
{
    m_incompleteLine += output;
    qsizetype start = 0;
    for (qsizetype end; (end = m_incompleteLine.indexOf('\n', start)) >= 0; start = end + 1) {
        addLine(QString::fromUtf8(m_incompleteLine.constData() + start, end - start).trimmed());
    }
    m_incompleteLine.remove(0, start);
    if (m_incompleteLine.size() > kMaxLineSize) {
        m_incompleteLine.clear();
    }
}

void XrayTrafficLog::addLine(const QString &line)
{
    if (line.contains(QLatin1String(" accepted "))) {
        const QString outbound = outboundOf(line);
        if (outbound == QLatin1String("direct")) {
            m_total.directRequested++;
        } else if (outbound == QLatin1String("proxy")) {
            m_total.vpnRequested++;
        }
    } else if (line.contains(QLatin1String("proxy/freedom: connection opened to "))) {
        m_total.directOpened++;
    } else if (line.contains(kOutboundFailed)) {
        // a page closed before it has opened is not a failure
        if (line.contains(QLatin1String("canceled"))) {
            return;
        }
        if (line.contains(kDirectFailed)) {
            addFailedDirect(line);
        } else if (line.contains(QLatin1String("failed to find an available destination"))) {
            m_total.vpnFailed++;
        }
    } else if (line.startsWith(QLatin1String("Failed to start"))) {
        qWarning().noquote() << "Xray:" << line.left(kMaxReasonSize);
    }
}

void XrayTrafficLog::addFailedDirect(const QString &line)
{
    m_total.directFailed++;
    m_lastReason = reasonOf(line);

    const QString failure = line.section(kDirectFailed, 1).section(QLatin1Char(' '), 0, 0) + QLatin1Char(' ') + m_lastReason;
    if (m_writtenFailures.size() < kMaxWrittenFailures && !m_writtenFailures.contains(failure)) {
        m_writtenFailures.insert(failure);
        qWarning().noquote() << "Split tunneling: a direct connection failed:" << failure;
    }
}

void XrayTrafficLog::report()
{
    if (m_total == m_reported) {
        return;
    }
    qInfo().noquote() << QStringLiteral("Split tunneling: direct connections %1, opened %2, failed %3; through the VPN %4, failed %5")
                                 .arg(m_total.directRequested)
                                 .arg(m_total.directOpened)
                                 .arg(m_total.directFailed)
                                 .arg(m_total.vpnRequested)
                                 .arg(m_total.vpnFailed);

    const int requested = m_total.directRequested - m_reported.directRequested;
    const bool failed = m_total.directFailed > m_reported.directFailed;
    // blocked ones may stay silent for minutes, so many without an answer count as well
    if (m_total.directOpened == m_reported.directOpened && (failed || requested >= kMinUnansweredRequests)) {
        qWarning().noquote() << "Split tunneling: DIRECT CONNECTIONS DON'T WORK, none opened since the last report:"
                             << (failed ? m_lastReason : QStringLiteral("no answer"));
    }
    m_reported = m_total;
    m_writtenFailures.clear();
}
