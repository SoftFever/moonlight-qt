#include "clipboardworker.h"
#include "channel.h"
#include "fileproviderbridge.h"
#include "pasteboard.h"

#include <QCoreApplication>
#include <QDir>
#include <QStorageInfo>
#include <QTimer>
#include <QtDebug>

using namespace Clipboard;

// Host content pulled automatically per announcement; larger clipboards wait for the explicit
// "bring host clipboard" action
static const qint64 k_PrefetchCap = 16 * 1024 * 1024;

static const qint64 k_FileChunk = 256 * 1024;
static const qint64 k_LeaseIdleMs = 10 * 60 * 1000;
static const qint64 k_ProgressIntervalMs = 500;

// File transfers show progress only once they have run this long
static const qint64 k_ProgressDelayMs = 1000;

static QString downloadBase()
{
    return QDir::homePath() + "/Library/Caches/Moonlight/Clipboard";
}

ClipboardWorker::ClipboardWorker(std::shared_ptr<SharedState> state)
    : m_State(std::move(state))
{
    m_Clock.start();

    // Children move with the worker to its thread; they are started there
    m_PollTimer = new QTimer(this);
    m_PollTimer->setInterval(250);
    connect(m_PollTimer, &QTimer::timeout, this, &ClipboardWorker::pollPasteboard);

    m_LeaseTimer = new QTimer(this);
    m_LeaseTimer->setInterval(30000);
    connect(m_LeaseTimer, &QTimer::timeout, this, &ClipboardWorker::expireLeases);
}

ClipboardWorker::~ClipboardWorker()
{
    Pasteboard::endTransferActivity(m_ServeActivity);
}

void ClipboardWorker::stop()
{
    if (m_Stopped) {
        return;
    }
    if (m_Download) {
        failDownload(QString());
    }
    m_Served.clear();
    m_Leases.clear();
    m_Pulls.clear();
    m_FilesPublishing = HostFilesMark();
    Pasteboard::endTransferActivity(m_ServeActivity);
    m_ServeActivity = nullptr;

    // The timers belong to this thread: they are stopped here and deleted with the worker once
    // the thread has finished. Calls still queued behind stop() find m_Stopped set and return.
    m_PollTimer->stop();
    m_LeaseTimer->stop();
    m_Stopped = true;
}

void ClipboardWorker::channelOpened(bool hostClipboard)
{
    if (m_Stopped) {
        return;
    }

    qint64 changeCount = Pasteboard::changeCount();

    // Connecting never announces: the poll starts from the revision at channel open
    m_LastObservedRevision = changeCount;
    m_Leases.clear();
    m_Served.clear();
    m_Pulls.clear();

    bool focused;
    {
        QMutexLocker lock(&m_State->mutex);

        // When the host has a clipboard it wins at connect, even while its ANNOUNCE is in flight
        if (hostClipboard) {
            m_State->syncedRevision = changeCount;
        }
        m_State->open = true;
        focused = m_State->focused;
    }

    postToSdl(new SdlNotification(SdlNotification::ChannelOpened));

    m_LeaseTimer->start();
    if (focused) {
        m_PollTimer->start();
    }
}

void ClipboardWorker::channelClosed()
{
    if (m_Stopped) {
        return;
    }

    m_PollTimer->stop();
    m_LeaseTimer->stop();
    m_Served.clear();
    m_Leases.clear();
    m_Pulls.clear();
    Pasteboard::endTransferActivity(m_ServeActivity);
    m_ServeActivity = nullptr;

    if (m_Download) {
        failDownload("Bringing the host files failed: the clipboard connection closed");
    }
}

void ClipboardWorker::focusChanged(bool focused)
{
    if (m_Stopped) {
        return;
    }

    if (!focused) {
        m_PollTimer->stop();
        return;
    }

    bool open, clientToHost, hostToClient, hostUnpulled;
    qint64 synced;
    {
        QMutexLocker lock(&m_State->mutex);
        open = m_State->open;
        clientToHost = m_State->clientToHost;
        hostToClient = m_State->hostToClient;
        hostUnpulled = m_State->hostUnpulled;
        synced = m_State->syncedRevision;
    }

    if (!open) {
        return;
    }
    m_PollTimer->start();

    qint64 changeCount = Pasteboard::changeCount();
    m_LastObservedRevision = changeCount;
    switch (focusGainAction(changeCount, synced, clientToHost, hostToClient, hostUnpulled)) {
    case FocusAction::AnnounceClient:
        announceCurrent(changeCount);
        break;
    case FocusAction::InstallHost:
        takeHostClipboard();
        break;
    case FocusAction::None:
        break;
    }
}

