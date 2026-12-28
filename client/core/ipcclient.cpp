#include "ipcclient.h"
#include <QElapsedTimer>
#include <QRemoteObjectNode>
#include <QRemoteObjectPendingCallWatcher>
#include <QUuid>

IpcClientEvents *IpcClientEvents::m_instance = nullptr;

IpcClientEvents *IpcClientEvents::Instance() {
    if (!m_instance) {
        m_instance = new IpcClientEvents();
    }

    return m_instance;
}


IpcClient *IpcClient::m_instance = nullptr;

IpcClient::IpcClient(QObject *parent) : QObject(parent) { m_uuid = QUuid::createUuid(); }

IpcClient::~IpcClient() {
    if (m_localSocket)
        m_localSocket->close();
}

bool IpcClient::isSocketConnected() const { return m_isSocketConnected; }

IpcClient *IpcClient::Reinitialize(QObject *parent) {
  if (m_instance && m_instance->m_ipcClient) {
        m_instance->m_ipcClient->connectionClose(m_instance->m_uuid);
        // delete m_instance;
    }

    m_instance = new IpcClient(parent);
    if (!m_instance->isSocketConnected()) {
        if (!IpcClient::init(m_instance)) {
            qWarning() << "Error occurred when init IPC client";
            return nullptr;
        }

        connect(m_instance->Interface().get(), &IpcInterfaceReplica::splitTunnelingFailed, IpcClientEvents::Instance(),
                &IpcClientEvents::splitTunnelingFailed);
    }

    return m_instance;
}

IpcClient *IpcClient::Instance() { return m_instance; }

QSharedPointer<IpcInterfaceReplica> IpcClient::Interface() {
    if (!Instance())
        return nullptr;
    return Instance()->m_ipcClient;
}

QSharedPointer<IpcProcessTun2SocksReplica> IpcClient::InterfaceTun2Socks() {
    if (!Instance())
        return nullptr;
    return Instance()->m_Tun2SocksClient;
}

void IpcClient::logWhenDone(const QString &step, const QRemoteObjectPendingCall &call, qsizetype expected) {
    // The service takes the calls one by one, so this one begins when the previous one is over. The time of the calls
    // that aren't logged goes to the next one that is
    static QElapsedTimer previousDone;
    QElapsedTimer sent;
    sent.start();

    auto *watcher = new QRemoteObjectPendingCallWatcher(call, Instance());
    connect(watcher, &QRemoteObjectPendingCallWatcher::finished, watcher, [step, expected, sent, watcher]() {
        const qint64 duration = previousDone.isValid() ? qMin(sent.elapsed(), previousDone.elapsed()) : sent.elapsed();
        previousDone.start();
        if (watcher->error() != QRemoteObjectPendingCall::NoError || watcher->returnValue().toInt() < expected) {
            qWarning().noquote() << "Connecting: the service has failed:" << step << watcher->returnValue().toInt() << "of"
                                 << expected << "in" << duration << "ms";
        } else {
            qInfo().noquote() << "Connecting:" << step << "done in" << duration << "ms";
        }
        watcher->deleteLater();
    });
}

bool IpcClient::init(IpcClient *instance) {
    m_instance = instance;

    Instance()->m_localSocket = new QLocalSocket(Instance());
    connect(Instance()->m_localSocket.data(), &QLocalSocket::connected, &Instance()->m_ClientNode, []() {
        Instance()->m_ClientNode.addClientSideConnection(Instance()->m_localSocket.data());

        Instance()->m_ipcClient.reset(Instance()->m_ClientNode.acquire<IpcInterfaceReplica>());
        Instance()->m_ipcClient->waitForSource(1000);

        if (!Instance()->m_ipcClient->isReplicaValid()) {
            qWarning() << "IpcClient replica is not connected!";
        }

        Instance()->m_Tun2SocksClient.reset(Instance()->m_ClientNode.acquire<IpcProcessTun2SocksReplica>());
        Instance()->m_Tun2SocksClient->waitForSource(1000);

        if (!Instance()->m_Tun2SocksClient->isReplicaValid()) {
            qWarning() << "IpcClient::m_Tun2SocksClient replica is not connected!";
        }

        Instance()->m_ipcClient->connectionEstablished(Instance()->m_uuid);
    });

    connect(Instance()->m_localSocket, &QLocalSocket::disconnected,
            [instance]() {
                instance->m_isSocketConnected = false;
                // the previous client is disconnected on purpose, see Reinitialize()
                if (instance == m_instance)
                    emit IpcClientEvents::Instance()->serviceLost();
            });

    Instance()->m_localSocket->connectToServer(amnezia::getIpcServiceUrl());
    Instance()->m_localSocket->waitForConnected();

    if (!Instance()->m_ipcClient) {
        qDebug() << "IpcClient::init failed";
        return false;
    }

    qDebug() << "IpcClient::init succeed";
    qDebug() << "IpcClient::isReplicaValid: " << Instance()->m_ipcClient->isReplicaValid()
             << " tun2socks: " << Instance()->m_Tun2SocksClient->isReplicaValid();

    return (Instance()->m_ipcClient->isReplicaValid() && Instance()->m_Tun2SocksClient->isReplicaValid());
}

QSharedPointer<PrivilegedProcess> IpcClient::CreatePrivilegedProcess() {
    if (!Instance()->m_ipcClient || !Instance()->m_ipcClient->isReplicaValid()) {
        qWarning() << "IpcClient::createPrivilegedProcess : IpcClient IpcClient "
                      "replica is not valid";
        return nullptr;
    }

    QRemoteObjectPendingReply<int> futureResult = Instance()->m_ipcClient->createPrivilegedProcess();
    futureResult.waitForFinished(5000);

    int pid = futureResult.returnValue();

    auto pd = QSharedPointer<ProcessDescriptor>(new ProcessDescriptor());
    Instance()->m_processNodes.insert(pid, pd);

    pd->localSocket.reset(new QLocalSocket(pd->replicaNode.data()));

    connect(pd->localSocket.data(), &QLocalSocket::connected, pd->replicaNode.data(), [pd]() {
        pd->replicaNode->addClientSideConnection(pd->localSocket.data());

        IpcProcessInterfaceReplica *repl = pd->replicaNode->acquire<IpcProcessInterfaceReplica>();
        PrivilegedProcess *priv = static_cast<PrivilegedProcess *>(repl);
        pd->ipcProcess.reset(priv);
        if (!pd->ipcProcess) {
            qWarning() << "Acquire PrivilegedProcess failed";
        } else {
            pd->ipcProcess->waitForSource(1000);
            if (!pd->ipcProcess->isReplicaValid()) {
                qWarning() << "PrivilegedProcess replica is not connected!";
            }

            QObject::connect(pd->ipcProcess.data(), &PrivilegedProcess::destroyed, pd->ipcProcess.data(),
                             [pd]() { pd->replicaNode->deleteLater(); });
        }
    });
    pd->localSocket->connectToServer(amnezia::getIpcProcessUrl(pid));
    pd->localSocket->waitForConnected();

    auto processReplica = QSharedPointer<PrivilegedProcess>(pd->ipcProcess);
    return processReplica;
}
