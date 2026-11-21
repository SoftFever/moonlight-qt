#include "channel.h"
#include "syncstate.h"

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
        m_State->hostOs = reply.os;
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
    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, hostClipboard] {
        client->channelOpened(hostClipboard);
    }, Qt::QueuedConnection);
    for (RequestSink* sink : std::as_const(m_ExtraSinks)) {
        QMetaObject::invokeMethod(sink->receiver(), [sink, hostClipboard] {
            sink->channelOpened(hostClipboard);
        }, Qt::QueuedConnection);
    }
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
        RequestSink* sink = it.value().sink;
        Token token = it.value().token;
        QMetaObject::invokeMethod(sink->receiver(), [sink, token] {
            sink->requestError(token, Error::IoError);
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
        postToSdl(new SdlNotification(SdlNotification::ChannelClosed));
        QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client] {
            client->channelClosed();
        }, Qt::QueuedConnection);
        for (RequestSink* sink : std::as_const(m_ExtraSinks)) {
            QMetaObject::invokeMethod(sink->receiver(), [sink] {
                sink->channelClosed();
            }, Qt::QueuedConnection);
        }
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

    if (!recordHostAnnouncement(*m_State, generation, formats)) {
        return;
    }

    // Pulls of older generations are pointless now
    cancelFetchesUpTo(generation - 1, Error::StaleGeneration);

    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client] {
        client->hostAnnounced();
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineAnnounceAck(qint64 generation, const QString& status)
{
    AckResult result = resolveAck(*m_State, generation, status);
    if (!result.known) {
        // Never announced, or already resolved
        return;
    }

    qInfo() << "Clipboard: host answered generation" << generation << "with" << status;
    if (result.installed) {
        // Pulls of the host's superseded announcement must not overwrite the Mac clipboard
        qint64 hostGeneration;
        {
            QMutexLocker lock(&m_State->mutex);
            hostGeneration = m_State->hostGeneration;
        }
        cancelFetchesUpTo(hostGeneration, Error::StaleGeneration);
    }
    SdlNotification* notification = new SdlNotification(SdlNotification::AckResolved);
    notification->revision = result.revision;
    notification->installed = result.installed;
    notification->hadFiles = result.hasFiles;
    postToSdl(notification);
}

void ClipboardChannel::engineClear(qint64 generation)
{
    qInfo() << "Clipboard: host cleared generation" << generation;
    if (!recordHostClear(*m_State, generation)) {
        return;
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
        QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, epoch, streamId, type, request] {
            if (type == MsgGetFileList) {
                client->serveFileList(epoch, streamId, request);
            }
            else {
                client->serveFile(epoch, streamId, request);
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

    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, epoch, streamId, type, revision, mime, maxItemSize, maxTransferSize] {
        if (type == MsgGet) {
            client->serveGet(epoch, streamId, revision, mime, maxItemSize);
        }
        else {
            client->serveLock(epoch, streamId, revision, maxTransferSize);
        }
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineUnlock(qint64 lease)
{
    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, lease] {
        client->unlock(lease);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineRequestCancelled(quint32 streamId)
{
    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, streamId] {
        client->cancelServe(streamId);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineWantData(quint32 streamId)
{
    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, streamId] {
        client->wantData(streamId);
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

    Forward forward = it.value();
    if (end) {
        m_ForwardStreams.remove(streamId);
        m_TokenStreams.remove(SinkToken(forward.sink, forward.token));
    }
    QMetaObject::invokeMethod(forward.sink->receiver(), [sink = forward.sink, token = forward.token, data, end] {
        sink->requestData(token, data, end);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::engineLockReply(quint32 streamId, const QJsonObject& reply)
{
    auto it = m_ForwardStreams.constFind(streamId);
    if (it == m_ForwardStreams.cend()) {
        return;
    }

    Forward forward = it.value();
    m_ForwardStreams.remove(streamId);
    m_TokenStreams.remove(SinkToken(forward.sink, forward.token));
    QMetaObject::invokeMethod(forward.sink->receiver(), [sink = forward.sink, token = forward.token, reply] {
        sink->requestLockReply(token, reply);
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
    Forward forward = it.value();
    m_ForwardStreams.remove(streamId);
    m_TokenStreams.remove(SinkToken(forward.sink, forward.token));
    QMetaObject::invokeMethod(forward.sink->receiver(), [sink = forward.sink, token = forward.token, code] {
        sink->requestError(token, code);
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

    QMetaObject::invokeMethod(m_Client->receiver(), [client = m_Client, token, data, error] {
        client->formatsFetched(token, data, error);
    }, Qt::QueuedConnection);
}

void ClipboardChannel::announce(qint64 revision, const QStringList& formats)
{
    // Checked when the announcement is published, not when the pasteboard was read: a stream
    // that lost focus meanwhile must not replace its host's clipboard
    QStringList announced;
    qint64 generation = recordAnnouncement(*m_State, revision, formats, &announced);
    if (generation == 0) {
        return;
    }

    qInfo() << "Clipboard: announcing generation" << generation << "for revision" << revision << announced;
    m_Engine->sendAnnounce(generation, announced);
    flush();
}

void ClipboardChannel::sendAck(qint64 generation, const QString& status, qint64 epoch)
{
    if (m_Engine && (epoch < 0 || epoch == m_State->channelEpoch)) {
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

void ClipboardChannel::openRequest(RequestSink* sink, Token token, quint16 type, const QJsonObject& request,
                                   qint64 maxBytes, qint64 exactLength)
{
    quint32 streamId = 0;
    if (m_Engine && m_Engine->state() == ChannelEngine::Open) {
        streamId = m_Engine->sendRequest(type, request, maxBytes, exactLength);
    }

    if (streamId == 0) {
        QMetaObject::invokeMethod(sink->receiver(), [sink, token] {
            sink->requestError(token, Error::IoError);
        }, Qt::QueuedConnection);
        return;
    }

    m_ForwardStreams.insert(streamId, { sink, token });
    m_TokenStreams.insert(SinkToken(sink, token), streamId);
    flush();
}

void ClipboardChannel::cancelRequest(RequestSink* sink, Token token)
{
    quint32 streamId = m_TokenStreams.take(SinkToken(sink, token));
    if (streamId != 0) {
        m_ForwardStreams.remove(streamId);
        m_Engine->cancelRequest(streamId);
        flush();
    }
}

void ClipboardChannel::consumed(RequestSink* sink, Token token, qint64 bytes)
{
    quint32 streamId = m_TokenStreams.value(SinkToken(sink, token));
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