void ClipboardWorker::pollPasteboard()
{
    if (m_Stopped) {
        return;
    }

    qint64 changeCount = Pasteboard::changeCount();
    if (changeCount == m_LastObservedRevision) {
        return;
    }
    m_LastObservedRevision = changeCount;
    announceCurrent(changeCount);
}

void ClipboardWorker::announceCurrent(qint64 changeCount)
{
    Pasteboard::Snapshot snapshot = Pasteboard::inspect();
    if (snapshot.sensitive || snapshot.changeCount != changeCount) {
        // Concealed or transient content is never offered; a newer revision gets its own turn
        return;
    }

    QStringList formats = snapshot.formats;
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, changeCount, formats] {
        channel->announce(changeCount, formats);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::hostAnnounced()
{
    if (m_Stopped) {
        return;
    }

    bool focused;
    {
        QMutexLocker lock(&m_State->mutex);
        if (!m_State->open || !m_State->hostToClient) {
            return;
        }
        focused = m_State->focused;
    }

    // A stream in the background records the announcement and pulls it when it gains focus
    if (!focused) {
        return;
    }

    takeHostClipboard();
}

void ClipboardWorker::takeHostClipboard()
{
    bool hasFiles = false;
    {
        QMutexLocker lock(&m_State->mutex);
        for (const AnnouncedFormat& format : std::as_const(m_State->hostFormats)) {
            hasFiles |= format.mime == Mime::Files && m_State->files;
        }
    }

    if (!hasFiles) {
        startPull(false);
    }
    else if (m_Bridge != nullptr) {
        // A file copy carries nothing else worth installing, just as a Finder copy does not
        publishFiles();
    }
    else {
        showNotice("Host copied files - press Ctrl+Alt+Shift+H to bring them to this Mac");
        startPull(false);
    }
}

void ClipboardWorker::publishFiles()
{
    qint64 hostEpoch, channelEpoch, generation, maxTransferSize;
    {
        QMutexLocker lock(&m_State->mutex);
        hostEpoch = m_State->hostEpoch;
        channelEpoch = m_State->channelEpoch;
        generation = m_State->hostGeneration;
        maxTransferSize = std::min(m_State->maxTransferSize, k_MaxTransferHardCap);
        if (m_FilesPublishing.channelEpoch == m_State->channelEpoch && m_FilesPublishing.generation == generation) {
            return;
        }
        m_FilesPublishing.channelEpoch = m_State->channelEpoch;
        m_FilesPublishing.generation = generation;
    }
    m_FilesHostEpoch = hostEpoch;
    m_FilesStartRevision = Pasteboard::changeCount();

    qInfo() << "Clipboard: publishing host files generation" << generation;
    QMetaObject::invokeMethod(m_Bridge, [bridge = m_Bridge, hostEpoch, channelEpoch, generation, maxTransferSize] {
        bridge->publishGeneration(hostEpoch, channelEpoch, generation, maxTransferSize);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::filesPublished(const ProviderPublisher::Outcome& outcome)
{
    if (m_Stopped) {
        return;
    }

    auto notInstalled = [this, &outcome] {
        if (outcome.published) {
            QString id = outcome.publicationId;
            QMetaObject::invokeMethod(m_Bridge, [bridge = m_Bridge, id] {
                bridge->notInstalled(id);
            }, Qt::QueuedConnection);
        }
    };
    // Sent on the attempt's channel only, checked again on the channel's thread: a reconnect may
    // come between a decision here and the ACK going out
    auto ack = [this, generation = outcome.generation, epoch = outcome.channelEpoch](const QString& status) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, generation, status, epoch] {
            channel->sendAck(generation, status, epoch);
        }, Qt::QueuedConnection);
    };

    qint64 currentChannel, hostGeneration;
    {
        QMutexLocker lock(&m_State->mutex);
        currentChannel = m_State->channelEpoch;
        hostGeneration = m_State->hostGeneration;
    }

    // An attempt that failed is answered once, on its own channel; a generation the provider could
    // not take at all is left to Ctrl+Alt+Shift+H, as before, and focus gain does not try it again
    FilesOutcomeAction action = filesOutcomeAction(outcome.published, outcome.ackStatus, outcome.channelEpoch,
                                                   outcome.generation, outcome.hostEpoch, m_FilesPublishing,
                                                   m_FilesHostEpoch, currentChannel, hostGeneration);
    if (!action.ack.isEmpty()) {
        ack(action.ack);
    }
    if (action.notInstalled) {
        notInstalled();
    }
    if (action.clearUnpulled) {
        // Checked again under the lock, for the same reason
        QMutexLocker lock(&m_State->mutex);
        if (m_State->channelEpoch == outcome.channelEpoch && m_State->hostGeneration == outcome.generation) {
            m_State->hostUnpulled = false;
        }
    }
    if (!action.doneWaiting) {
        return;
    }
    qint64 channelEpoch = m_FilesPublishing.channelEpoch;
    m_FilesPublishing = HostFilesMark();
    if (!outcome.published) {
        if (!outcome.notice.isEmpty()) {
            showNotice(outcome.notice);
        }
        return;
    }
    if (!action.install) {
        return;
    }

    // The same guards as any installation of host content
    {
        QMutexLocker lock(&m_State->mutex);
        if (!m_State->open || !m_State->hostToClient || m_State->hostEpoch != outcome.hostEpoch) {
            lock.unlock();
            notInstalled();
            ack(Error::StaleGeneration);
            return;
        }
        if (!m_State->focused) {
            // Published again on the next focus gain
            lock.unlock();
            notInstalled();
            return;
        }
    }
    if (Pasteboard::changeCount() != m_FilesStartRevision) {
        // A copy made on the Mac meanwhile is newer and wins
        notInstalled();
        ack(Error::StaleGeneration);
        return;
    }

    qint64 revision = Pasteboard::writeFiles(outcome.paths);
    m_LastObservedRevision = revision;
    {
        QMutexLocker lock(&m_State->mutex);
        m_State->syncedRevision = revision;
        if (m_State->hostGeneration == outcome.generation) {
            m_State->hostUnpulled = false;
        }
    }
    m_FilesInstalled.channelEpoch = channelEpoch;
    m_FilesInstalled.generation = outcome.generation;
    m_FilesInstalled.revision = revision;

    QString id = outcome.publicationId;
    QMetaObject::invokeMethod(m_Bridge, [bridge = m_Bridge, id, revision] {
        bridge->installed(id, revision);
    }, Qt::QueuedConnection);

    qInfo() << "Clipboard: host files generation" << outcome.generation << "are on the pasteboard as revision" << revision;
    showNotice("Host files are on this Mac's clipboard - paste them in Finder");
    ack(k_AckInstalled);
}

void ClipboardWorker::startPull(bool explicitRequest)
{
    Pull pull;
    QStringList mimes;
    qint64 maxItemSize;
    {
        QMutexLocker lock(&m_State->mutex);
        pull.generation = m_State->hostGeneration;
        pull.hostEpoch = m_State->hostEpoch;
        maxItemSize = m_State->maxItemSize;
        for (const AnnouncedFormat& format : std::as_const(m_State->hostFormats)) {
            if (format.mime != Mime::Files && m_State->formats.contains(format.mime) && !mimes.contains(format.mime)) {
                mimes.append(format.mime);
            }
        }
        if (mimes.isEmpty()) {
            // Only files (or nothing this client reads): nothing to install without the explicit action
            m_State->hostUnpulled = false;
            return;
        }
    }

    pull.startRevision = Pasteboard::changeCount();
    pull.explicitRequest = explicitRequest;
    qInfo() << "Clipboard: pulling host generation" << pull.generation << mimes;

    Token token = nextToken();
    m_Pulls.insert(token, pull);

    qint64 cap = explicitRequest ? maxItemSize * mimes.size() : k_PrefetchCap;
    qint64 generation = pull.generation;
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, token, generation, mimes, maxItemSize, cap] {
        channel->fetchFormats(token, generation, mimes, maxItemSize, cap);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::formatsFetched(Token token, const QHash<QString, QByteArray>& data, const QString& error)
{
    if (m_Stopped) {
        return;
    }

    auto it = m_Pulls.find(token);
    if (it == m_Pulls.end()) {
        return;
    }
    Pull pull = *it;
    m_Pulls.erase(it);

    auto ack = [this, generation = pull.generation](const QString& status) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, generation, status] {
            channel->sendAck(generation, status);
        }, Qt::QueuedConnection);
    };

    if (pull.hostEpoch != m_State->hostEpoch) {
        if (pull.explicitRequest) {
            showNotice("The host clipboard changed - press Ctrl+Alt+Shift+H again to bring the new one");
        }
        ack(Error::StaleGeneration);
        return;
    }

    if (error == Error::TooLarge) {
        if (pull.explicitRequest) {
            showNotice("The host clipboard is larger than the clipboard size limit");
        }
        else {
            showNotice("The host clipboard is large - press Ctrl+Alt+Shift+H to bring it to this Mac");
        }
        ack(Error::TooLarge);
        return;
    }

    if (data.isEmpty()) {
        if (pull.explicitRequest) {
            showNotice("Bringing the host clipboard failed (" + (error.isEmpty() ? QString(Error::IoError) : error) + ")");
        }
        ack(error.isEmpty() ? QString(Error::IoError) : error);
        return;
    }

    install(pull, data);
}

