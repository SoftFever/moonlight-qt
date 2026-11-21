#include "clipboardsession.h"
#include "clipboardworker.h"
#include "fileproviderbridge.h"
#include "pasteboard.h"

#include "backend/identitymanager.h"
#include "backend/nvcomputer.h"
#include "streaming/session.h"

#include <QDateTime>
#include <QDir>
#include <QThread>

#include <mutex>
#include <QtDebug>

#include <errno.h>
#include <signal.h>

using namespace Clipboard;

static const int k_ThreadJoinTimeoutMs = 3000;

static const qint64 k_ClientMaxItemSize = 64LL * 1024 * 1024;

// Whether the SDL loop takes clipboard notifications. Posting checks it and pushes under the
// lock, so once setSdlLoopRunning(false) has taken the lock no poster (a worker thread, an SDL
// timer callback) can push after the drain that follows.
static std::mutex s_PostLock;
static bool s_SdlLoopRunning;

// The latest notice shown; only the SDL thread touches it
static quint32 s_NoticeSerial;

void Clipboard::postToSdl(SdlNotification* notification)
{
    std::lock_guard<std::mutex> lock(s_PostLock);
    if (!s_SdlLoopRunning) {
        delete notification;
        return;
    }

    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CLIPBOARD;
    event.user.data1 = notification;
    if (SDL_PushEvent(&event) != 1) {
        delete notification;
    }
}

// Takes clipboard notifications nobody will handle out of SDL's queue
static void drainSdlNotifications()
{
    SDL_Event events[32];
    QList<SDL_Event> others;
    int count;
    while ((count = SDL_PeepEvents(events, 32, SDL_GETEVENT, SDL_USEREVENT, SDL_USEREVENT)) > 0) {
        for (int i = 0; i < count; i++) {
            if (events[i].user.code == SDL_CODE_CLIPBOARD) {
                delete static_cast<SdlNotification*>(events[i].user.data1);
            }
            else {
                others.append(events[i]);
            }
        }
    }
    for (SDL_Event& event : others) {
        SDL_PushEvent(&event);
    }
}

void Clipboard::setSdlLoopRunning(bool running)
{
    {
        std::lock_guard<std::mutex> lock(s_PostLock);
        s_SdlLoopRunning = running;
    }
    if (running) {
        // Hide timers left from an earlier stream can no longer match
        s_NoticeSerial++;
    }
    else {
        drainSdlNotifications();
    }
}

void Clipboard::showNotice(const QString& text, int durationMs)
{
    qInfo() << "Clipboard notice:" << text;

    SdlNotification* notification = new SdlNotification(SdlNotification::Notice);
    notification->text = text;
    notification->durationMs = durationMs;
    postToSdl(notification);
}

static Uint32 postHideNotice(Uint32, void* param)
{
    // SDL's timer thread: hand the hide back to the SDL thread
    SdlNotification* notification = new SdlNotification(SdlNotification::HideNotice);
    notification->serial = static_cast<quint32>(reinterpret_cast<uintptr_t>(param));
    postToSdl(notification);
    return 0;
}

void ClipboardSession::dispatch(ClipboardSession* session, void* payload)
{
    std::unique_ptr<SdlNotification> notification(static_cast<SdlNotification*>(payload));
    Session* stream = Session::get();

    switch (notification->kind) {
    case SdlNotification::Notice:
        if (stream != nullptr) {
            quint32 serial = ++s_NoticeSerial;
            stream->getOverlayManager().updateOverlayText(Overlay::OverlayStatusUpdate,
                                                          notification->text.toUtf8().constData());
            stream->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, true);
            SDL_AddTimer(notification->durationMs, postHideNotice, reinterpret_cast<void*>(static_cast<uintptr_t>(serial)));
        }
        break;
    case SdlNotification::HideNotice:
        if (stream != nullptr && notification->serial == s_NoticeSerial) {
            stream->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, false);
        }
        break;
    default:
        if (session != nullptr) {
            session->handleNotification(notification.release());
        }
        break;
    }
}

// Download roots are named <pid>-<random>; a live process's roots are never touched
static bool ownedByLiveProcess(const QString& name)
{
    bool ok = false;
    qint64 pid = name.section('-', 0, 0).toLongLong(&ok);
    return ok && pid > 0 && (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM);
}



