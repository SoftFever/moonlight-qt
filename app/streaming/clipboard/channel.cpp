#include "channel.h"
#include "clipboardworker.h"

#include <QSslSocket>
#include <QTimer>
#include <QtDebug>

#include "SDL_compat.h"

using namespace Clipboard;

static const int k_MaxReconnects = 5;
static const int k_ReconnectDelayMs = 5000;

// Keeps the socket's own buffer short so control frames never queue behind much DATA
static const qint64 k_SocketHighWater = 256 * 1024;

ClipboardChannel::ClipboardChannel(std::shared_ptr<SharedState> state, const Target& target)
    : m_State(std::move(state)),
      m_Target(target)
{
}

ClipboardChannel::~ClipboardChannel()
{
    qDeleteAll(m_Fetches);
}

void ClipboardChannel::start()
{
    m_Clock.start();

    m_TickTimer = new QTimer(this);
    m_TickTimer->setInterval(250);
    connect(m_TickTimer, &QTimer::timeout, this, &ClipboardChannel::onTick);
    m_TickTimer->start();

    connectSocket();
}

void ClipboardChannel::stop()
{
    m_Stopped = true;
    if (m_Engine && m_Engine->state() != ChannelEngine::Closed) {
        m_Engine->abort("Stream ended");
    }

    // Release everything that belongs to this thread before it stops
    delete m_Socket;
    m_Socket = nullptr;
    delete m_TickTimer;
    m_TickTimer = nullptr;
}

void ClipboardChannel::connectSocket()
{
    QString host = m_Target.address.contains(':') ? "[" + m_Target.address + "]" : m_Target.address;
    ChannelEngine::Listener* listener = this;
    m_Engine = std::make_unique<ChannelEngine>(listener, QString("%1:%2").arg(host).arg(m_Target.httpsPort), m_Target.hello);

    delete m_Socket;
    m_Socket = new QSslSocket(this);
    m_Socket->setSslConfiguration(m_Target.sslConfig);

    connect(m_Socket, &QSslSocket::encrypted, this, [this] {
        m_Engine->start(now());
        flush();
    });
    connect(m_Socket, &QSslSocket::readyRead, this, [this] {
        m_Engine->feed(m_Socket->readAll(), now());
        flush();
    });
    connect(m_Socket, &QSslSocket::bytesWritten, this, [this] {
        flush();
    });
    connect(m_Socket, &QSslSocket::sslErrors, this, [this](const QList<QSslError>& errors) {
        // The host's certificate is self-signed and pinned at pairing, as for NvHTTP
        for (const QSslError& error : errors) {
            if (m_Target.serverCert != error.certificate()) {
                qWarning() << "Clipboard channel: unexpected TLS error" << error.errorString();
                return;
            }
        }
        m_Socket->ignoreSslErrors(errors);
    });
    connect(m_Socket, &QSslSocket::disconnected, this, [this] {
        if (m_Engine && m_Engine->state() != ChannelEngine::Closed) {
            m_Engine->abort("Connection closed by the host");
        }
    });
    connect(m_Socket, &QSslSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        if (m_Engine && m_Engine->state() != ChannelEngine::Closed) {
            m_Engine->abort("Socket error: " + m_Socket->errorString());
        }
    });

    m_Socket->connectToHostEncrypted(m_Target.address, m_Target.httpsPort);
}

void ClipboardChannel::scheduleReconnect(int delayMs)
{
    QTimer::singleShot(delayMs, this, [this] {
        if (!m_Stopped) {
            connectSocket();
        }
    });
}

void ClipboardChannel::flush()
{
    if (m_Socket == nullptr || !m_Engine || m_Socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }

    while (m_Engine->hasOutput() && m_Socket->bytesToWrite() < k_SocketHighWater) {
        m_Socket->write(m_Engine->takeOutput(k_MaxPayload, now()));
    }
}

void ClipboardChannel::onTick()
{
    if (m_Engine) {
        m_Engine->tick(now());
        flush();
    }
}