void ClipboardWorker::install(const Pull& pull, const QHash<QString, QByteArray>& data)
{
    auto ack = [this, generation = pull.generation](const QString& status) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, generation, status] {
            channel->sendAck(generation, status);
        }, Qt::QueuedConnection);
    };

    {
        QMutexLocker lock(&m_State->mutex);
        if (!m_State->open || !m_State->hostToClient || m_State->hostEpoch != pull.hostEpoch) {
            lock.unlock();
            ack(Error::StaleGeneration);
            return;
        }
        if (!m_State->focused && !pull.explicitRequest) {
            // Left for the next focus gain, which pulls it again
            return;
        }
    }

    // A copy made on the Mac during the pull is newer than the host's; it wins and the poll
    // announces it instead
    if (Pasteboard::changeCount() != pull.startRevision) {
        ack(Error::StaleGeneration);
        return;
    }

    qint64 revision = Pasteboard::write(data);
    m_LastObservedRevision = revision;
    {
        QMutexLocker lock(&m_State->mutex);
        m_State->syncedRevision = revision;
        if (m_State->hostGeneration == pull.generation) {
            m_State->hostUnpulled = false;
        }
    }

    qInfo() << "Clipboard: installed host generation" << pull.generation << data.keys() << "as revision" << revision;
    if (pull.explicitRequest) {
        showNotice("The host clipboard is on this Mac's clipboard");
    }
    ack(k_AckInstalled);
}

