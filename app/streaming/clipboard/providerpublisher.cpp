#include "providerpublisher.h"
#include "filetransfer.h"

#include <QSet>
#include <QUuid>
#include <QtDebug>

namespace Clipboard
{

const char* const ProviderPublisher::k_ReplyUnreachable = "unreachable";
const char* const ProviderPublisher::k_ReplyNoSpace = "no_space";
const char* const ProviderPublisher::k_ReplyCancelled = "cancelled";
const char* const ProviderPublisher::k_ReplyIoError = "io_error";

static const char* const k_FilesHint = "Host copied files - press Ctrl+Alt+Shift+H to bring them to this Mac";

struct ProviderPublisher::Publication
{
    PublicationData data;
    QList<qint64> wireIndex; // entry -> index in the host's file list
    QList<qint64> topLevel;
    qint64 firstFile = -1;
    qint64 seq = 0;

    bool bound = false;
    qint64 channelEpoch = 0;
    qint64 generation = 0;
    qint64 lease = 0;

    bool stored = false;
    bool touched = false;
    qint64 installRevision = -1;
    qint64 installedAtMs = 0;
    qint64 lastActivityMs = 0;
};

struct ProviderPublisher::Job
{
    enum Phase
    {
        Locking,
        Listing,
        Admitting,
        Publishing,
        Resolving,
    };

    Phase phase = Locking;
    qint64 serial = 0;
    qint64 hostEpoch = 0;
    qint64 generation = 0;
    qint64 channelEpoch = 0;
    qint64 maxTransferSize = 0;
    QString folderName;
    qint64 lease = 0;
    qint64 count = 0;
    qint64 totalBytes = 0;
    PublicationData data;
    QList<qint64> wireIndex;
    QString publicationId;
    bool rebound = false;
};

struct ProviderPublisher::Request
{
    qint64 id = 0;
    QString publicationId;
    qint64 entry = 0;
    qint64 size = 0;
    Token token = 0;
    bool running = false;
    qint64 heldSinceMs = -1;
    qint64 written = 0;
    qint64 lastProgressMs = 0;
};

struct ProviderPublisher::Operation
{
    enum Kind
    {
        JobLock,
        JobList,
        RebindLock,
        RebindList,
        Keepalive,
        Fetch,
    };