ClipboardSession::ClipboardSession(NvComputer* computer, const Options& options, const Callbacks& callbacks)
    : m_State(std::make_shared<SharedState>()),
      m_Callbacks(callbacks),
      m_Barrier(this)
{
    m_Barrier.setMapperEnabled(options.mapMacShortcuts);

    bool readsDenied = options.clientToHost && Pasteboard::readsDenied();
    if (readsDenied) {
        showNotice("Copying to the host is blocked: allow Moonlight in System Settings > Privacy & Security > Paste from Other Apps", 8000);
    }

    ClipboardChannel::Target target;
    target.address = computer->activeAddress.address();
    target.httpsPort = computer->activeHttpsPort;
    target.serverCert = computer->serverCert;
    target.sslConfig = IdentityManager::get()->getSslConfig();
    target.hello = buildHello(options.hostToClient, options.clientToHost, options.files, readsDenied,
                              k_ClientMaxItemSize, k_MaxTransferHardCap);

    // Download roots left by Moonlight processes that have exited
    sweepStagingRoots(QDir::homePath() + "/Library/Caches/Moonlight/Clipboard",
                      QDateTime::currentSecsSinceEpoch(), ownedByLiveProcess);

    m_Channel = new ClipboardChannel(m_State, target);
    m_Worker = new ClipboardWorker(m_State);
    m_Channel->setClient(m_Worker);
    m_Worker->setChannel(m_Channel);

    // Host file copies become items in Finder that a normal paste copies, when host files may
    // come to this Mac at all
    if (options.hostToClient && options.files) {
        m_Bridge = new FileProviderBridge(m_State, computer->name);
        m_Bridge->setChannel(m_Channel);
        m_Bridge->setWorker(m_Worker);
        m_Channel->addSink(m_Bridge);
        m_Worker->setBridge(m_Bridge);
        m_BridgeThread = new QThread();
        m_BridgeThread->setObjectName("ClipboardFileProvider");
        m_Bridge->moveToThread(m_BridgeThread);
        m_BridgeThread->start();
        QMetaObject::invokeMethod(m_Bridge, [bridge = m_Bridge] {
            bridge->start();
        }, Qt::QueuedConnection);
    }

    m_ChannelThread = new QThread();
    m_ChannelThread->setObjectName("ClipboardChannel");
    m_WorkerThread = new QThread();
    m_WorkerThread->setObjectName("ClipboardWorker");

    m_Channel->moveToThread(m_ChannelThread);
    m_Worker->moveToThread(m_WorkerThread);
    m_ChannelThread->start();
    m_WorkerThread->start();

    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel] {
        channel->start();
    }, Qt::QueuedConnection);
}

ClipboardSession::~ClipboardSession()
{
    m_State->stopping = true;
    m_Barrier.channelClosed();

    // Each object releases what belongs to its thread and then ends that thread's loop. The
    // bridge goes first, so its withdrawals reach the extension while the channel still answers
    // requests in flight.
    bool bridgeDone = true;
    if (m_Bridge != nullptr) {
        QMetaObject::invokeMethod(m_Bridge, [bridge = m_Bridge] {
            bridge->stop();
            QThread::currentThread()->quit();
        }, Qt::QueuedConnection);
        bridgeDone = m_BridgeThread->wait(k_ThreadJoinTimeoutMs);
    }
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel] {
        channel->stop();
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] {
        worker->stop();
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);

    bool channelDone = m_ChannelThread->wait(k_ThreadJoinTimeoutMs);
    bool workerDone = m_WorkerThread->wait(k_ThreadJoinTimeoutMs);

    if (channelDone && workerDone && bridgeDone) {
        delete m_Channel;
        delete m_Worker;
        delete m_Bridge;
        delete m_ChannelThread;
        delete m_WorkerThread;
        delete m_BridgeThread;
    }
    else {
        // A thread stuck in a native call (such as a pasteboard prompt) keeps its objects; they
        // reference each other, so both are left to the process exit that follows the stream
        qWarning() << "Clipboard threads did not stop in time; leaving them to process exit";
    }

    // Anything the threads posted before they stopped
    drainSdlNotifications();
}

bool ClipboardSession::filterInput(const SDL_Event& event)
{
    return m_Barrier.filter(event, SDL_GetTicks64());
}