void ClipboardWorker::bringHostClipboard()
{
    if (m_Stopped) {
        return;
    }

    bool open, hostToClient, hasFiles = false, hasOther = false;
    {
        QMutexLocker lock(&m_State->mutex);
        open = m_State->open;
        hostToClient = m_State->hostToClient;
        for (const AnnouncedFormat& format : std::as_const(m_State->hostFormats)) {
            if (format.mime == Mime::Files) {
                hasFiles = m_State->files;
            }
            else if (m_State->formats.contains(format.mime)) {
                hasOther = true;
            }
        }
    }

    if (!open) {
        showNotice("The host clipboard is not connected");
    }
    else if (!hostToClient) {
        showNotice("Copying from the host is turned off");
    }
    else if (hasFiles) {
        qint64 channelEpoch, generation;
        {
            QMutexLocker lock(&m_State->mutex);
            channelEpoch = m_State->channelEpoch;
            generation = m_State->hostGeneration;
        }
        switch (bringFilesAction(m_FilesPublishing, m_FilesInstalled, channelEpoch, generation, Pasteboard::changeCount())) {
        case BringFilesAction::InProgress:
            showNotice("Getting the host files ready - paste them in Finder in a moment");
            break;
        case BringFilesAction::OnClipboard:
            showNotice("The host files are already on this Mac's clipboard - paste them in Finder");
            break;
        case BringFilesAction::Download:
            startDownload();
            break;
        }
    }
    else if (hasOther) {
        startPull(true);
    }
    else {
        showNotice("The host clipboard has nothing new to bring to this Mac");
    }
}