void ClipboardChannel::engineOpened(const HelloReply& reply)
{
    m_WasOpen = true;
    m_ConflictRetries = 0;
    m_Reconnects = 0;

    QStringList formats;
    for (const QString& format : supportedFormats()) {
        if (reply.formats.contains(format)) {
            formats.append(format);
        }
    }

    qInfo() << "Clipboard channel open; host" << reply.os
            << "host_to_client:" << reply.hostToClient << "client_to_host:" << reply.clientToHost
            << "files:" << reply.files << "formats:" << formats;

    {
        QMutexLocker lock(&m_State->mutex);
        m_State->hostToClient = reply.hostToClient;
        m_State->clientToHost = reply.clientToHost;
        m_State->files = reply.files;
        m_State->maxItemSize = reply.maxItemSize;
        m_State->maxTransferSize = reply.maxTransferSize;
        m_State->formats = formats;
        m_State->syncedRevision = k_NothingSynced;
        m_State->nextGeneration = 1;
        m_State->pending.clear();
        m_State->currentGeneration = 0;
        m_State->currentRevision = -1;
        m_State->currentFormats.clear();
        m_State->hostGeneration = 0;
        m_State->hostFormats.clear();
        m_State->hostUnpulled = false;
        m_State->channelEpoch++;
        m_State->hostEpoch++;
    }

    // The worker sets synced_rev from the pasteboard and only then marks the channel open, so
    // the barrier never acts on a half-initialised channel. Queued calls keep their order, so
    // this reaches the worker before the host's first ANNOUNCE.
    bool hostClipboard = reply.hostClipboard;
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, hostClipboard] {
        worker->channelOpened(hostClipboard);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineClosed(const QString& reason, int httpStatus)
{
    qInfo() << "Clipboard channel closed:" << reason;

    // Requests in flight end with the channel
    for (Fetch* fetch : std::as_const(m_Fetches)) {
        fetch->streams.clear();
        fetch->error = Error::IoError;
        fetch->data.clear();
    }
    m_FetchStreams.clear();
    while (!m_Fetches.isEmpty()) {
        finishFetch(m_Fetches.first());
    }
    for (auto it = m_ForwardStreams.cbegin(); it != m_ForwardStreams.cend(); ++it) {
        Token token = it.value();
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token] {
            worker->requestError(token, Error::IoError);
        }, Qt::QueuedConnection);
    }
    m_ForwardStreams.clear();
    m_TokenStreams.clear();

    if (m_WasOpen) {
        m_WasOpen = false;
        {
            QMutexLocker lock(&m_State->mutex);
            m_State->open = false;
            m_State->pending.clear();
            m_State->hostUnpulled = false;
            m_State->channelEpoch++;
            m_State->hostEpoch++;
        }
        postToSdl(new SdlNotification { SdlNotification::ChannelClosed });
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] {
            worker->channelClosed();
        }, Qt::QueuedConnection);
    }

    // The engine is still on the call stack; the socket goes once the ERROR it queued is out
    QMetaObject::invokeMethod(this, [this] {
        if (m_Socket != nullptr) {
            if (m_Engine) {
                while (m_Engine->hasOutput()) {
                    m_Socket->write(m_Engine->takeOutput(k_MaxPayload, now()));
                }
            }
            m_Socket->disconnectFromHost();
        }
    }, Qt::QueuedConnection);

    if (m_Stopped) {
        return;
    }

    int conflictDelay = httpStatus == 409 ? ChannelEngine::conflictRetryDelayMs(m_ConflictRetries) : -1;
    if (conflictDelay >= 0) {
        m_ConflictRetries++;
        scheduleReconnect(conflictDelay);
    }
    else if (httpStatus == 403 || httpStatus == 401) {
        // 403: clipboard sync is off on the host, for this client, or the host has no channel
        // left; 401: the host does not accept this client (not paired, or disabled)
        showNotice("The host refused clipboard sync for this device");
    }
    else if (httpStatus == 0 && m_Reconnects < k_MaxReconnects) {
        m_Reconnects++;
        scheduleReconnect(k_ReconnectDelayMs);
    }
}

