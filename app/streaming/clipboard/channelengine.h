#pragma once

#include "protocol.h"

#include <QHash>
#include <QList>
#include <QSet>

namespace Clipboard
{
    struct AnnouncedFormat
    {
        QString mime;
        qint64 size = -1; // -1 when the sender gave no size hint
    };

    struct HelloReply
    {
        QString os;
        QStringList formats;
        bool hostToClient = false;
        bool clientToHost = false;
        bool files = false;
        qint64 maxItemSize = 0;
        qint64 maxTransferSize = 0;
        bool hostClipboard = false;
    };

    // The client side of one clipboard channel, without a socket: bytes from the host go in
    // through feed(), bytes for the host come out of takeOutput(), and time only moves when the
    // caller says so through tick(). That keeps the whole protocol state machine (upgrade, HELLO,
    // streams, credit, keepalive, timeouts and error scopes) testable in memory.
    //
    // Streams this client opens use odd ids. The host opens even ones; for those the client is
    // the responder and sends DATA only within the credit the host has granted.
    class ChannelEngine
    {
    public:
        class Listener
        {
        public:
            virtual ~Listener() = default;

            virtual void engineOpened(const HelloReply& reply) = 0;

            // The channel is closed and nothing more will be sent or received. httpStatus is
            // the upgrade response's status when the host refused the upgrade, otherwise 0.
            virtual void engineClosed(const QString& reason, int httpStatus) = 0;

            virtual void engineAnnounce(qint64 generation, const QList<AnnouncedFormat>& formats) = 0;
            virtual void engineAnnounceAck(qint64 generation, const QString& status) = 0;
            virtual void engineClear(qint64 generation) = 0;

            // A host request (GET, LOCK, GET_FILE_LIST or GET_FILE) on a new host stream
            virtual void engineRequest(quint32 streamId, quint16 type, const QJsonObject& request) = 0;
            virtual void engineUnlock(qint64 lease) = 0;

            // A host stream ended before the response was complete (CANCEL, ERROR or no
            // progress); nothing more is sent on it
            virtual void engineRequestCancelled(quint32 streamId) = 0;

            // A response stream has room for more data from a streaming producer
            virtual void engineWantData(quint32 streamId) = 0;

            // Results of this client's own requests. Exactly one of engineResponseData(end) /
            // engineLockReply / engineResponseError ends each request.
            virtual void engineResponseData(quint32 streamId, const QByteArray& data, bool end) = 0;
            virtual void engineLockReply(quint32 streamId, const QJsonObject& reply) = 0;
            virtual void engineResponseError(quint32 streamId, const QString& code, const QString& message) = 0;
        };

        enum State
        {
            Idle,
            AwaitingUpgrade,
            AwaitingHelloReply,
            Open,
            Closed,
        };

        ChannelEngine(Listener* listener, const QString& hostHeader, const QJsonObject& hello);

        State state() const { return m_State; }

        // Queues the upgrade request; HELLO follows once the 101 arrives
        void start(qint64 nowMs);

        void feed(const QByteArray& data, qint64 nowMs);
        void tick(qint64 nowMs);

        // Earliest time tick() has work to do
        qint64 nextDeadline() const;

        // Control frames come out ahead of DATA. Returns at least one whole frame when anything
        // is queued, and stops adding frames once maxBytes is reached.
        QByteArray takeOutput(qint64 maxBytes, qint64 nowMs);
        bool hasOutput() const;

        // Closes without notifying the host (the transport went away or the client is stopping)
        void abort(const QString& reason);

        // Channel-level messages
        void sendAnnounce(qint64 generation, const QStringList& mimes);
        void sendAnnounceAck(qint64 generation, const QString& status);
        void sendClear(qint64 generation);
        void sendUnlock(qint64 lease);

        // Opens a request stream. maxBytes > 0 limits the response size (exceeding it cancels
        // the stream with too_large); exactLength >= 0 requires exactly that many bytes
        // (anything else is io_error). Returns the stream id, or 0 when the channel is not open.
        quint32 sendRequest(quint16 type, const QJsonObject& request, qint64 maxBytes = 0, qint64 exactLength = -1);
        void cancelRequest(quint32 streamId);

        // Grants the host more credit on a request stream once the data was consumed
        void grantCredit(quint32 streamId, qint64 bytes);

        // Responses to host requests
        void respondData(quint32 streamId, const QByteArray& data, bool end);
        void respondLockReply(quint32 streamId, const QJsonObject& reply);
        void respondError(quint32 streamId, const QString& code, const QString& message = QString());

        // Bytes queued on a response stream that are not yet sent
        qint64 responseBacklog(quint32 streamId) const;

        // Delay before reconnecting after the host's attempt-th 409 (no running stream yet),
        // or -1 when the client should give up
        static int conflictRetryDelayMs(int attempt);

        // Producers of large responses pause above this many queued bytes in total
        static const qint64 k_WriteQueueCap = 2 * 1024 * 1024;

        // A streaming response stream asks for more once its own backlog drops below this
        static const qint64 k_StreamLowWater = 256 * 1024;

    private:
        struct Request
        {
            quint16 type = 0;
            qint64 maxBytes = 0;
            qint64 exactLength = -1;
            qint64 received = 0;
            qint64 granted = k_InitialCredit;
            qint64 lastProgressMs = 0;
        };

        struct Response
        {
            quint16 type = 0;
            qint64 credit = k_InitialCredit;
            QByteArray pending;
            bool endQueued = false;
            bool wantRequested = false;
            qint64 lastProgressMs = 0;
        };

        void queueControl(quint16 type, quint32 streamId, const QJsonObject& object, quint16 flags = 0);
        void fail(const char* code, const QString& message);
        void finishClose(const QString& reason, int httpStatus);

        bool parseUpgradeResponse(qint64 nowMs);
        void handleFrame(const Frame& frame, qint64 nowMs);
        void handleChannelMessage(const Frame& frame, const QJsonObject& object);
        void handleHelloReply(const QJsonObject& object, qint64 nowMs);
        void handleAnnounce(const QJsonObject& object);
        void handlePeerRequest(const Frame& frame, qint64 nowMs);
        void handleData(const Frame& frame, qint64 nowMs);
        void endRequestWithError(quint32 streamId, const QString& code, const QString& message, bool sendCancel);
        void endResponse(quint32 streamId);
        void requestMoreData();
        qint64 totalBacklog() const;

        Listener* m_Listener;
        QString m_HostHeader;
        QJsonObject m_Hello;
        State m_State = Idle;

        QByteArray m_UpgradeBuffer;
        FrameDecoder m_Decoder;

        QList<QByteArray> m_ControlQueue;
        QList<quint32> m_ResponseOrder;
        QHash<quint32, Request> m_Requests;
        QHash<quint32, Response> m_Responses;
        bool claimPeerStream(quint32 streamId);

        // Host stream ids already used: every even id up to the floor, plus those above it
        quint32 m_PeerStreamFloor = 0;
        QSet<quint32> m_SeenPeerStreams;
        quint32 m_NextStreamId = 1;

        // Latest time the caller passed in, for operations that take no time argument
        qint64 m_NowMs = 0;
        qint64 m_StateSinceMs = 0;
        qint64 m_LastReceivedMs = 0;
        qint64 m_LastPingMs = 0;
        qint64 m_NextNonce = 1;
    };
}