void ClipboardSession::handleNotification(void* payload)
{
    std::unique_ptr<SdlNotification> notification(static_cast<SdlNotification*>(payload));

    switch (notification->kind) {
    case SdlNotification::AckResolved:
        m_Barrier.ackResolved(notification->revision, notification->installed);
        if (notification->installed && m_FileDropRevisions.remove(notification->revision)) {
            showNotice("The files are ready on the host - paste again");
        }
        break;
    case SdlNotification::ChannelOpened:
    {
        bool macHost;
        {
            QMutexLocker lock(&m_State->mutex);
            macHost = m_State->hostOs == "macos";
        }
        m_Barrier.setMacHost(macHost);
        if (m_Callbacks.hostKnown) {
            m_Callbacks.hostKnown(macHost);
        }
        break;
    }
    case SdlNotification::ChannelClosed:
        m_Barrier.channelClosed();
        m_FileDropRevisions.clear();
        break;
    case SdlNotification::Notice:
    case SdlNotification::HideNotice:
        // Handled by dispatch()
        break;
    }
}

void ClipboardSession::focusChanged(bool focused)
{






    qInfo() << "Clipboard: stream window" << (focused ? "gained" : "lost") << "focus";
    {
        QMutexLocker lock(&m_State->mutex);
        m_State->focused = focused;
    }

    if (!focused) {
        m_Barrier.focusLost();
    }

    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, focused] {
        worker->focusChanged(focused);
    }, Qt::QueuedConnection);
}

void ClipboardSession::bringHostClipboard()
{
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] {
        worker->bringHostClipboard();
    }, Qt::QueuedConnection);
}

int ClipboardSession::tick(int maxWaitMs)
{
    Uint64 now = SDL_GetTicks64();
    m_Barrier.tick(now);

    qint64 remaining = m_Barrier.msUntilDeadline(now);
    if (remaining >= 0 && remaining < maxWaitMs) {
        return static_cast<int>(std::max<qint64>(remaining, 1));
    }
    return maxWaitMs;
}

bool ClipboardSession::barrierActive()
{
    QMutexLocker lock(&m_State->mutex);
    return m_State->open && m_State->clientToHost;
}

qint64 ClipboardSession::currentRevision()
{
    return Pasteboard::changeCount();
}

qint64 ClipboardSession::syncedRevision()
{
    QMutexLocker lock(&m_State->mutex);
    return m_State->syncedRevision;
}

bool ClipboardSession::ensureAnnounced(qint64* revision)
{
    // Reading the types is quick and never raises the paste-privacy alert. The formats belong to
    // the revision read with them, which the paste then waits for.
    Pasteboard::Snapshot snapshot = Pasteboard::inspect();
    if (snapshot.sensitive) {
        return false;
    }

    *revision = snapshot.changeCount;
    qint64 announced = snapshot.changeCount;
    QStringList formats = snapshot.formats;
    QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, announced, formats] {
        channel->announce(announced, formats);
    }, Qt::QueuedConnection);
    return true;
}

void ClipboardSession::replayEvent(const SDL_Event& event)
{
    m_Callbacks.replayEvent(event);
}

void ClipboardSession::mappedPasteIntercepted()
{
    m_Callbacks.consumeHeldCommand();
}

void ClipboardSession::pasteDropped(qint64 revision, PasteBarrier::DropReason reason)
{
    bool hasFiles = false;
    {
        QMutexLocker lock(&m_State->mutex);
        for (const SharedState::PendingAnnounce& announce : std::as_const(m_State->pending)) {
            if (announce.revision == revision && announce.hasFiles) {
                hasFiles = true;
            }
        }
    }

    switch (reason) {
    case PasteBarrier::DropReason::Timeout:
        if (hasFiles) {
            m_FileDropRevisions.insert(revision);
            showNotice("Copying the files to the host - paste again when they are ready");
        }
        else {
            showNotice("Paste not sent: the host did not take the clipboard in time");
        }
        break;
    case PasteBarrier::DropReason::Error:
        showNotice("Paste not sent: the host could not take the clipboard");
        break;
    case PasteBarrier::DropReason::FocusLost:
        showNotice("Paste not sent: the stream window lost focus");
        break;
    case PasteBarrier::DropReason::ChannelClosed:
        if (!m_State->stopping) {
            showNotice("Paste not sent: the clipboard connection closed");
        }
        break;
    }
}