void ClipboardChannel::engineAnnounce(qint64 generation, const QList<AnnouncedFormat>& formats)
{
    QStringList mimes;
    for (const AnnouncedFormat& format : formats) {
        mimes.append(format.mime);
    }
    qInfo() << "Clipboard: host announced generation" << generation << mimes;

    {
        QMutexLocker lock(&m_State->mutex);
        if (generation <= m_State->hostGeneration) {
            return;
        }
        m_State->hostGeneration = generation;
        m_State->hostFormats = formats;
        m_State->hostUnpulled = true;
        m_State->hostEpoch++;
    }

    // Pulls of older generations are pointless now
    cancelFetchesUpTo(generation - 1, Error::StaleGeneration);

    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] {
        worker->hostAnnounced();
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineAnnounceAck(qint64 generation, const QString& status)
{
    SdlNotification* notification = nullptr;
    {
        QMutexLocker lock(&m_State->mutex);
        auto it = m_State->pending.find(generation);
        if (it == m_State->pending.end()) {
            // Never announced, or already resolved
            return;
        }

        bool installed = status == k_AckInstalled;
        notification = new SdlNotification { SdlNotification::AckResolved, it->revision, installed, it->hasFiles };
        if (installed && (m_State->syncedRevision == k_NothingSynced || it->revision > m_State->syncedRevision)) {
            m_State->syncedRevision = it->revision;
        }
        if (installed) {
            // The host now holds this client's content, which supersedes the host's own last
            // announcement (the host sends no CLEAR to the channel it took the clipboard from)
            m_State->hostUnpulled = false;
            m_State->hostFormats.clear();
        }
        m_State->pending.erase(it);
    }

    qInfo() << "Clipboard: host answered generation" << generation << "with" << status;
    postToSdl(notification);
}

void ClipboardChannel::engineClear(qint64 generation)
{
    qInfo() << "Clipboard: host cleared generation" << generation;
    {
        QMutexLocker lock(&m_State->mutex);
        if (generation < m_State->hostGeneration) {
            return;
        }

        // The host no longer holds what this client gave it (emptied, or another client owns it)
        m_State->syncedRevision = k_NothingSynced;
        m_State->hostUnpulled = false;
        m_State->hostFormats.clear();
        m_State->hostEpoch++;
    }

    // Pulls of the cleared generation can only fail now
    cancelFetchesUpTo(generation, Error::StaleGeneration);
}

void ClipboardChannel::cancelFetchesUpTo(qint64 generation, const QString& code)
{
    QList<Fetch*> stale;
    for (Fetch* fetch : std::as_const(m_Fetches)) {
        if (fetch->generation <= generation) {
            stale.append(fetch);
        }
    }
    for (Fetch* fetch : std::as_const(stale)) {
        for (auto it = fetch->streams.cbegin(); it != fetch->streams.cend(); ++it) {
            m_Engine->cancelRequest(it.key());
            m_FetchStreams.remove(it.key());
        }
        fetch->streams.clear();
        fetch->data.clear();
        fetch->error = code;
        finishFetch(fetch);
    }
    flush();
}

void ClipboardChannel::engineRequest(quint32 streamId, quint16 type, const QJsonObject& request)
{
    qint64 epoch = m_State->channelEpoch;

    if (type == MsgGetFileList || type == MsgGetFile) {
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, epoch, streamId, type, request] {
            if (type == MsgGetFileList) {
                worker->serveFileList(epoch, streamId, request);
            }
            else {
                worker->serveFile(epoch, streamId, request);
            }
        }, Qt::QueuedConnection);
        return;
    }

    qint64 generation;
    QString mime;
    if (!readUInt(request, "generation", &generation) || (type == MsgGet && !readString(request, "mime", &mime))) {
        m_Engine->respondError(streamId, Error::BadRequest, "Malformed request");
        flush();
        return;
    }

    qint64 revision, maxItemSize, maxTransferSize;
    {
        QMutexLocker lock(&m_State->mutex);
        const char* error = nullptr;
        if (!m_State->open || !m_State->clientToHost || (type == MsgLock && !m_State->files)) {
            error = Error::NotPermitted;
        }
        else if (generation == 0 || generation != m_State->currentGeneration) {
            error = Error::StaleGeneration;
        }
        else if (!m_State->currentFormats.contains(type == MsgLock ? QString(Mime::Files) : mime) ||
                 (type == MsgGet && mime == Mime::Files)) {
            error = Error::UnsupportedFormat;
        }

        if (error != nullptr) {
            lock.unlock();
            m_Engine->respondError(streamId, error);
            flush();
            return;
        }

        revision = m_State->currentRevision;
        maxItemSize = m_State->maxItemSize;
        maxTransferSize = m_State->maxTransferSize;
    }

    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, epoch, streamId, type, revision, mime, maxItemSize, maxTransferSize] {
        if (type == MsgGet) {
            worker->serveGet(epoch, streamId, revision, mime, maxItemSize);
        }
        else {
            worker->serveLock(epoch, streamId, revision, maxTransferSize);
        }
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineUnlock(qint64 lease)
{
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, lease] {
        worker->unlock(lease);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineRequestCancelled(quint32 streamId)
{
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, streamId] {
        worker->cancelServe(streamId);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineWantData(quint32 streamId)
{
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, streamId] {
        worker->wantData(streamId);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineResponseData(quint32 streamId, const QByteArray& data, bool end)
{
    if (Fetch* fetch = m_FetchStreams.value(streamId)) {
        fetch->received += data.size();
        if (fetch->received > fetch->totalCap) {
            // Over the prefetch cap: the user can still bring it with the explicit action
            for (auto it = fetch->streams.cbegin(); it != fetch->streams.cend(); ++it) {
                if (it.key() != streamId) {
                    m_Engine->cancelRequest(it.key());
                }
                m_FetchStreams.remove(it.key());
            }
            if (!end) {
                m_Engine->cancelRequest(streamId);
            }
            fetch->streams.clear();
            fetch->data.clear();
            fetch->error = Error::TooLarge;
            finishFetch(fetch);
            return;
        }

        QString mime = fetch->streams.value(streamId);
        fetch->data[mime].append(data);
        if (end) {
            fetch->streams.remove(streamId);
            m_FetchStreams.remove(streamId);
            if (fetch->streams.isEmpty()) {
                finishFetch(fetch);
            }
        }
        else {
            // Held in memory within the cap, so the host may send more at once
            m_Engine->grantCredit(streamId, data.size());
        }
        return;
    }

    auto it = m_ForwardStreams.constFind(streamId);
    if (it == m_ForwardStreams.cend()) {
        return;
    }

    Token token = it.value();
    if (end) {
        m_ForwardStreams.remove(streamId);
        m_TokenStreams.remove(token);
    }
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token, data, end] {
        worker->requestData(token, data, end);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineLockReply(quint32 streamId, const QJsonObject& reply)
{
    auto it = m_ForwardStreams.constFind(streamId);
    if (it == m_ForwardStreams.cend()) {
        return;
    }

    Token token = it.value();
    m_ForwardStreams.remove(streamId);
    m_TokenStreams.remove(token);
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token, reply] {
        worker->requestLockReply(token, reply);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineResponseError(quint32 streamId, const QString& code, const QString& message)
{
    if (m_FetchStreams.contains(streamId)) {
        qInfo() << "Clipboard: host GET failed:" << code << message;
        failFetchStream(streamId, code);
        return;
    }

    auto it = m_ForwardStreams.constFind(streamId);
    if (it == m_ForwardStreams.cend()) {
        return;
    }

    qInfo() << "Clipboard: host request failed:" << code << message;
    Token token = it.value();
    m_ForwardStreams.remove(streamId);
    m_TokenStreams.remove(token);
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token, code] {
        worker->requestError(token, code);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::failFetchStream(quint32 streamId, const QString& code)
{
    Fetch* fetch = m_FetchStreams.take(streamId);
    QString mime = fetch->streams.take(streamId);
    fetch->data.remove(mime);

    if (code == Error::TooLarge) {
        // One format over the limit means the user has to bring the clipboard explicitly
        for (auto it = fetch->streams.cbegin(); it != fetch->streams.cend(); ++it) {
            m_Engine->cancelRequest(it.key());
            m_FetchStreams.remove(it.key());
        }
        fetch->streams.clear();
        fetch->data.clear();
    }
    if (fetch->error.isEmpty() || code == Error::TooLarge) {
        fetch->error = code;
    }

    if (fetch->streams.isEmpty()) {
        finishFetch(fetch);
    }
}

void ClipboardChannel::finishFetch(Fetch* fetch)
{
    m_Fetches.removeOne(fetch);

    Token token = fetch->token;
    QHash<QString, QByteArray> data = fetch->data;
    // Formats that failed individually are left out; the error matters only when nothing came
    QString error = data.isEmpty() || fetch->error == Error::TooLarge ? fetch->error : QString();
    delete fetch;

    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token, data, error] {
        worker->formatsFetched(token, data, error);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::announce(qint64 revision, const QStringList& formats)
{
    qint64 generation;
    QStringList announced;
    {
        QMutexLocker lock(&m_State->mutex);
        if (!m_State->open || !m_State->clientToHost ||
                m_State->syncedRevision == revision || m_State->pendingCovers(revision)) {
            return;
        }

        bool hasFiles = false;
        for (const QString& format : formats) {
            if (!m_State->formats.contains(format)) {
                continue;
            }
            if (format == Mime::Files) {
                if (!m_State->files) {
                    continue;
                }
                hasFiles = true;
            }
            announced.append(format);
        }

        generation = m_State->nextGeneration++;
        m_State->pending.insert(generation, { revision, hasFiles });
        m_State->currentGeneration = generation;
        m_State->currentRevision = revision;
        m_State->currentFormats = announced;
    }

    qInfo() << "Clipboard: announcing generation" << generation << "for revision" << revision << announced;
    m_Engine->sendAnnounce(generation, announced);
    flush();
}

void ClipboardChannel::sendAck(qint64 generation, const QString& status)
{
    if (m_Engine) {
        m_Engine->sendAnnounceAck(generation, status);
        flush();
    }
}

void ClipboardChannel::sendUnlock(qint64 lease)
{
    if (m_Engine) {
        m_Engine->sendUnlock(lease);
        flush();
    }
}

void ClipboardChannel::fetchFormats(Token token, qint64 generation, const QStringList& mimes, qint64 maxItemSize, qint64 totalCap)
{
    Fetch* fetch = new Fetch;
    fetch->token = token;
    fetch->generation = generation;
    fetch->totalCap = totalCap;
    m_Fetches.append(fetch);

    if (m_Engine && m_Engine->state() == ChannelEngine::Open) {
        for (const QString& mime : mimes) {
            QJsonObject request { { "generation", static_cast<double>(generation) }, { "mime", mime } };
            quint32 streamId = m_Engine->sendRequest(MsgGet, request, maxItemSize);
            if (streamId != 0) {
                fetch->streams.insert(streamId, mime);
                m_FetchStreams.insert(streamId, fetch);
            }
        }
    }
    else {
        fetch->error = Error::IoError;
    }

    if (fetch->streams.isEmpty()) {
        finishFetch(fetch);
    }
    flush();
}

void ClipboardChannel::openRequest(Token token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength)
{
    quint32 streamId = 0;
    if (m_Engine && m_Engine->state() == ChannelEngine::Open) {
        streamId = m_Engine->sendRequest(type, request, maxBytes, exactLength);
    }

    if (streamId == 0) {
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, token] {
            worker->requestError(token, Error::IoError);
        }, Qt::QueuedConnection);
        return;
    }

    m_ForwardStreams.insert(streamId, token);
    m_TokenStreams.insert(token, streamId);
    flush();
}

void ClipboardChannel::cancelRequest(Token token)
{
    quint32 streamId = m_TokenStreams.take(token);
    if (streamId != 0) {
        m_ForwardStreams.remove(streamId);
        m_Engine->cancelRequest(streamId);
        flush();
    }
}

void ClipboardChannel::consumed(Token token, qint64 bytes)
{
    quint32 streamId = m_TokenStreams.value(token);
    if (streamId != 0 && m_Engine) {
        m_Engine->grantCredit(streamId, bytes);
        flush();
    }
}

void ClipboardChannel::respondData(qint64 epoch, quint32 streamId, const QByteArray& data, bool end)
{
    if (m_Engine && epoch == m_State->channelEpoch) {
        m_Engine->respondData(streamId, data, end);
        flush();
    }
}

void ClipboardChannel::respondLockReply(qint64 epoch, quint32 streamId, const QJsonObject& reply)
{
    if (m_Engine && epoch == m_State->channelEpoch) {
        m_Engine->respondLockReply(streamId, reply);
        flush();
    }
}

void ClipboardChannel::respondError(qint64 epoch, quint32 streamId, const QString& code, const QString& message)
{
    if (m_Engine && epoch == m_State->channelEpoch) {
        m_Engine->respondError(streamId, code, message);
        flush();
    }
}
