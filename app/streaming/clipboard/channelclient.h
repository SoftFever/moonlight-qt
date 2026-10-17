#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>

namespace Clipboard
{
    // Identifies a request before the channel engine assigns its stream id; unique per sink
    using Token = quint64;

    // A thread that opens requests on ClipboardChannel (LOCK, GET_FILE_LIST, GET_FILE) and gets
    // their results. The channel queues every call to receiver()'s thread, so a sink is only
    // ever called on its own thread, and the sink must outlive the channel's thread.
    class RequestSink
    {
    public:
        virtual ~RequestSink() = default;

        virtual QObject* receiver() = 0;

        virtual void requestData(Token token, const QByteArray& data, bool end) = 0;
        virtual void requestLockReply(Token token, const QJsonObject& reply) = 0;
        virtual void requestError(Token token, const QString& code) = 0;

        // Every request and lease of a closed channel is gone; hostClipboard says the host
        // announces its current clipboard next
        virtual void channelOpened(bool hostClipboard) = 0;
        virtual void channelClosed() = 0;
    };

    // The thread that owns the pasteboard and serves the host's requests (ClipboardWorker)
    class ChannelClient : public RequestSink
    {
    public:
        virtual void hostAnnounced() = 0;

        // Host requests carry the channel epoch they arrived under
        virtual void serveGet(qint64 epoch, quint32 streamId, qint64 revision, const QString& mime, qint64 maxItemSize) = 0;
        virtual void serveLock(qint64 epoch, quint32 streamId, qint64 revision, qint64 maxTransferSize) = 0;
        virtual void serveFileList(qint64 epoch, quint32 streamId, const QJsonObject& request) = 0;
        virtual void serveFile(qint64 epoch, quint32 streamId, const QJsonObject& request) = 0;
        virtual void cancelServe(quint32 streamId) = 0;
        virtual void wantData(quint32 streamId) = 0;
        virtual void unlock(qint64 lease) = 0;

        virtual void formatsFetched(Token token, const QHash<QString, QByteArray>& data, const QString& error) = 0;
    };
}