void ClipboardWorker::startDownload()
{
    if (m_Download) {
        showNotice("Already bringing the host files");
        return;
    }

    m_Download = std::make_unique<Download>();
    qint64 generation;
    {
        QMutexLocker lock(&m_State->mutex);
        generation = m_State->hostGeneration;
        m_Download->hostEpoch = m_State->hostEpoch;
    }
    m_Download->startRevision = Pasteboard::changeCount();
    m_Download->activity = Pasteboard::beginTransferActivity();
    m_Download->lastNoticeMs = now();
    showNotice("Bringing the host files...");

    m_DownloadToken = nextToken();
    Token token = m_DownloadToken;
    QJsonObject request { { "generation", static_cast<double>(generation) } };
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, worker = this, token, request] {
        channel->openRequest(worker, token, MsgLock, request, 0, -1);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::requestLockReply(Token token, const QJsonObject& reply)
{
    if (m_Stopped) {
        return;
    }

    if (!m_Download || token != m_DownloadToken) {
        return;
    }

    qint64 maxTransferSize;
    {
        QMutexLocker lock(&m_State->mutex);
        maxTransferSize = std::min(m_State->maxTransferSize, k_MaxTransferHardCap);
    }

    readUInt(reply, "lease", &m_Download->lease);
    readUInt(reply, "count", &m_Download->count);
    readUInt(reply, "total_bytes", &m_Download->totalBytes);

    if (m_Download->count > k_MaxManifestEntries || m_Download->totalBytes > maxTransferSize) {
        failDownload("The host files are larger than the transfer size limit");
        return;
    }

    QDir().mkpath(downloadBase());
    QStorageInfo storage(downloadBase());
    if (storage.isValid() && storage.bytesAvailable() < m_Download->totalBytes) {
        failDownload("Not enough free disk space for the host files");
        return;
    }

    m_Download->phase = Download::Listing;
    m_DownloadToken = nextToken();
    Token listToken = m_DownloadToken;
    QJsonObject request { { "lease", static_cast<double>(m_Download->lease) } };
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, worker = this, listToken, request] {
        channel->openRequest(worker, listToken, MsgGetFileList, request, k_MaxManifestBytes, -1);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::requestData(Token token, const QByteArray& data, bool end)
{
    if (m_Stopped) {
        return;
    }

    if (!m_Download || token != m_DownloadToken) {
        return;
    }

    if (!data.isEmpty()) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, worker = this, token, size = data.size()] {
            channel->consumed(worker, token, size);
        }, Qt::QueuedConnection);
    }

    if (m_Download->phase == Download::Listing) {
        m_Download->listBuffer.append(data);
        if (!end) {
            return;
        }

        // Every entry is validated and renamed before anything is written
        ReceivedPathMapper mapper;
        qint64 total = 0;
        const QList<QByteArray> lines = m_Download->listBuffer.split('\n');
        for (const QByteArray& line : lines) {
            if (line.trimmed().isEmpty()) {
                continue;
            }
            ManifestEntry entry;
            if (!parseManifestEntry(line, &entry) || entry.index != m_Download->entries.size() ||
                    !isValidReceivedPath(entry.path)) {
                failDownload("The host sent a file list this Mac cannot use");
                return;
            }
            QString mapped = mapper.map(entry.path, entry.dir);
            if (mapped.isEmpty()) {
                failDownload("The host sent a file list this Mac cannot use");
                return;
            }
            total += entry.dir ? 0 : entry.size;
            m_Download->entries.append(entry);
            m_Download->mappedPaths.append(mapped);
        }
        m_Download->listBuffer.clear();

        if (m_Download->entries.size() != m_Download->count || total != m_Download->totalBytes) {
            failDownload("The host's file list does not match what it locked");
            return;
        }

        m_Download->root = std::make_unique<StagingRoot>();
        if (!m_Download->root->create(downloadBase(), QString::number(QCoreApplication::applicationPid()))) {
            failDownload("Could not create a folder for the host files");
            return;
        }

        m_Download->phase = Download::Fetching;
        downloadNextEntry();
        return;
    }

    // Fetching
    if (!m_Download->root->writeFile(data)) {
        failDownload("Writing the host files failed");
        return;
    }
    m_Download->receivedBytes += data.size();
    m_Download->fileRemaining -= data.size();

    if (now() - m_Download->lastNoticeMs >= k_ProgressIntervalMs && m_Download->totalBytes > 0) {
        m_Download->lastNoticeMs = now();
        showNotice(QString("Bringing the host files... %1%").arg(m_Download->receivedBytes * 100 / m_Download->totalBytes), 2000);
    }

    if (end) {
        const ManifestEntry& entry = m_Download->entries[m_Download->nextEntry];
        if (m_Download->fileRemaining != 0 || !m_Download->root->endFile(entry.mtime)) {
            failDownload("Writing the host files failed");
            return;
        }
        m_Download->nextEntry++;
        downloadNextEntry();
    }
}

