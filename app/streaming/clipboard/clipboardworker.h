#pragma once

#include "channelclient.h"
#include "clipboardstate.h"
#include "filetransfer.h"
#include "providerpublisher.h"
#include "syncstate.h"

#include <QElapsedTimer>
#include <QObject>

#include <memory>

class QTimer;
class ClipboardChannel;
class FileProviderBridge;

// Everything on the client side of clipboard sync that may block — pasteboard reads and
// writes, file walks and file I/O — runs here, on its own thread. It polls the pasteboard while
// the stream window has focus, serves the host's GET/LOCK/GET_FILE_LIST/GET_FILE requests,
// pulls and installs the host's clipboard, and downloads the host's files on request.
//
// Every operation it starts records the channel and host epochs; a result that comes back
// after either moved on is discarded, so CLEAR, a newer ANNOUNCE, focus loss or a closed
// channel cancel work without waiting for it.
class ClipboardWorker : public QObject, public Clipboard::ChannelClient
{
    Q_OBJECT

public:
    using Token = Clipboard::Token;

    explicit ClipboardWorker(std::shared_ptr<Clipboard::SharedState> state);
    ~ClipboardWorker();

    void setChannel(ClipboardChannel* channel) { m_Channel = channel; }

    // Host file copies are published to Finder through the bridge when there is one, and
    // otherwise wait for Ctrl+Alt+Shift+H
    void setBridge(FileProviderBridge* bridge) { m_Bridge = bridge; }

    // All of the following run on the worker's thread; other threads invoke them queued

    void stop();

    QObject* receiver() override { return this; }
    void channelOpened(bool hostClipboard) override;
    void channelClosed() override;
    void focusChanged(bool focused);
    void bringHostClipboard();

    void hostAnnounced() override;

    // Host requests carry the channel epoch they arrived under; responses are tagged with it, so
    // one finishing after a reconnect never lands on the new channel's stream of the same id
    void serveGet(qint64 epoch, quint32 streamId, qint64 revision, const QString& mime, qint64 maxItemSize) override;
    void serveLock(qint64 epoch, quint32 streamId, qint64 revision, qint64 maxTransferSize) override;
    void serveFileList(qint64 epoch, quint32 streamId, const QJsonObject& request) override;
    void serveFile(qint64 epoch, quint32 streamId, const QJsonObject& request) override;
    void cancelServe(quint32 streamId) override;
    void wantData(quint32 streamId) override;
    void unlock(qint64 lease) override;

    void formatsFetched(Token token, const QHash<QString, QByteArray>& data, const QString& error) override;
    void requestData(Token token, const QByteArray& data, bool end) override;
    void requestLockReply(Token token, const QJsonObject& reply) override;
    void requestError(Token token, const QString& code) override;

    // The bridge's answer to a files generation this worker asked it to publish
    void filesPublished(const Clipboard::ProviderPublisher::Outcome& outcome);

private:
    struct Lease
    {
        Clipboard::LocalManifest manifest;
        qint64 startedMs = 0;
        qint64 lastUsedMs = 0;
        qint64 servedBytes = 0;
    };

    // A response being handed to the channel chunk by chunk: a file range (reader) or bytes
    // already in memory (buffer)
    struct Served
    {
        qint64 epoch = 0;
        qint64 lease = 0;
        std::shared_ptr<Clipboard::EntryReader> reader;
        QByteArray buffer;
        qint64 offset = 0;
    };

    struct Pull
    {
        qint64 generation = 0;
        qint64 hostEpoch = 0;
        qint64 startRevision = -1;
        bool explicitRequest = false;
    };

    struct Download
    {
        enum Phase
        {
            Locking,
            Listing,
            Fetching,
        };

        Phase phase = Locking;

        // Installation guards: the files go on the pasteboard only if neither the host's
        // clipboard (epoch) nor the Mac's (revision) changed while they were downloading
        qint64 hostEpoch = 0;
        qint64 startRevision = -1;
        qint64 lease = 0;
        qint64 count = 0;
        qint64 totalBytes = 0;
        qint64 receivedBytes = 0;
        QByteArray listBuffer;
        QList<Clipboard::ManifestEntry> entries;
        QStringList mappedPaths;
        int nextEntry = 0;
        Token fileToken = 0;
        qint64 fileRemaining = 0;
        std::unique_ptr<Clipboard::StagingRoot> root;
        void* activity = nullptr;
        qint64 lastNoticeMs = 0;
    };

    void pollPasteboard();
    void announceCurrent(qint64 changeCount);
    // Takes the host's latest announcement onto the Mac: its files through the bridge, anything
    // else by pulling it
    void takeHostClipboard();
    void publishFiles();
    void startPull(bool explicitRequest);
    void install(const Pull& pull, const QHash<QString, QByteArray>& data);
    void startDownload();
    void downloadNextEntry();
    void finishDownload();
    void failDownload(const QString& message);
    void expireLeases();
    void reportServeProgress(qint64 leaseId);
    bool fenceHolds(qint64 revision);
    void respondError(qint64 epoch, quint32 streamId, const QString& code);
    void serveBuffer(qint64 epoch, quint32 streamId, const QByteArray& data);
    Token nextToken() { return m_NextToken++; }
    qint64 now() const { return m_Clock.elapsed(); }

    std::shared_ptr<Clipboard::SharedState> m_State;
    ClipboardChannel* m_Channel = nullptr;
    FileProviderBridge* m_Bridge = nullptr;
    QElapsedTimer m_Clock;

    QTimer* m_PollTimer = nullptr;
    QTimer* m_LeaseTimer = nullptr;

    // The poll announces only changes it observed itself, starting from the value at channel open
    qint64 m_LastObservedRevision = -1;
    bool m_Stopped = false;

    Token m_NextToken = 1;
    qint64 m_NextLease = 1;
    QHash<qint64, Lease> m_Leases;
    QHash<quint32, Served> m_Served;
    QHash<Token, Pull> m_Pulls;
    std::unique_ptr<Download> m_Download;
    Token m_DownloadToken = 0;
    void* m_ServeActivity = nullptr;
    qint64 m_LastServeNoticeMs = 0;

    // The host files generation being published (with the host epoch and Mac revision it must
    // still match to be installed) and the one last installed through the bridge
    Clipboard::HostFilesMark m_FilesPublishing;
    qint64 m_FilesHostEpoch = -1;
    qint64 m_FilesStartRevision = -1;
    Clipboard::HostFilesMark m_FilesInstalled;
};
