#pragma once

#include "channelclient.h"
#include "protocol.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

namespace Clipboard
{
    // A stream process's side of host-to-Mac file paste: the host file copies it has published
    // to the File Provider extension, the host leases that keep their files available, and the
    // extension's requests for file contents. It runs on the bridge's thread and reaches the
    // extension, the channel and the OS only through Environment, so tests drive it directly.
    //
    // A publication holds a host lease until every file has a backing copy in the extension
    // ("stored"), and is kept until the stream ends unless nothing has used it and the
    // pasteboard has held a newer publication for a minute (retirement, which the extension
    // confirms atomically). A lost lease (sleep, a reconnect, the host forgetting it) leaves the
    // publication unbound; it is bound again to the host's current files if they are the same.
    class ProviderPublisher
    {
    public:
        static const int k_MaxLeased = 3; // the host allows 4 leases; one is left for Ctrl+Alt+Shift+H
        static const int k_MaxRunningFetches = 4;
        static const int k_MaxPublications = 32;
        static const qint64 k_MaxEntries = 150000;
        static const int k_MaxTopLevel = 1000;
        static const qint64 k_KeepaliveMs = 4 * 60 * 1000;
        static const qint64 k_RetireAfterMs = 60 * 1000;
        static const qint64 k_HeldRequestMs = 10 * 1000;
        static const qint64 k_ProgressIntervalMs = 250;
        static const qint64 k_FreeSpaceMargin = 64LL * 1024 * 1024;

        // What the extension shows for one host file copy
        struct PublicationData
        {
            QString id;
            QString folderName;
            QStringList paths; // mapped relative paths, parents first
            QList<qint64> sizes;
            QList<qint64> mtimes;
            QList<bool> dirs;
        };

        // The extension's view of a publication after a reconnect
        struct HeldPublication
        {
            QString id;
            bool touched = false;
            bool stored = false;
        };

        // The answer to publishGeneration, for the worker
        struct Outcome
        {
            qint64 generation = 0;
            qint64 hostEpoch = 0;
            qint64 channelEpoch = -1; // the channel the attempt was made on; -1 when none was
            bool published = false;
            QString publicationId;
            QStringList paths; // the top-level items' paths, for the pasteboard
            QString notice;    // why the files were not published, when the user should know
            QString ackStatus; // the ANNOUNCE_ACK an attempt that failed answers with, if any
        };

        // Content request replies: empty for success, otherwise one of these
        static const char* const k_ReplyUnreachable;
        static const char* const k_ReplyNoSpace;
        static const char* const k_ReplyCancelled;
        static const char* const k_ReplyIoError;

        struct Environment
        {
            std::function<qint64()> nowMs;
            std::function<qint64()> changeCount;
            // The host's current clipboard as (channel epoch, generation) when it has files on an
            // open channel
            std::function<bool(qint64* channelEpoch, qint64* generation)> hostFiles;
            std::function<qint64()> channelEpoch;

            std::function<void(Token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength)> openRequest;
            std::function<void(Token)> cancelRequest;
            std::function<void(Token, qint64 bytes)> consumed;
            std::function<void(qint64 lease)> unlock;

            std::function<void(const PublicationData&, std::function<void(const QString& error)>)> publish;
            std::function<void(const QString& id, std::function<void(bool accepted)>)> retire;
            std::function<void(const QString& id)> withdraw;
            std::function<void(qint64 requestId, qint64 bytes)> writeProgress;

            // Paths of the published top-level items once they exist on disk; empty on failure
            std::function<void(const QString& publicationId, const QStringList& itemIds,
                               std::function<void(const QStringList& paths)>)> resolve;

            std::function<qint64()> freeBytes;
            std::function<bool(qint64 requestId, const QByteArray& data)> writeContent;
            std::function<void(qint64 requestId, const QString& error)> replyContent;

            std::function<void(const Outcome&)> published;
        };

        explicit ProviderPublisher(Environment environment);
        ~ProviderPublisher();

        // From the worker: publish the host's files generation, announced on the channel with this
        // epoch, then report what became of it
        void publishGeneration(qint64 hostEpoch, qint64 channelEpoch, qint64 generation, qint64 maxTransferSize,
                               const QString& folderName);
        void installed(const QString& publicationId, qint64 revision);
        void notInstalled(const QString& publicationId);

        // From the extension
        void attached(const QList<HeldPublication>& held);
        void writeContents(qint64 requestId, const QString& publicationId, qint64 entryIndex);
        void cancelContents(qint64 requestId);
        void touched(const QString& publicationId);
        void stored(const QString& publicationId);

        // From the channel
        void requestData(Token token, const QByteArray& data, bool end);
        void requestLockReply(Token token, const QJsonObject& reply);
        void requestError(Token token, const QString& code);
        void channelClosed();

        void systemWoke();

        // Called about once a second: keepalives, rebinding, retirement timing, held requests
        void tick();

        // Withdraws everything (stream end)
        void stop();

        // For tests and logging
        bool hasPublication(const QString& id) const;
        bool isBound(const QString& id) const;
        bool isTouched(const QString& id) const;
        int leasedCount() const;
        int publicationCount() const;
        bool busy() const;

    private:
        struct Publication;
        struct Job;
        struct Request;
        struct Operation;

        void startJob();
        // Reports the job's outcome: published when paths are given
        void finishJob(const QString& notice, const QString& ackStatus, const QStringList& paths = QStringList());
        void resolveJob(Publication* publication);
        void listed(Job* job);
        void admit();
        void publishJob();
        bool matchesUnbound(const PublicationData& data, Publication** match) const;
        void bind(Publication* publication, qint64 channelEpoch, qint64 generation, qint64 lease, const QList<qint64>& wireIndex);
        void unbind(Publication* publication);
        void release(Publication* publication);
        void remove(const QString& id);
        Publication* retirementCandidate() const;
        bool hasRequests(const QString& id) const;
        void schedule();
        void startRequest(Request* request);
        void finishRequest(qint64 requestId, const QString& error);
        void rebind();
        void rebindListed(Operation* operation);
        void keepalive(Publication* publication);
        Token newToken() { return m_NextToken++; }

        // Parses and validates a host file list against its LOCK_REPLY; empty on failure
        static bool parseList(const QByteArray& list, qint64 count, qint64 totalBytes, PublicationData* data,
                              QList<qint64>* wireIndex);

        Environment m_Env;
        QMap<QString, std::shared_ptr<Publication>> m_Publications;
        qint64 m_NextSeq = 1;
        Token m_NextToken = 1;
        qint64 m_NextJobSerial = 0;
        bool m_Scheduling = false;

        std::unique_ptr<Job> m_Job;
        std::unique_ptr<Job> m_PendingJob;

        QMap<qint64, std::shared_ptr<Request>> m_Requests;
        QHash<Token, std::shared_ptr<Operation>> m_Operations;

        // The host generation a rebind was last tried against, so it is tried once per change
        qint64 m_RebindEpoch = -1;
        qint64 m_RebindGeneration = -1;
        bool m_Rebinding = false;
        bool m_Stopped = false;
    };
}
