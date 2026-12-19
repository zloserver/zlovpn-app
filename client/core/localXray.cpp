#include "core/localXray.h"

#include <QDebug>

#if defined(Q_OS_IOS) || defined(Q_OS_ANDROID)
#include <QDir>
#include <QStandardPaths>
#include <QTemporaryFile>
#else
#include <QFileInfo>
#include <QProcess>

#include "utilities.h"
#endif

#if defined(Q_OS_IOS)
// libwg-go.a, the same library the network extension uses
extern "C" {
extern char *LibXrayRunXray(const char *datDir, const char *configPath, int64_t maxMemory);
extern char *LibXrayTestXray(const char *datDir, const char *configPath);
extern char *LibXrayStopXray();
}
#elif defined(Q_OS_ANDROID)
#include "platforms/android/android_controller.h"
#endif

LocalXray::LocalXray() = default;

LocalXray::~LocalXray() { stop(); }

#if defined(Q_OS_IOS) || defined(Q_OS_ANDROID)

namespace {
    // the library reads configs only from files, and only during the call: the file is gone afterwards
    bool runWithConfigFile(const QByteArray &config, bool (*run)(const QString &path)) {
        const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        QDir().mkpath(cacheDir);
        QTemporaryFile file(cacheDir + "/ping-XXXXXX.json");
        if (!file.open() || file.write(config) != config.size() || !file.flush()) {
            qWarning() << "Can't write the Xray config for pings";
            return false;
        }
        return run(file.fileName());
    }

#if defined(Q_OS_IOS)
    // the library answers with an empty string when all is well
    bool isSuccess(char *error) {
        const bool isOk = error && *error == '\0';
        free(error);
        return isOk;
    }
#endif
}

bool LocalXray::isValid(const QByteArray &config) {
    return runWithConfigFile(config, [](const QString &path) {
#if defined(Q_OS_IOS)
        return isSuccess(LibXrayTestXray("", QFile::encodeName(path).constData()));
#else
        return AndroidController::instance()->testLocalXray(path);
#endif
    });
}

bool LocalXray::start(const QByteArray &config) {
    stop();
    m_isRunning = runWithConfigFile(config, [](const QString &path) {
#if defined(Q_OS_IOS)
        if (isSuccess(LibXrayRunXray("", QFile::encodeName(path).constData(), 0)))
            return true;
        free(LibXrayStopXray());
        return false;
#else
        return AndroidController::instance()->startLocalXray(path);
#endif
    });
    if (!m_isRunning)
        qWarning() << "Xray for pings did not start";
    return m_isRunning;
}

void LocalXray::stop() {
    if (!m_isRunning)
        return;
    m_isRunning = false;
#if defined(Q_OS_IOS)
    free(LibXrayStopXray());
#else
    AndroidController::instance()->stopLocalXray();
#endif
}

bool LocalXray::isRunning() const { return m_isRunning; }

#else

namespace {
    std::unique_ptr<QProcess> launch(const QStringList &arguments, const QByteArray &config) {
        const QString path = Utils::xrayPath();
        if (!QFileInfo::exists(path)) {
            qWarning() << "Xray for pings is missing:" << path;
            return nullptr;
        }

        auto process = std::make_unique<QProcess>();
        process->setStandardOutputFile(QProcess::nullDevice());
        process->setStandardErrorFile(QProcess::nullDevice());
        process->start(path, arguments);
        if (!process->waitForStarted(3000)) {
            qWarning() << "Xray for pings did not start:" << process->errorString();
            return nullptr;
        }
        process->write(config);
        process->closeWriteChannel();
        return process;
    }
}

bool LocalXray::isValid(const QByteArray &config) {
    const auto process = launch({"run", "-test", "-c", "stdin:"}, config);
    if (!process)
        return false;
    if (!process->waitForFinished(3000)) {
        process->kill();
        process->waitForFinished(1000);
        return false;
    }
    return process->exitStatus() == QProcess::NormalExit && process->exitCode() == 0;
}

bool LocalXray::start(const QByteArray &config) {
    stop();
    m_process = launch({"run", "-c", "stdin:"}, config);
    return m_process != nullptr;
}

void LocalXray::stop() {
    if (!m_process)
        return;
    m_process->kill();
    m_process->waitForFinished(1000);
    m_process.reset();
}

bool LocalXray::isRunning() const { return m_process && m_process->state() == QProcess::Running; }

#endif
