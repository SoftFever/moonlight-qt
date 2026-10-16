#pragma once

#include "clipboardstate.h"

#include <QElapsedTimer>
#include <QObject>
#include <QSslCertificate>
#include <QSslConfiguration>

#include <memory>

class QSslSocket;
class QTimer;
class ClipboardWorker;

// The network side of the clipboard channel, living on its own thread: a QSslSocket carrying
// a ChannelEngine. It never touches the pasteboard or the disk and never waits on the worker;
// ACKs and channel state reach the SDL thread directly (postToSdl), so the paste barrier keeps
// working while the worker is busy.
class ClipboardChannel : public QObject, private Clipboard::ChannelEngine::Listener
{
    Q_OBJECT

public:
    struct Target
    {
        QString address;
        quint16 httpsPort = 0;
        QSslCertificate serverCert;
        QSslConfiguration sslConfig;
        QJsonObject hello;
    };

    // Identifies a worker request before the engine assigns its stream id
    using Token = quint64;

    ClipboardChannel(std::shared_ptr<Clipboard::SharedState> state, const Target& target);
    ~ClipboardChannel();

    void setWorker(ClipboardWorker* worker) { m_Worker = worker; }

    // All of the following run on the channel's thread; other threads invoke them queued

    void start();

    // Closes the channel and releases the socket and timers, ahead of the thread stopping
    void stop();

    // Announces a Mac revision unless the host already holds it or a pending ANNOUNCE covers it
    void announce(qint64 revision, const QStringList& formats);

    void sendAck(qint64 generation, const QString& status);
    void sendUnlock(qint64 lease);

    // Pulls whole non-file formats into memory, each within maxItemSize and all together within
    // totalCap, and hands the result to ClipboardWorker::formatsFetched()
    void fetchFormats(Token token, qint64 generation, const QStringList& mimes, qint64 maxItemSize, qint64 totalCap);

    // A request whose results go to the worker as they arrive (LOCK, GET_FILE_LIST, GET_FILE)
    void openRequest(Token token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength);
    void cancelRequest(Token token);
    void consumed(Token token, qint64 bytes);

    // Responses to host requests the worker served, tagged with the channel epoch the request
    // arrived under; a response for an earlier channel is dropped
    void respondData(qint64 epoch, quint32 streamId, const QByteArray& data, bool end);
    void respondLockReply(qint64 epoch, quint32 streamId, const QJsonObject& reply);
    void respondError(qint64 epoch, quint32 streamId, const QString& code, const QString& message);

private:
    void engineOpened(const Clipboard::HelloReply& reply) override;
    void engineClosed(const QString& reason, int httpStatus) override;
    void engineAnnounce(qint64 generation, const QList<Clipboard::AnnouncedFormat>& formats) override;
    void engineAnnounceAck(qint64 generation, const QString& status) override;
    void engineClear(qint64 generation) override;
    void engineRequest(quint32 streamId, quint16 type, const QJsonObject& request) override;
    void engineUnlock(qint64 lease) override;
    void engineRequestCancelled(quint32 streamId) override;
    void engineWantData(quint32 streamId) override;
    void engineResponseData(quint32 streamId, const QByteArray& data, bool end) override;
    void engineLockReply(quint32 streamId, const QJsonObject& reply) override;
    void engineResponseError(quint32 streamId, const QString& code, const QString& message) override;

    struct Fetch
    {
        Token token = 0;
        qint64 generation = 0;
        qint64 totalCap = 0;
        qint64 received = 0;
        QHash<quint32, QString> streams; // stream -> mime still in flight
        QHash<QString, QByteArray> data;
        QString error;
    };

    void connectSocket();
    void scheduleReconnect(int delayMs);
    void flush();
    void onTick();
    void finishFetch(Fetch* fetch);
    void cancelFetchesUpTo(qint64 generation, const QString& code);
    void failFetchStream(quint32 streamId, const QString& code);
    qint64 now() const { return m_Clock.elapsed(); }

    std::shared_ptr<Clipboard::SharedState> m_State;
    Target m_Target;
    ClipboardWorker* m_Worker = nullptr;

    QSslSocket* m_Socket = nullptr;
    QTimer* m_TickTimer = nullptr;
    std::unique_ptr<Clipboard::ChannelEngine> m_Engine;
    QElapsedTimer m_Clock;

    int m_ConflictRetries = 0;
    int m_Reconnects = 0;
    bool m_Stopped = false;
    bool m_WasOpen = false;

    QList<Fetch*> m_Fetches;
    QHash<quint32, Fetch*> m_FetchStreams;
    QHash<quint32, Token> m_ForwardStreams;
    QHash<Token, quint32> m_TokenStreams;
};
