#ifndef XRAYTRAFFICLOG_H
#define XRAYTRAFFICLOG_H

#include <QByteArray>
#include <QJsonObject>
#include <QSet>
#include <QString>

// Turns the output of Xray into a few log lines that tell whether split tunneling works: how many connections went around
// the tunnel and how many through it, and why the direct ones fail. What the user opens is not written, only the addresses
// of direct connections that failed.
class XrayTrafficLog
{
public:
    // Xray reports opened and failed connections only at the "info" level
    static QJsonObject enable(QJsonObject xrayConfig);
    static bool isEnabled(const QJsonObject &xrayConfig);

    void addOutput(const QByteArray &output);
    // Writes the totals, if there is anything new
    void report();

private:
    struct Counters
    {
        int directRequested = 0;
        int directOpened = 0;
        int directFailed = 0;
        int vpnRequested = 0;
        int vpnFailed = 0;

        bool operator==(const Counters &other) const = default;
    };

    void addLine(const QString &line);
    void addFailedDirect(const QString &line);

    QByteArray m_incompleteLine;
    Counters m_total;
    Counters m_reported;
    QString m_lastReason;
    // failures already written since the last report
    QSet<QString> m_writtenFailures;
};

#endif // XRAYTRAFFICLOG_H