void ClipboardWorker::downloadNextEntry()
{
    while (m_Download->nextEntry < m_Download->entries.size()) {
        const ManifestEntry& entry = m_Download->entries[m_Download->nextEntry];
        const QString& path = m_Download->mappedPaths[m_Download->nextEntry];

        if (entry.dir) {
            if (!m_Download->root->makeDirectory(path)) {
                failDownload("Writing the host files failed");
                return;
            }
            m_Download->nextEntry++;
            continue;
        }

        if (!m_Download->root->beginFile(path)) {
            failDownload("Writing the host files failed");
            return;
        }

        if (entry.size == 0) {
            m_Download->root->endFile(entry.mtime);
            m_Download->nextEntry++;
            continue;
        }

        m_Download->fileRemaining = entry.size;
        m_DownloadToken = nextToken();
        Token token = m_DownloadToken;
        QJsonObject request {
            { "lease", static_cast<double>(m_Download->lease) },
            { "index", static_cast<double>(entry.index) },
            { "offset", 0.0 },
            { "length", static_cast<double>(entry.size) },
        };
        qint64 length = entry.size;
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, worker = this, token, request, length] {
            channel->openRequest(worker, token, MsgGetFile, request, 0, length);
        }, Qt::QueuedConnection);
        return;
    }

    finishDownload();
}

void ClipboardWorker::finishDownload()
{
    qint64 lease = m_Download->lease;
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, lease] {
        channel->sendUnlock(lease);
    }, Qt::QueuedConnection);

    QStringList topLevel;
    for (const QString& path : std::as_const(m_Download->mappedPaths)) {
        if (!path.contains('/')) {
            topLevel.append(m_Download->root->path() + '/' + path);
        }
    }

    // The root stays for as long as this process runs, so a Finder paste is never cut short
    bool unchanged = m_Download->hostEpoch == m_State->hostEpoch &&
                     Pasteboard::changeCount() == m_Download->startRevision;
    if (unchanged) {
        qint64 revision = Pasteboard::writeFiles(topLevel);
        m_LastObservedRevision = revision;
        QMutexLocker lock(&m_State->mutex);
        m_State->syncedRevision = revision;
    }

    Pasteboard::revealInFinder(topLevel);
    Pasteboard::endTransferActivity(m_Download->activity);
    m_Download.reset();
    m_DownloadToken = 0;

    if (unchanged) {
        showNotice("The host files are on this Mac's clipboard - paste them in Finder");
    }
    else {
        // A newer copy on either side wins the clipboard; the files are still at hand
        showNotice("The host files are downloaded and shown in Finder (the clipboard changed meanwhile)");
    }
}

void ClipboardWorker::failDownload(const QString& message)
{
    if (m_Download->lease != 0) {
        qint64 lease = m_Download->lease;
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, lease] {
            channel->sendUnlock(lease);
        }, Qt::QueuedConnection);
    }

    Token token = m_DownloadToken;
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, worker = this, token] {
        channel->cancelRequest(worker, token);
    }, Qt::QueuedConnection);

    if (m_Download->root) {
        // Never published to the pasteboard, so nothing can be reading it
        QString path = m_Download->root->path();
        m_Download->root.reset();
        if (!path.isEmpty()) {
            removeTree(path);
        }
    }

    Pasteboard::endTransferActivity(m_Download->activity);
    m_Download.reset();
    m_DownloadToken = 0;

    if (!message.isEmpty()) {
        qWarning() << "Clipboard:" << message;
        showNotice(message);
    }
}

void ClipboardWorker::requestError(Token token, const QString& code)
{
    if (m_Stopped) {
        return;
    }

    if (m_Download && token == m_DownloadToken) {
        if (code == Error::TooLarge) {
            failDownload("The host files are larger than the transfer size limit");
        }
        else if (code == Error::NotPermitted) {
            failDownload("The host did not allow access to its files");
        }
        else {
            failDownload("Bringing the host files failed (" + code + ")");
        }
    }
}

