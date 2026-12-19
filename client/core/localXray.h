#ifndef LOCALXRAY_H
#define LOCALXRAY_H

#include <QByteArray>

#include <memory>

class QProcess;

// An Xray of the app itself, next to the one that carries the VPN and without touching it: a child process on desktop,
// the library inside the app process on mobile (the VPN has its own process there). Only for use without a VPN.
class LocalXray {
public:
    LocalXray();
    ~LocalXray();

    // Configs may hold the user's VPN key: they are not logged and do not stay on the disk
    static bool isValid(const QByteArray &config);
    bool start(const QByteArray &config);
    void stop();
    bool isRunning() const;

private:
#if defined(Q_OS_IOS) || defined(Q_OS_ANDROID)
    bool m_isRunning{};
#else
    std::unique_ptr<QProcess> m_process;
#endif
};

#endif // LOCALXRAY_H