    Kind kind = JobLock;
    qint64 jobSerial = 0;
    QString publicationId;
    qint64 requestId = 0;
    qint64 channelEpoch = 0;
    qint64 generation = 0;
    qint64 lease = 0;
    qint64 count = 0;
    qint64 totalBytes = 0;
    QByteArray list;
};

ProviderPublisher::ProviderPublisher(Environment environment)
    : m_Env(std::move(environment))
{
}

ProviderPublisher::~ProviderPublisher() = default;

void ProviderPublisher::publishGeneration(qint64 hostEpoch, qint64 channelEpoch, qint64 generation, qint64 maxTransferSize,
                                          const QString& folderName)
{
    if (m_Stopped) {
        return;
    }

    auto job = std::make_unique<Job>();
    job->serial = ++m_NextJobSerial;
    job->hostEpoch = hostEpoch;
    job->channelEpoch = channelEpoch;
    job->generation = generation;
    job->maxTransferSize = maxTransferSize;
    job->folderName = folderName;

    if (m_Job) {
        // Only the newest waiting generation matters; one it replaces is simply not published
        if (m_PendingJob) {
            Outcome outcome;
            outcome.generation = m_PendingJob->generation;
            outcome.hostEpoch = m_PendingJob->hostEpoch;
            outcome.channelEpoch = m_PendingJob->channelEpoch;
            m_Env.published(outcome);
        }
        m_PendingJob = std::move(job);
        return;
    }
    m_Job = std::move(job);
    startJob();
}

void ProviderPublisher::startJob()
{
    // A generation of a closed channel names nothing on the current one
    if (m_Job->channelEpoch != m_Env.channelEpoch()) {
        finishJob(QString(), QString());
        return;
    }
    m_Job->phase = Job::Locking;

    auto operation = std::make_shared<Operation>();
    operation->kind = Operation::JobLock;
    operation->jobSerial = m_Job->serial;
    Token token = newToken();
    m_Operations.insert(token, operation);
    m_Env.openRequest(token, MsgLock, QJsonObject { { "generation", static_cast<double>(m_Job->generation) } }, 0, -1);
}

void ProviderPublisher::finishJob(const QString& notice, const QString& ackStatus, const QStringList& paths)
{
    std::unique_ptr<Job> job = std::move(m_Job);
    if (job->lease != 0) {
        m_Env.unlock(job->lease);
    }

    Outcome outcome;
    outcome.generation = job->generation;
    outcome.hostEpoch = job->hostEpoch;
    outcome.channelEpoch = job->channelEpoch;
    outcome.published = !paths.isEmpty();
    outcome.publicationId = outcome.published ? job->publicationId : QString();
    outcome.paths = paths;
    outcome.notice = notice;
    outcome.ackStatus = ackStatus;

    if (m_PendingJob) {
        m_Job = std::move(m_PendingJob);
        startJob();
    }
    m_Env.published(outcome);
}

void ProviderPublisher::resolveJob(Publication* publication)
{
    m_Job->phase = Job::Resolving;
    QStringList itemIds;
    for (qint64 index : std::as_const(publication->topLevel)) {
        itemIds.append(QString("e:%1:%2").arg(publication->data.id).arg(index));
    }

    qint64 serial = m_Job->serial;
    QString id = publication->data.id;
    m_Env.resolve(id, itemIds, [this, serial, id](const QStringList& paths) {
        if (!m_Job || m_Job->serial != serial) {
            return;
        }
        if (paths.isEmpty()) {
            qWarning() << "Clipboard: the published host files did not appear in Finder";
            if (!m_Job->rebound) {
                notInstalled(id);
            }
            finishJob(k_FilesHint, Error::IoError);
            return;
        }
        finishJob(QString(), QString(), paths);
    });
}

bool ProviderPublisher::parseList(const QByteArray& list, qint64 count, qint64 totalBytes, PublicationData* data,
                                  QList<qint64>* wireIndex)
{
    // The same checks as a download: every path valid and renamed before anything is shown
    ReceivedPathMapper mapper;
    qint64 total = 0;
    const QList<QByteArray> lines = list.split('\n');
    for (const QByteArray& line : lines) {
        if (line.trimmed().isEmpty()) {
            continue;
        }
        ManifestEntry entry;
        if (!parseManifestEntry(line, &entry) || entry.index != data->paths.size() || !isValidReceivedPath(entry.path)) {
            return false;
        }
        QString mapped = mapper.map(entry.path, entry.dir);
        if (mapped.isEmpty()) {
            return false;
        }
        total += entry.dir ? 0 : entry.size;
        data->paths.append(mapped);
        data->sizes.append(entry.dir ? 0 : entry.size);
        data->mtimes.append(entry.mtime);
        data->dirs.append(entry.dir);
        wireIndex->append(entry.index);
    }
    return data->paths.size() == count && total == totalBytes && count > 0;
}

void ProviderPublisher::listed(Job* job)
{
    int topLevel = 0;
    for (const QString& path : std::as_const(job->data.paths)) {
        topLevel += path.contains('/') ? 0 : 1;
    }
    if (topLevel > k_MaxTopLevel) {
        finishJob(k_FilesHint, Error::TooLarge);
        return;
    }

    // The same files as a publication whose lease was lost: it is bound again rather than
    // published twice, so URLs already handed out stay valid
    Publication* match = nullptr;
    if (matchesUnbound(job->data, &match)) {
        bind(match, job->channelEpoch, job->generation, job->lease, job->wireIndex);
        job->lease = 0;
        job->publicationId = match->data.id;
        qInfo() << "Clipboard: host generation" << job->generation << "is publication" << match->data.id << "again";

        job->rebound = true;
        resolveJob(match);
        return;
    }

    admit();
}

void ProviderPublisher::admit()
{
    Job* job = m_Job.get();
    job->phase = Job::Admitting;

    int leased = leasedCount();
    qint64 entries = 0;
    for (const auto& publication : std::as_const(m_Publications)) {
        entries += publication->data.paths.size();
    }
    if (leased < k_MaxLeased && m_Publications.size() + 1 <= k_MaxPublications &&
            entries + job->data.paths.size() <= k_MaxEntries) {
        publishJob();
        return;
    }

    // Room is made only from publications nothing can be using
    Publication* candidate = retirementCandidate();
    if (candidate == nullptr) {
        qInfo() << "Clipboard: no room for another publication; the host files stay on the host";
        finishJob(k_FilesHint, Error::Busy);
        return;
    }

    QString id = candidate->data.id;
    qint64 serial = job->serial;
    m_Env.retire(id, [this, id, serial](bool accepted) {
        if (accepted) {
            remove(id);
        }
        else if (std::shared_ptr<Publication> publication = m_Publications.value(id)) {
            publication->touched = true;
        }
        if (m_Job && m_Job->serial == serial && m_Job->phase == Job::Admitting) {
            admit();
        }
    });
}

void ProviderPublisher::publishJob()
{
    Job* job = m_Job.get();
    job->phase = Job::Publishing;
    job->publicationId = QUuid::createUuid().toString(QUuid::Id128);
    job->data.id = job->publicationId;
    job->data.folderName = job->folderName;

    qint64 serial = job->serial;
    m_Env.publish(job->data, [this, serial](const QString& error) {
        if (!m_Job || m_Job->serial != serial) {
            return;
        }
        Job* job = m_Job.get();
        if (!error.isEmpty()) {
            qWarning() << "Clipboard: the File Provider refused the host files:" << error;
            finishJob(k_FilesHint, Error::IoError);
            return;
        }

        auto publication = std::make_shared<Publication>();
        publication->data = job->data;
        publication->seq = m_NextSeq++;
        for (int i = 0; i < job->data.paths.size(); i++) {
            if (!job->data.paths[i].contains('/')) {
                publication->topLevel.append(i);
            }
            if (publication->firstFile < 0 && !job->data.dirs[i]) {
                publication->firstFile = i;
            }
        }
        m_Publications.insert(job->publicationId, publication);
        if (publication->firstFile < 0) {
            // Nothing to fetch, so nothing to keep on the host
            m_Env.unlock(job->lease);
            publication->stored = true;
        }
        else {
            bind(publication.get(), job->channelEpoch, job->generation, job->lease, job->wireIndex);
        }
        job->lease = 0;
        qInfo() << "Clipboard: published host generation" << job->generation << "as" << job->publicationId
                 << "with" << job->data.paths.size() << "entries";

        resolveJob(publication.get());
    });
}

bool ProviderPublisher::matchesUnbound(const PublicationData& data, Publication** match) const
{
    *match = nullptr;
    for (const auto& publication : std::as_const(m_Publications)) {
        const PublicationData& other = publication->data;
        if (publication->bound || publication->stored || other.paths != data.paths || other.dirs != data.dirs ||
                other.sizes != data.sizes || other.mtimes != data.mtimes) {
            continue;
        }
        if (*match == nullptr || publication->seq > (*match)->seq) {
            *match = publication.get();
        }
    }
    return *match != nullptr;
}

void ProviderPublisher::bind(Publication* publication, qint64 channelEpoch, qint64 generation, qint64 lease,
                             const QList<qint64>& wireIndex)
{
    publication->bound = true;
    publication->channelEpoch = channelEpoch;
    publication->generation = generation;
    publication->lease = lease;
    publication->wireIndex = wireIndex;
    publication->lastActivityMs = m_Env.nowMs();

    for (const auto& request : std::as_const(m_Requests)) {
        if (request->publicationId == publication->data.id && !request->running) {
            request->heldSinceMs = -1;
        }
    }
    schedule();
}

void ProviderPublisher::unbind(Publication* publication)
{
    publication->bound = false;
    publication->lease = 0;
}

void ProviderPublisher::release(Publication* publication)
{
    if (publication->bound) {
        m_Env.unlock(publication->lease);
    }
    unbind(publication);
}

void ProviderPublisher::remove(const QString& id)
{
    std::shared_ptr<Publication> publication = m_Publications.take(id);
    if (!publication) {
        return;
    }
    release(publication.get());

    QList<qint64> orphaned;
    for (const auto& request : std::as_const(m_Requests)) {
        if (request->publicationId == id) {
            orphaned.append(request->id);
        }
    }
    for (qint64 requestId : std::as_const(orphaned)) {
        finishRequest(requestId, k_ReplyUnreachable);
    }
}

bool ProviderPublisher::hasRequests(const QString& id) const
{
    for (const auto& request : std::as_const(m_Requests)) {
        if (request->publicationId == id) {
            return true;
        }
    }
    return false;
}

ProviderPublisher::Publication* ProviderPublisher::retirementCandidate() const
{
    // The pasteboard has held a newer publication for a while, and nothing has looked into or
    // copied this one since then: its URLs were replaced and nobody is reading them
    qint64 changeCount = m_Env.changeCount();
    qint64 now = m_Env.nowMs();
    qint64 replacedAtSeq = -1;
    for (const auto& publication : std::as_const(m_Publications)) {
        if (publication->installRevision >= 0 && publication->installRevision == changeCount &&
                now - publication->installedAtMs >= k_RetireAfterMs) {
            replacedAtSeq = qMax(replacedAtSeq, publication->seq);
        }
    }

    Publication* oldest = nullptr;
    for (const auto& publication : std::as_const(m_Publications)) {
        if (publication->seq < replacedAtSeq && !publication->touched && !hasRequests(publication->data.id) &&
                (oldest == nullptr || publication->seq < oldest->seq)) {
            oldest = publication.get();
        }
    }
    return oldest;
}

void ProviderPublisher::installed(const QString& publicationId, qint64 revision)
{
    if (std::shared_ptr<Publication> publication = m_Publications.value(publicationId)) {
        publication->installRevision = revision;
        publication->installedAtMs = m_Env.nowMs();
    }
}

void ProviderPublisher::notInstalled(const QString& publicationId)
{
    // A publication installed before (bound again after a reconnect, say) may still be on the
    // pasteboard; it stays under the normal retention rules
    std::shared_ptr<Publication> publication = m_Publications.value(publicationId);
    if (!publication || publication->installRevision >= 0 || m_Stopped) {
        return;
    }

    // Never on the pasteboard, so it goes unless something found it in Finder meanwhile
    m_Env.retire(publicationId, [this, publicationId](bool accepted) {
        if (accepted) {
            remove(publicationId);
        }
        else if (std::shared_ptr<Publication> publication = m_Publications.value(publicationId)) {
            publication->touched = true;
        }
    });
}

void ProviderPublisher::attached(const QList<HeldPublication>& held)
{
    QSet<QString> heldIds;
    for (const HeldPublication& state : held) {
        heldIds.insert(state.id);
        std::shared_ptr<Publication> publication = m_Publications.value(state.id);
        if (!publication) {
            // Left from an earlier connection of this process that it no longer has
            m_Env.withdraw(state.id);
            continue;
        }
        publication->touched |= state.touched;
        if (state.stored) {
            stored(state.id);
        }
        else if (publication->stored && publication->firstFile >= 0) {
            // The extension lost its copies: the files are fetched from the host again, which
            // needs a lease on them
            qInfo() << "Clipboard: publication" << state.id << "is no longer stored on this Mac";
            publication->stored = false;
            m_RebindEpoch = -1;
            m_RebindGeneration = -1;
            rebind();
        }
    }

    // A restarted extension that lost a publication gets it again under the same id
    for (const auto& publication : std::as_const(m_Publications)) {
        if (!heldIds.contains(publication->data.id)) {
            QString id = publication->data.id;
            m_Env.publish(publication->data, [id](const QString& error) {
                if (!error.isEmpty()) {
                    qWarning() << "Clipboard: republishing" << id << "failed:" << error;
                }
            });
        }
    }
}

void ProviderPublisher::touched(const QString& publicationId)
{
    if (std::shared_ptr<Publication> publication = m_Publications.value(publicationId)) {
        publication->touched = true;
    }
}

void ProviderPublisher::stored(const QString& publicationId)
{
    std::shared_ptr<Publication> publication = m_Publications.value(publicationId);
    if (!publication || publication->stored) {
        return;
    }

    // Served from the extension's own copies from now on
    publication->stored = true;
    release(publication.get());
    qInfo() << "Clipboard: publication" << publicationId << "is stored on this Mac; its host lease is released";
}

void ProviderPublisher::writeContents(qint64 requestId, const QString& publicationId, qint64 entryIndex)
{
    std::shared_ptr<Publication> publication = m_Publications.value(publicationId);
    if (m_Stopped || !publication || entryIndex < 0 || entryIndex >= publication->data.paths.size() ||
            publication->data.dirs[entryIndex] || m_Requests.contains(requestId)) {
        m_Env.replyContent(requestId, k_ReplyUnreachable);
        return;
    }

    auto request = std::make_shared<Request>();
    request->id = requestId;
    request->publicationId = publicationId;
    request->entry = entryIndex;
    request->size = publication->data.sizes[entryIndex];
    m_Requests.insert(requestId, request);
    publication->lastActivityMs = m_Env.nowMs();
    schedule();
}

void ProviderPublisher::cancelContents(qint64 requestId)
{
    std::shared_ptr<Request> request = m_Requests.value(requestId);
    if (!request) {
        return;
    }
    if (request->running) {
        m_Env.cancelRequest(request->token);
    }
    finishRequest(requestId, k_ReplyCancelled);
}

void ProviderPublisher::schedule()
{
    // Finishing a request schedules again; the outer pass picks up whatever that changed
    if (m_Stopped || m_Scheduling) {
        return;
    }
    m_Scheduling = true;

    QList<qint64> ids = m_Requests.keys();
    bool needRebind = false;
    for (qint64 id : std::as_const(ids)) {
        std::shared_ptr<Request> request = m_Requests.value(id);
        if (!request || request->running) {
            continue;
        }

        int running = 0;
        for (const auto& other : std::as_const(m_Requests)) {
            running += other->running ? 1 : 0;
        }

        std::shared_ptr<Publication> publication = m_Publications.value(request->publicationId);
        if (!publication) {
            finishRequest(id, k_ReplyUnreachable);
            continue;
        }
        if (!publication->bound) {
            if (request->heldSinceMs < 0) {
                request->heldSinceMs = m_Env.nowMs();
            }
            needRebind = true;
            continue;
        }
        if (running >= k_MaxRunningFetches) {
            continue;
        }
        startRequest(request.get());
    }

    m_Scheduling = false;
    if (needRebind) {
        rebind();
    }
}

void ProviderPublisher::startRequest(Request* request)
{
    std::shared_ptr<Publication> publication = m_Publications.value(request->publicationId);
    qint64 id = request->id;

    if (request->size == 0) {
        finishRequest(id, QString());
        return;
    }
    if (m_Env.freeBytes() < request->size + k_FreeSpaceMargin) {
        finishRequest(id, k_ReplyNoSpace);
        return;
    }

    auto operation = std::make_shared<Operation>();
    operation->kind = Operation::Fetch;
    operation->requestId = id;
    operation->publicationId = request->publicationId;
    operation->lease = publication->lease;
    request->token = newToken();
    request->running = true;
    request->heldSinceMs = -1;
    request->lastProgressMs = m_Env.nowMs();
    publication->lastActivityMs = m_Env.nowMs();
    m_Operations.insert(request->token, operation);

    QJsonObject message {
        { "lease", static_cast<double>(publication->lease) },
        { "index", static_cast<double>(publication->wireIndex[request->entry]) },
        { "offset", 0.0 },
        { "length", static_cast<double>(request->size) },
    };
    m_Env.openRequest(request->token, MsgGetFile, message, 0, request->size);
}

void ProviderPublisher::finishRequest(qint64 requestId, const QString& error)
{
    std::shared_ptr<Request> request = m_Requests.take(requestId);
    if (!request) {
        return;
    }
    if (request->token != 0) {
        m_Operations.remove(request->token);
    }
    m_Env.replyContent(requestId, error);
    schedule();
}

void ProviderPublisher::rebind()
{
    if (m_Rebinding || m_Stopped) {
        return;
    }

    bool needed = false;
    for (const auto& publication : std::as_const(m_Publications)) {
        needed |= !publication->bound && !publication->stored;
    }
    qint64 channelEpoch, generation;
    if (!needed || !m_Env.hostFiles(&channelEpoch, &generation) ||
            (channelEpoch == m_RebindEpoch && generation == m_RebindGeneration)) {
        return;
    }

    // Tried once per host generation: the host's current files either are one of the unbound
    // publications or none of them can come back
    m_Rebinding = true;
    m_RebindEpoch = channelEpoch;
    m_RebindGeneration = generation;

    auto operation = std::make_shared<Operation>();
    operation->kind = Operation::RebindLock;
    operation->channelEpoch = channelEpoch;
    operation->generation = generation;
    Token token = newToken();
    m_Operations.insert(token, operation);
    m_Env.openRequest(token, MsgLock, QJsonObject { { "generation", static_cast<double>(generation) } }, 0, -1);
}

void ProviderPublisher::rebindListed(Operation* operation)
{
    m_Rebinding = false;

    PublicationData data;
    QList<qint64> wireIndex;
    Publication* match = nullptr;
    if (parseList(operation->list, operation->count, operation->totalBytes, &data, &wireIndex) &&
            matchesUnbound(data, &match)) {
        qInfo() << "Clipboard: the host still has publication" << match->data.id << "as generation" << operation->generation;
        bind(match, operation->channelEpoch, operation->generation, operation->lease, wireIndex);
        return;
    }

    if (operation->lease != 0) {
        m_Env.unlock(operation->lease);
    }

    // What is held for unbound publications cannot be served any more
    QList<qint64> failed;
    for (const auto& request : std::as_const(m_Requests)) {
        std::shared_ptr<Publication> publication = m_Publications.value(request->publicationId);
        if (!request->running && (!publication || !publication->bound)) {
            failed.append(request->id);
        }
    }
    for (qint64 id : std::as_const(failed)) {
        finishRequest(id, k_ReplyUnreachable);
    }
}

void ProviderPublisher::keepalive(Publication* publication)
{
    auto operation = std::make_shared<Operation>();
    operation->kind = Operation::Keepalive;
    operation->publicationId = publication->data.id;
    operation->lease = publication->lease;
    Token token = newToken();
    m_Operations.insert(token, operation);
    publication->lastActivityMs = m_Env.nowMs();

    QJsonObject message {
        { "lease", static_cast<double>(publication->lease) },
        { "index", static_cast<double>(publication->wireIndex[publication->firstFile]) },
        { "offset", 0.0 },
        { "length", 0.0 },
    };
    m_Env.openRequest(token, MsgGetFile, message, 0, 0);
}

void ProviderPublisher::requestLockReply(Token token, const QJsonObject& reply)
{
    std::shared_ptr<Operation> operation = m_Operations.take(token);
    if (!operation) {
        return;
    }

    qint64 lease = 0, count = 0, totalBytes = 0;
    readUInt(reply, "lease", &lease);
    readUInt(reply, "count", &count);
    readUInt(reply, "total_bytes", &totalBytes);

    if (operation->kind == Operation::JobLock) {
        if (!m_Job || m_Job->serial != operation->jobSerial) {
            m_Env.unlock(lease);
            return;
        }
        m_Job->lease = lease;
        m_Job->count = count;
        m_Job->totalBytes = totalBytes;
        if (count > k_MaxManifestEntries || totalBytes > m_Job->maxTransferSize) {
            finishJob("The host files are larger than the transfer size limit", Error::TooLarge);
            return;
        }

        m_Job->phase = Job::Listing;
        auto list = std::make_shared<Operation>();
        list->kind = Operation::JobList;
        list->jobSerial = m_Job->serial;
        Token listToken = newToken();
        m_Operations.insert(listToken, list);
        m_Env.openRequest(listToken, MsgGetFileList, QJsonObject { { "lease", static_cast<double>(lease) } },
                          k_MaxManifestBytes, -1);
    }
    else if (operation->kind == Operation::RebindLock) {
        auto list = std::make_shared<Operation>(*operation);
        list->kind = Operation::RebindList;
        list->lease = lease;
        list->count = count;
        list->totalBytes = totalBytes;
        Token listToken = newToken();
        m_Operations.insert(listToken, list);
        m_Env.openRequest(listToken, MsgGetFileList, QJsonObject { { "lease", static_cast<double>(lease) } },
                          k_MaxManifestBytes, -1);
    }
}

void ProviderPublisher::requestData(Token token, const QByteArray& data, bool end)
{
    std::shared_ptr<Operation> operation = m_Operations.value(token);
    if (!operation) {
        return;
    }
    if (!data.isEmpty()) {
        m_Env.consumed(token, data.size());
    }

    switch (operation->kind) {
    case Operation::JobList:
    case Operation::RebindList:
        operation->list.append(data);
        if (!end) {
            return;
        }
        m_Operations.remove(token);
        if (operation->kind == Operation::RebindList) {
            rebindListed(operation.get());
            return;
        }
        if (!m_Job || m_Job->serial != operation->jobSerial) {
            return;
        }
        if (!parseList(operation->list, m_Job->count, m_Job->totalBytes, &m_Job->data, &m_Job->wireIndex)) {
            finishJob("The host sent a file list this Mac cannot use", Error::BadRequest);
            return;
        }
        listed(m_Job.get());
        return;

    case Operation::Keepalive:
        if (end) {
            m_Operations.remove(token);
        }
        return;

    case Operation::Fetch: {
        std::shared_ptr<Request> request = m_Requests.value(operation->requestId);
        if (!request) {
            m_Operations.remove(token);
            return;
        }
        if (!data.isEmpty() && !m_Env.writeContent(request->id, data)) {
            m_Env.cancelRequest(token);
            finishRequest(request->id, k_ReplyIoError);
            return;
        }
        request->written += data.size();
        qint64 now = m_Env.nowMs();
        if (now - request->lastProgressMs >= k_ProgressIntervalMs || end) {
            request->lastProgressMs = now;
            m_Env.writeProgress(request->id, request->written);
        }
        if (end) {
            finishRequest(request->id, request->written == request->size ? QString() : QString(k_ReplyIoError));
        }
        return;
    }

    default:
        return;
    }
}

void ProviderPublisher::requestError(Token token, const QString& code)
{
    std::shared_ptr<Operation> operation = m_Operations.take(token);
    if (!operation) {
        return;
    }

    switch (operation->kind) {
    case Operation::JobLock:
    case Operation::JobList:
        if (!m_Job || m_Job->serial != operation->jobSerial) {
            return;
        }
        // An ACK only goes to the channel the generation was announced on
        if (m_Env.channelEpoch() != m_Job->channelEpoch) {
            finishJob(QString(), QString());
        }
        else if (code == Error::StaleGeneration) {
            finishJob(QString(), Error::StaleGeneration);
        }
        else if (code == Error::TooLarge) {
            finishJob("The host files are larger than the transfer size limit", Error::TooLarge);
        }
        else if (code == Error::NotPermitted) {
            finishJob("The host did not allow access to its files", Error::NotPermitted);
        }
        else {
            finishJob(k_FilesHint, code);
        }
        return;

    case Operation::RebindLock:
    case Operation::RebindList:
        rebindListed(operation.get());
        return;

    case Operation::Keepalive:
    case Operation::Fetch: {
        std::shared_ptr<Publication> publication = m_Publications.value(operation->publicationId);
        bool leaseLost = code == Error::UnknownLease ||
                         (publication && m_Env.channelEpoch() != publication->channelEpoch);
        if (publication && publication->bound && publication->lease == operation->lease && leaseLost) {
            qInfo() << "Clipboard: the host lease of publication" << publication->data.id << "is gone";
            unbind(publication.get());
            // The host's current generation may hold the same files again, even if it was tried
            // before
            m_RebindEpoch = -1;
            m_RebindGeneration = -1;
        }

        if (operation->kind == Operation::Fetch) {
            std::shared_ptr<Request> request = m_Requests.value(operation->requestId);
            if (!request) {
                return;
            }
            if (leaseLost && request->written == 0) {
                // Tried again once the publication is bound to a lease
                request->running = false;
                request->token = 0;
                schedule();
            }
            else {
                finishRequest(request->id, k_ReplyIoError);
            }
        }
        else {
            schedule();
            rebind();
        }
        return;
    }
    }
}

void ProviderPublisher::channelClosed()
{
    // Every lease of the closed channel is gone with it
    for (const auto& publication : std::as_const(m_Publications)) {
        unbind(publication.get());
    }
    m_RebindEpoch = -1;
    m_RebindGeneration = -1;
}

void ProviderPublisher::systemWoke()
{
    for (const auto& publication : std::as_const(m_Publications)) {
        publication->lastActivityMs = 0;
    }
    tick();
}

void ProviderPublisher::tick()
{
    if (m_Stopped) {
        return;
    }

    qint64 now = m_Env.nowMs();
    for (const auto& publication : std::as_const(m_Publications)) {
        bool fetching = false;
        for (const auto& request : std::as_const(m_Requests)) {
            fetching |= request->running && request->publicationId == publication->data.id;
        }
        if (publication->bound && !publication->stored && !fetching &&
                now - publication->lastActivityMs >= k_KeepaliveMs) {
            keepalive(publication.get());
        }
    }

    QList<qint64> expired;
    for (const auto& request : std::as_const(m_Requests)) {
        if (!request->running && request->heldSinceMs >= 0 && now - request->heldSinceMs >= k_HeldRequestMs) {
            expired.append(request->id);
        }
    }
    for (qint64 id : std::as_const(expired)) {
        finishRequest(id, k_ReplyUnreachable);
    }

    rebind();
}

void ProviderPublisher::stop()
{
    if (m_Stopped) {
        return;
    }
    m_Stopped = true;

    QList<qint64> requests = m_Requests.keys();
    for (qint64 id : std::as_const(requests)) {
        std::shared_ptr<Request> request = m_Requests.take(id);
        m_Env.replyContent(id, k_ReplyUnreachable);
    }
    // Every lease still held, by a publication, a request, a rebind or the job, is released once
    QSet<qint64> leases;
    for (const auto& operation : std::as_const(m_Operations)) {
        if (operation->lease != 0) {
            leases.insert(operation->lease);
        }
    }
    m_Operations.clear();
    for (const auto& publication : std::as_const(m_Publications)) {
        if (publication->bound && publication->lease != 0) {
            leases.insert(publication->lease);
        }
        unbind(publication.get());
        m_Env.withdraw(publication->data.id);
    }
    m_Publications.clear();
    if (m_Job && m_Job->lease != 0) {
        leases.insert(m_Job->lease);
    }
    for (qint64 lease : std::as_const(leases)) {
        m_Env.unlock(lease);
    }
    m_Job.reset();
    m_PendingJob.reset();
}

bool ProviderPublisher::hasPublication(const QString& id) const
{
    return m_Publications.contains(id);
}

bool ProviderPublisher::isBound(const QString& id) const
{
    std::shared_ptr<Publication> publication = m_Publications.value(id);
    return publication && publication->bound;
}

bool ProviderPublisher::isTouched(const QString& id) const
{
    std::shared_ptr<Publication> publication = m_Publications.value(id);
    return publication && publication->touched;
}

int ProviderPublisher::leasedCount() const
{
    int leased = 0;
    for (const auto& publication : std::as_const(m_Publications)) {
        leased += publication->bound && !publication->stored ? 1 : 0;
    }
    return leased;
}

int ProviderPublisher::publicationCount() const
{
    return m_Publications.size();
}

bool ProviderPublisher::busy() const
{
    return m_Job != nullptr;
}

}