bool ClipboardWorker::fenceHolds(qint64 revision)
{
    // The generation being served must still be what the Mac clipboard holds, and it must not
    // have become sensitive since it was announced
    Pasteboard::Snapshot snapshot = Pasteboard::inspect();
    return snapshot.changeCount == revision && !snapshot.sensitive;
}

void ClipboardWorker::respondError(qint64 epoch, quint32 streamId, const QString& code)
{
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, epoch, streamId, code] {
        channel->respondError(epoch, streamId, code, QString());
    }, Qt::QueuedConnection);
}

void ClipboardWorker::serveBuffer(qint64 epoch, quint32 streamId, const QByteArray& data)
{
    if (data.isEmpty()) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, epoch, streamId] {
            channel->respondData(epoch, streamId, QByteArray(), true);
        }, Qt::QueuedConnection);
        return;
    }

    // Handed over in chunks as the channel asks for them, so its write queue stays bounded
    Served served;
    served.epoch = epoch;
    served.buffer = data;
    m_Served.insert(streamId, std::move(served));
    wantData(streamId);
}

void ClipboardWorker::serveGet(qint64 epoch, quint32 streamId, qint64 revision, const QString& mime, qint64 maxItemSize)
{
    if (m_Stopped) {
        return;
    }
    if (!fenceHolds(revision)) {
        respondError(epoch, streamId, Error::StaleGeneration);
        return;
    }

    QByteArray data;
    if (!Pasteboard::read(mime, maxItemSize, &data)) {
        respondError(epoch, streamId, data.size() > maxItemSize ? Error::TooLarge : Error::IoError);
        return;
    }

    if (!fenceHolds(revision)) {
        respondError(epoch, streamId, Error::StaleGeneration);
        return;
    }

    qInfo() << "Clipboard: serving" << mime << "(" << data.size() << "bytes) to the host";
    serveBuffer(epoch, streamId, data);
}

void ClipboardWorker::serveLock(qint64 epoch, quint32 streamId, qint64 revision, qint64 maxTransferSize)
{
    if (m_Stopped) {
        return;
    }
    if (m_Leases.size() >= k_MaxLeases) {
        respondError(epoch, streamId, Error::Busy);
        return;
    }
    if (!fenceHolds(revision)) {
        respondError(epoch, streamId, Error::StaleGeneration);
        return;
    }

    QStringList paths = Pasteboard::filePaths();
    if (paths.isEmpty()) {
        respondError(epoch, streamId, Error::IoError);
        return;
    }

    // The first read under a protected folder can wait here on macOS's access prompt
    Lease lease;
    QString errorCode;
    if (!buildManifest(paths, maxTransferSize, &lease.manifest, &errorCode)) {
        respondError(epoch, streamId, errorCode);
        return;
    }

    if (!fenceHolds(revision)) {
        respondError(epoch, streamId, Error::StaleGeneration);
        return;
    }

    lease.startedMs = now();
    lease.lastUsedMs = lease.startedMs;
    qint64 leaseId = m_NextLease++;
    QJsonObject reply {
        { "lease", static_cast<double>(leaseId) },
        { "count", static_cast<double>(lease.manifest.entries.size()) },
        { "total_bytes", static_cast<double>(lease.manifest.totalBytes) },
    };
    m_Leases.insert(leaseId, std::move(lease));

    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, epoch, streamId, reply] {
        channel->respondLockReply(epoch, streamId, reply);
    }, Qt::QueuedConnection);
}

void ClipboardWorker::serveFileList(qint64 epoch, quint32 streamId, const QJsonObject& request)
{
    if (m_Stopped) {
        return;
    }

    qint64 leaseId;
    if (!readUInt(request, "lease", &leaseId)) {
        respondError(epoch, streamId, Error::BadRequest);
        return;
    }

    auto it = m_Leases.find(leaseId);
    if (it == m_Leases.end()) {
        respondError(epoch, streamId, Error::UnknownLease);
        return;
    }

    it->lastUsedMs = now();
    QByteArray list;
    for (const ManifestEntry& entry : std::as_const(it->manifest.entries)) {
        list.append(encodeManifestEntry(entry));
    }
    serveBuffer(epoch, streamId, list);
}

