#include "streamregistry.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QSet>
#include <QtDebug>

#define CONNECT_TIMEOUT_MS 250
#define REPLY_TIMEOUT_MS 500

// The registering and querying processes may be different Moonlight versions
static const QDataStream::Version k_ReplyStreamVersion = QDataStream::Qt_5_6;

static QString serverName(const QString& hostKey)
{
    // A short hash keeps the Unix socket path (temp directory + name) under the 104 bytes macOS allows
    QByteArray hash = QCryptographicHash::hash(hostKey.toLower().toUtf8(), QCryptographicHash::Sha1);
    return "moonlight-stream-" + QString::fromLatin1(hash.toHex().left(16));
}

static bool readReply(QDataStream& in, StreamRegistry::OpenStream* stream)
{
    qint64 pid;
    QString appName;

    in.startTransaction();
    in >> pid >> appName;
    if (!in.commitTransaction()) {
        return false;
    }

    stream->pid = pid;
    stream->appName = appName;
    return true;
}

StreamRegistry::Lookup StreamRegistry::findOpenStream(const QString& hostKey, OpenStream* stream)
{
    QLocalSocket socket;
    socket.connectToServer(serverName(hostKey));
    if (!socket.waitForConnected(CONNECT_TIMEOUT_MS)) {
        return Lookup::None;
    }

    QDataStream in(&socket);
    in.setVersion(k_ReplyStreamVersion);

    QElapsedTimer timer;
    timer.start();
    while (!readReply(in, stream)) {
        qint64 remainingMs = REPLY_TIMEOUT_MS - timer.elapsed();
        if (remainingMs <= 0 || !socket.waitForReadyRead(static_cast<int>(remainingMs))) {
            // The owner may have written everything and disconnected already
            return readReply(in, stream) ? Lookup::Found : Lookup::Unresponsive;
        }
    }

    return Lookup::Found;
}

class StreamRegistrationWorker : public QObject
{
    Q_OBJECT

public:
    explicit StreamRegistrationWorker(const QString& appName)
        : m_AppName(appName) {}

    Q_INVOKABLE bool addHost(const QString& hostKey)
    {
        QString name = serverName(hostKey);
        if (m_ServerNames.contains(name)) {
            return true;
        }

        // The lock file decides who owns a host, because QLocalServer alone cannot: on Windows
        // several servers may listen on one pipe name, and on Unix two processes cleaning up a
        // stale socket could each delete the other's. A stale time of 0 means a live owner's
        // lock is never taken over, while QLockFile still reclaims the lock of a dead owner.
        QString lockPath = QDir(QDir::tempPath()).filePath(name + ".lock");
        QLockFile* lock = new QLockFile(lockPath);
        lock->setStaleLockTime(0);
        if (!lock->tryLock(0)) {
            qWarning() << "Another Moonlight process is registered as the stream for" << hostKey
                       << "- delete" << lockPath << "if no such process is running";
            delete lock;
            return false;
        }

        // Any socket that already exists was left behind by an owner that crashed
        QLocalServer::removeServer(name);

        QLocalServer* server = new QLocalServer(this);
        server->setSocketOptions(QLocalServer::UserAccessOption);
        if (!server->listen(name)) {
            qWarning() << "Unable to register the stream for" << hostKey << ":" << server->errorString();
            delete server;
            delete lock;
            return false;
        }

        connect(server, &QLocalServer::newConnection, this, [this, server] {
            replyToQueries(server);
        });

        m_ServerNames.insert(name);
        m_Servers.append(server);
        m_Locks.append(lock);
        return true;
    }

    Q_INVOKABLE void setAppName(const QString& appName)
    {
        m_AppName = appName;
    }

    Q_INVOKABLE void releaseAll()
    {
        // Close the servers before unlocking, so a new owner never finds our socket
        qDeleteAll(m_Servers);
        m_Servers.clear();
        qDeleteAll(m_Locks);
        m_Locks.clear();
        m_ServerNames.clear();
    }

private:
    void replyToQueries(QLocalServer* server)
    {
        while (QLocalSocket* socket = server->nextPendingConnection()) {
            QByteArray reply;
            QDataStream out(&reply, QIODevice::WriteOnly);
            out.setVersion(k_ReplyStreamVersion);
            out << static_cast<qint64>(QCoreApplication::applicationPid()) << m_AppName;

            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            socket->write(reply);

            // Disconnecting waits for the reply to be written
            socket->disconnectFromServer();
        }
    }

    QString m_AppName;
    QSet<QString> m_ServerNames;
    QList<QLocalServer*> m_Servers;
    QList<QLockFile*> m_Locks;
};

StreamRegistration::StreamRegistration(const QString& appName, QObject* parent)
    : QObject(parent),
      m_Worker(new StreamRegistrationWorker(appName))
{
    m_Thread.setObjectName("StreamRegistration");
    m_Worker->moveToThread(&m_Thread);
    m_Thread.start();
}

StreamRegistration::~StreamRegistration()
{
    QMetaObject::invokeMethod(m_Worker, "releaseAll", Qt::BlockingQueuedConnection);
    m_Thread.quit();
    m_Thread.wait();
    delete m_Worker;
}

bool StreamRegistration::addHost(const QString& hostKey)
{
    bool registered = false;
    QMetaObject::invokeMethod(m_Worker, "addHost", Qt::BlockingQueuedConnection,
                              Q_RETURN_ARG(bool, registered),
                              Q_ARG(QString, hostKey));
    return registered;
}

void StreamRegistration::setAppName(const QString& appName)
{
    QMetaObject::invokeMethod(m_Worker, "setAppName", Qt::BlockingQueuedConnection,
                              Q_ARG(QString, appName));
}

#include "streamregistry.moc"