void ClipboardWorker::serveFile(qint64 epoch, quint32 streamId, const QJsonObject& request)
{
    if (m_Stopped) {
        return;
    }

    qint64 leaseId, index, offset, length;
    if (!readUInt(request, "lease", &leaseId) || !readUInt(request, "index", &index) ||
            !readUInt(request, "offset", &offset) || !readUInt(request, "length", &length)) {
        respondError(epoch, streamId, Error::BadRequest);
        return;
    }

    auto it = m_Leases.find(leaseId);
    if (it == m_Leases.end() || index >= it->manifest.local.size()) {
        respondError(epoch, streamId, Error::UnknownLease);
        return;
    }
    it->lastUsedMs = now();

    const LocalEntry& entry = it->manifest.local[index];
    Served served;
    served.epoch = epoch;
    served.lease = leaseId;
    served.reader = std::make_shared<EntryReader>();
    QString errorCode;
    if (!served.reader->open(entry, offset, length, &errorCode)) {
        respondError(epoch, streamId, errorCode);
        return;
    }

    if (length == 0) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, epoch, streamId] {
            channel->respondData(epoch, streamId, QByteArray(), true);
        }, Qt::QueuedConnection);
        return;
    }

    if (m_ServeActivity == nullptr) {
        m_ServeActivity = Pasteboard::beginTransferActivity();
    }
    m_Served.insert(streamId, std::move(served));
    wantData(streamId);
}

void ClipboardWorker::wantData(quint32 streamId)
{
    auto it = m_Served.find(streamId);
    if (m_Stopped || it == m_Served.end()) {
        return;
    }

    qint64 epoch = it->epoch;
    QString errorCode;
    QByteArray chunk;
    bool end;
    if (it->reader) {
        chunk = it->reader->read(k_FileChunk, &errorCode);
        end = it->reader->remaining() == 0;
    }
    else {
        chunk = it->buffer.mid(it->offset, k_FileChunk);
        it->offset += chunk.size();
        end = it->offset >= it->buffer.size();
    }

    if (!errorCode.isEmpty()) {
        m_Served.erase(it);
        respondError(epoch, streamId, errorCode);
    }
    else {
        qint64 leaseId = it->lease;
        if (end) {
            m_Served.erase(it);
        }

        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, epoch, streamId, chunk, end] {
            channel->respondData(epoch, streamId, chunk, end);
        }, Qt::QueuedConnection);

        auto lease = m_Leases.find(leaseId);
        if (leaseId != 0 && lease != m_Leases.end()) {
            lease->servedBytes += chunk.size();
            reportServeProgress(leaseId);
        }
    }

    if (m_Served.isEmpty()) {
        Pasteboard::endTransferActivity(m_ServeActivity);
        m_ServeActivity = nullptr;
    }
}

void ClipboardWorker::reportServeProgress(qint64 leaseId)
{
    const Lease& lease = m_Leases[leaseId];
    if (lease.manifest.totalBytes <= 0 || now() - m_LastServeNoticeMs < k_ProgressIntervalMs) {
        return;
    }

    // Quick transfers finish before anyone would read a progress line
    if (now() - lease.startedMs < k_ProgressDelayMs) {
        return;
    }

    m_LastServeNoticeMs = now();
    qint64 percent = std::min<qint64>(100, lease.servedBytes * 100 / lease.manifest.totalBytes);
    showNotice(QString("Copying files to the host... %1%").arg(percent), 2000);
}

void ClipboardWorker::cancelServe(quint32 streamId)
{
    if (m_Stopped) {
        return;
    }

    m_Served.remove(streamId);
    if (m_Served.isEmpty()) {
        Pasteboard::endTransferActivity(m_ServeActivity);
        m_ServeActivity = nullptr;
    }
}

void ClipboardWorker::unlock(qint64 lease)
{
    if (m_Stopped) {
        return;
    }

    m_Leases.remove(lease);
}

void ClipboardWorker::expireLeases()
{
    if (m_Stopped) {
        return;
    }

    for (auto it = m_Leases.begin(); it != m_Leases.end();) {
        if (now() - it->lastUsedMs > k_LeaseIdleMs) {
            it = m_Leases.erase(it);
        }
        else {
            ++it;
        }
    }
}
