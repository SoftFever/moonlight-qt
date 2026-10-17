#include "fileproviderbridge.h"
#include "channel.h"
#include "clipboardworker.h"
#include "pasteboard.h"
#include "providerprotocol.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QMutex>
#include <QStorageInfo>
#include <QTimer>
#include <QUuid>
#include <QtDebug>

#include <limits>

#import <AppKit/AppKit.h>
#import <FileProvider/FileProvider.h>

#include <sys/stat.h>
#include <unistd.h>

// This file is built without ARC

using namespace Clipboard;

// How long publishing waits for the connection to the extension, and how long the published
// top-level items get to appear on disk
static const int k_ConnectWaitMs = 5000;
static const int64_t k_ResolveTimeoutNs = 10 * NSEC_PER_SEC;
static const int k_MaxHostNameBytes = 64;

static const char* const k_EnableHint =
    "To paste host files directly, turn on Moonlight in System Settings > General > Login Items & Extensions > "
    "File Providers (Ctrl+Alt+Shift+H brings them now)";
static const char* const k_FilesHint = "Host copied files - press Ctrl+Alt+Shift+H to bring them to this Mac";

// Lets Objective-C callbacks on other threads reach the bridge until it stops. The bridge is
// deleted only after its thread has finished, so a pointer read under the mutex is safe to post to.
struct BridgeGuard
{
    QMutex mutex;
    FileProviderBridge* bridge = nullptr;
};

template<typename F>
static bool post(const std::shared_ptr<BridgeGuard>& guard, F function)
{
    QMutexLocker lock(&guard->mutex);
    FileProviderBridge* bridge = guard->bridge;
    if (bridge == nullptr) {
        return false;
    }
    QMetaObject::invokeMethod(bridge, [bridge, function]() mutable {
        function(bridge);
    }, Qt::QueuedConnection);
    return true;
}

static NSString* toNS(const QString& string)
{
    return string.toNSString();
}

static NSError* replyError(const QString& error)
{
    if (error.isEmpty()) {
        return nil;
    }
    if (error == ProviderPublisher::k_ReplyNoSpace) {
        return [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteOutOfSpaceError userInfo:nil];
    }
    if (error == ProviderPublisher::k_ReplyCancelled) {
        return [NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil];
    }
    if (error == ProviderPublisher::k_ReplyUnreachable) {
        return [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorServerUnreachable userInfo:nil];
    }
    return [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil];
}

// The object the extension calls on this process
@interface MLBridgeExport : NSObject <MLProviderPublisher>
{
    std::shared_ptr<BridgeGuard> _guard;
}
- (instancetype)initWithGuard:(const std::shared_ptr<BridgeGuard>&)guard;
@end

@implementation MLBridgeExport

- (instancetype)initWithGuard:(const std::shared_ptr<BridgeGuard>&)guard
{
    self = [super init];
    if (self) {
        _guard = guard;
    }
    return self;
}

- (void)writeContents:(int64_t)requestId
          publication:(NSString*)publicationId
                entry:(int64_t)entryIndex
               handle:(NSFileHandle*)handle
                reply:(void (^)(NSError*))reply
{
    int fd = dup(handle.fileDescriptor);
    void* copied = [reply copy];
    QString publication = QString::fromNSString(publicationId);
    bool posted = fd >= 0 && post(_guard, [requestId, publication, entryIndex, fd, copied](FileProviderBridge* bridge) {
        bridge->writeContents(requestId, publication, entryIndex, fd, copied);
    });
    if (!posted) {
        // The stream is ending
        if (fd >= 0) {
            close(fd);
        }
        reply(replyError(ProviderPublisher::k_ReplyUnreachable));
        [(id)copied release];
    }
}

- (void)cancelContents:(int64_t)requestId
{
    post(_guard, [requestId](FileProviderBridge* bridge) {
        bridge->cancelContents(requestId);
    });
}

- (void)touched:(NSString*)publicationId
{
    QString publication = QString::fromNSString(publicationId);
    post(_guard, [publication](FileProviderBridge* bridge) {
        bridge->touched(publication);
    });
}

- (void)stored:(NSString*)publicationId
{
    QString publication = QString::fromNSString(publicationId);
    post(_guard, [publication](FileProviderBridge* bridge) {
        bridge->stored(publication);
    });
}

@end

struct FileProviderBridge::Native
{
    std::shared_ptr<BridgeGuard> guard = std::make_shared<BridgeGuard>();
    NSFileProviderDomain* domain = nil;
    NSXPCConnection* connection = nil;
    MLBridgeExport* exported = nil;
    id wakeObserver = nil;
    bool domainPresent = false;
    bool domainEnabled = false;
    bool helloDone = false;
    QString rootPath; // where the domain is on disk, for free space on its volume

    ~Native()
    {
        [domain release];
        [connection release];
        [exported release];
    }

    id<MLProviderExtension> proxy(void (^errorHandler)(NSError*))
    {
        return connection != nil ? [connection remoteObjectProxyWithErrorHandler:errorHandler] : nil;
    }
};

FileProviderBridge::FileProviderBridge(std::shared_ptr<SharedState> state, const QString& hostName)
    : m_State(std::move(state)),
      m_Native(std::make_unique<Native>())
{
    // The host's name names its folder in Finder; the extension makes it unique and safe
    QString name = hostName.isEmpty() ? QString("Host") : hostName;
    while (name.toUtf8().size() > k_MaxHostNameBytes) {
        name.chop(name.size() >= 2 && name.at(name.size() - 1).isLowSurrogate() ? 2 : 1);
    }
    m_HostName = name + QString::fromUtf8(" — Moonlight");
    m_PublisherId = QUuid::createUuid().toString(QUuid::Id128);
    m_Native->guard->bridge = this;
}

FileProviderBridge::~FileProviderBridge() = default;

void FileProviderBridge::start()
{
    m_Publisher = std::make_unique<ProviderPublisher>(environment());

    m_TickTimer = new QTimer(this);
    m_TickTimer->setInterval(1000);
    connect(m_TickTimer, &QTimer::timeout, this, [this] {
        m_Publisher->tick();
    });
    m_TickTimer->start();

    std::shared_ptr<BridgeGuard> guard = m_Native->guard;
    m_Native->wakeObserver = [[[NSWorkspace sharedWorkspace].notificationCenter
        addObserverForName:NSWorkspaceDidWakeNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification*) {
        post(guard, [](FileProviderBridge* bridge) {
            bridge->systemWoke();
        });
    }] retain];

    refreshDomain([] {});
}

void FileProviderBridge::stop()
{
    if (m_Stopped) {
        return;
    }
    m_Stopped = true;
    {
        QMutexLocker lock(&m_Native->guard->mutex);
        m_Native->guard->bridge = nullptr;
    }

    delete m_TickTimer;
    m_TickTimer = nullptr;
    if (m_Native->wakeObserver != nil) {
        [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:m_Native->wakeObserver];
        [m_Native->wakeObserver release];
        m_Native->wakeObserver = nil;
    }

    // Withdrawals go out before the connection closes; the extension removes whatever does not
    // arrive once this process has been gone for a minute
    if (m_Publisher) {
        m_Publisher->stop();
    }
    for (auto it = m_Contents.cbegin(); it != m_Contents.cend(); ++it) {
        close(it.value().fd);
        void (^block)(NSError*) = (void (^)(NSError*))it.value().reply;
        block(replyError(ProviderPublisher::k_ReplyUnreachable));
        [block release];
    }
    m_Contents.clear();

    if (m_Native->connection != nil) {
        dispatch_group_t withdrawals = dispatch_group_create();
        dispatch_group_enter(withdrawals);
        // A withdrawal of nothing, queued behind the real ones on the same connection: its
        // reply means they have all been handled
        id<MLProviderExtension> proxy = m_Native->proxy(^(NSError*) {
            dispatch_group_leave(withdrawals);
        });
        [proxy withdraw:@"" reply:^{
            dispatch_group_leave(withdrawals);
        }];
        dispatch_group_wait(withdrawals, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
        dispatch_release(withdrawals);

        [m_Native->connection invalidate];
        [m_Native->connection release];
        m_Native->connection = nil;
    }
}

void FileProviderBridge::refreshDomain(std::function<void()> then)
{
    // getDomains and addDomain answer on their own queues; the result comes back to this thread
    std::shared_ptr<BridgeGuard> guard = m_Native->guard;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        auto find = []() -> NSFileProviderDomain* {
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            __block NSFileProviderDomain* found = nil;
            [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain*>* domains, NSError* error) {
                for (NSFileProviderDomain* domain in domains) {
                    if ([domain.identifier isEqualToString:MLProviderDomainIdentifier]) {
                        found = [domain retain];
                    }
                }
                if (error != nil) {
                    qWarning() << "Clipboard: listing File Provider domains failed:" << QString::fromNSString(error.description);
                }
                dispatch_semaphore_signal(done);
            }];
            dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
            dispatch_release(done);
            return found;
        };

        NSFileProviderDomain* domain = find();
        if (domain == nil) {
            // Another stream process may be adding it at the same moment; it counts as present
            // once it is listed. Moonlight never removes it, which would turn the provider off.
            NSFileProviderDomain* wanted = [[NSFileProviderDomain alloc] initWithIdentifier:MLProviderDomainIdentifier
                                                                                displayName:MLProviderDomainDisplayName];
            dispatch_semaphore_t added = dispatch_semaphore_create(0);
            [NSFileProviderManager addDomain:wanted completionHandler:^(NSError* error) {
                if (error != nil) {
                    qInfo() << "Clipboard: adding the File Provider domain:" << QString::fromNSString(error.description);
                }
                dispatch_semaphore_signal(added);
            }];
            dispatch_semaphore_wait(added, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
            dispatch_release(added);
            [wanted release];

            domain = find();
            for (int attempt = 0; domain == nil && attempt < 5; attempt++) {
                usleep(500 * 1000);
                domain = find();
            }
        }

        // Fetched files are written on the domain's volume, which is where free space matters
        __block QString rootPath;
        if (domain != nil) {
            dispatch_semaphore_t located = dispatch_semaphore_create(0);
            [[NSFileProviderManager managerForDomain:domain]
                getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier
                                 completionHandler:^(NSURL* url, NSError*) {
                if (url != nil) {
                    rootPath = QString::fromNSString(url.path);
                }
                dispatch_semaphore_signal(located);
            }];
            dispatch_semaphore_wait(located, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
            dispatch_release(located);
        }
        QString foundRoot = rootPath;

        if (!post(guard, [domain, then, foundRoot](FileProviderBridge* bridge) {
                [bridge->m_Native->domain release];
                bridge->m_Native->domain = domain;
                if (!foundRoot.isEmpty()) {
                    bridge->m_Native->rootPath = foundRoot;
                }
                bridge->m_Native->domainPresent = domain != nil;
                bridge->m_Native->domainEnabled = domain != nil && domain.userEnabled;
                if (domain == nil) {
                    bridge->setAvailability(Availability::Unavailable);
                }
                else if (!domain.userEnabled) {
                    bridge->setAvailability(Availability::Disabled);
                }
                else if (bridge->m_Native->helloDone) {
                    bridge->setAvailability(Availability::Ready);
                }
                else {
                    bridge->setAvailability(Availability::Connecting);
                    bridge->connectService();
                }
                then();
            })) {
            [domain release];
        }
    });
}

void FileProviderBridge::connectService()
{
    if (m_Connecting || m_Stopped || m_Native->domain == nil) {
        return;
    }
    m_Connecting = true;

    std::shared_ptr<BridgeGuard> guard = m_Native->guard;
    auto failed = [guard](NSError* error) {
        qWarning() << "Clipboard: no connection to the File Provider extension:" << QString::fromNSString(error.description);
        post(guard, [](FileProviderBridge* bridge) {
            bridge->m_Connecting = false;
            bridge->scheduleReconnect();
        });
    };

    NSFileProviderManager* manager = [NSFileProviderManager managerForDomain:m_Native->domain];
    [manager getServiceWithName:MLProviderServiceName
                 itemIdentifier:NSFileProviderRootContainerItemIdentifier
              completionHandler:^(NSFileProviderService* service, NSError* error) {
        if (service == nil) {
            failed(error);
            return;
        }
        [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection* connection, NSError* connectionError) {
            if (connection == nil) {
                failed(connectionError);
                return;
            }
            [connection retain];
            bool posted = post(guard, [connection](FileProviderBridge* bridge) {
                Native* native = bridge->m_Native.get();
                [native->connection invalidate];
                [native->connection release];
                native->connection = connection;
                native->helloDone = false;

                [native->exported release];
                native->exported = [[MLBridgeExport alloc] initWithGuard:native->guard];
                connection.exportedInterface = MLProviderPublisherInterface();
                connection.exportedObject = native->exported;
                connection.remoteObjectInterface = MLProviderExtensionInterface();

                // The handlers name the connection by address: a block holding it would keep it alive
                std::shared_ptr<BridgeGuard> guard = native->guard;
                const void* key = connection;
                void (^lost)(void) = ^{
                    post(guard, [key](FileProviderBridge* bridge) {
                        if (bridge->m_Native->connection == key) {
                            bridge->connectionLost();
                        }
                    });
                };
                connection.interruptionHandler = lost;
                connection.invalidationHandler = lost;
                [connection resume];

                id<MLProviderExtension> proxy = native->proxy(^(NSError* error) {
                    qWarning() << "Clipboard: the File Provider extension did not answer:" << QString::fromNSString(error.description);
                });
                [proxy helloWithPublisher:toNS(bridge->m_PublisherId)
                              displayName:toNS(bridge->m_HostName)
                                    reply:^(NSArray<NSDictionary*>* publications, NSError* helloError) {
                    QList<ProviderPublisher::HeldPublication> held;
                    for (NSDictionary* publication in publications) {
                        ProviderPublisher::HeldPublication state;
                        state.id = QString::fromNSString(publication[MLPubKeyId]);
                        state.touched = [publication[MLPubKeyTouched] boolValue];
                        state.stored = [publication[MLPubKeyStored] boolValue];
                        held.append(state);
                    }
                    QString message = helloError != nil ? QString::fromNSString(helloError.localizedDescription) : QString();
                    post(guard, [key, held, message](FileProviderBridge* bridge) {
                        if (bridge->m_Native->connection != key) {
                            return;
                        }
                        bridge->m_Connecting = false;
                        if (!message.isEmpty()) {
                            qWarning() << "Clipboard: the File Provider extension refused this stream:" << message;
                            bridge->connectionLost();
                            return;
                        }
                        qInfo() << "Clipboard: connected to the File Provider extension";
                        bridge->m_Native->helloDone = true;
                        bridge->m_ReconnectAttempt = 0;
                        bridge->m_Publisher->attached(held);
                        if (bridge->m_Native->domainEnabled) {
                            bridge->setAvailability(Availability::Ready);
                        }
                    });
                }];
            });
            if (!posted) {
                [connection invalidate];
                [connection release];
            }
        }];
    }];
}

void FileProviderBridge::connectionLost()
{
    if (m_Stopped) {
        return;
    }
    qInfo() << "Clipboard: the connection to the File Provider extension ended; reconnecting";

    [m_Native->connection invalidate];
    [m_Native->connection release];
    m_Native->connection = nil;
    m_Native->helloDone = false;
    m_Connecting = false;

    // Requests the extension sent on that connection are gone with it
    QList<qint64> requests = m_Contents.keys();
    for (qint64 requestId : std::as_const(requests)) {
        m_Publisher->cancelContents(requestId);
    }
    if (m_Availability == Availability::Ready) {
        setAvailability(Availability::Connecting);
    }
    scheduleReconnect();
}

void FileProviderBridge::scheduleReconnect()
{
    if (m_Stopped) {
        return;
    }
    static const int k_DelaysMs[] = { 500, 1000, 2000, 4000 };
    int delay = k_DelaysMs[qMin(m_ReconnectAttempt, 3)];
    m_ReconnectAttempt++;
    QTimer::singleShot(delay, this, [this] {
        if (!m_Stopped && m_Native->connection == nil) {
            connectService();
        }
    });
}

void FileProviderBridge::setAvailability(Availability availability)
{
    m_Availability = availability;
    runPendingPublish();
}

void FileProviderBridge::publishGeneration(qint64 hostEpoch, qint64 channelEpoch, qint64 generation, qint64 maxTransferSize)
{
    if (m_Stopped) {
        return;
    }

    if (m_PendingPublish) {
        ProviderPublisher::Outcome replaced;
        replaced.generation = m_PendingPublish->generation;
        replaced.hostEpoch = m_PendingPublish->hostEpoch;
        replaced.channelEpoch = m_PendingPublish->channelEpoch;
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, replaced] {
            worker->filesPublished(replaced);
        }, Qt::QueuedConnection);
    }
    m_PendingPublish = std::make_unique<PendingPublish>();
    m_PendingPublish->hostEpoch = hostEpoch;
    m_PendingPublish->channelEpoch = channelEpoch;
    m_PendingPublish->generation = generation;
    m_PendingPublish->maxTransferSize = maxTransferSize;

    // The user may have turned the provider on or off since the last copy. A connection that is
    // not up a while after that check is not waited for.
    refreshDomain([this, generation] {
        runPendingPublish();
        QTimer::singleShot(k_ConnectWaitMs, this, [this, generation] {
            if (m_PendingPublish && m_PendingPublish->generation == generation && m_Availability == Availability::Connecting) {
                qWarning() << "Clipboard: the File Provider extension is not connected; the host files stay on the host";
                std::unique_ptr<PendingPublish> pending = std::move(m_PendingPublish);
                fallBack(*pending, false);
            }
        });
    });
}

void FileProviderBridge::fallBack(const PendingPublish& pending, bool disabled)
{
    ProviderPublisher::Outcome outcome;
    outcome.generation = pending.generation;
    outcome.hostEpoch = pending.hostEpoch;
    outcome.channelEpoch = pending.channelEpoch;
    if (disabled && !m_EnableHintShown) {
        m_EnableHintShown = true;
        outcome.notice = k_EnableHint;
    }
    else {
        outcome.notice = k_FilesHint;
    }
    QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, outcome] {
        worker->filesPublished(outcome);
    }, Qt::QueuedConnection);
}

void FileProviderBridge::runPendingPublish()
{
    if (!m_PendingPublish || m_Availability == Availability::Connecting) {
        return;
    }
    std::unique_ptr<PendingPublish> pending = std::move(m_PendingPublish);

    if (m_Availability == Availability::Ready) {
        QString folder = QDateTime::currentDateTime().toString("yyyy-MM-dd HH.mm.ss");
        m_Publisher->publishGeneration(pending->hostEpoch, pending->channelEpoch, pending->generation, pending->maxTransferSize, folder);
        return;
    }

    fallBack(*pending, m_Availability == Availability::Disabled);
}

void FileProviderBridge::installed(const QString& publicationId, qint64 revision)
{
    if (m_Publisher) {
        m_Publisher->installed(publicationId, revision);
    }
}

void FileProviderBridge::notInstalled(const QString& publicationId)
{
    if (m_Publisher) {
        m_Publisher->notInstalled(publicationId);
    }
}

void FileProviderBridge::requestData(Token token, const QByteArray& data, bool end)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->requestData(token, data, end);
    }
}

void FileProviderBridge::requestLockReply(Token token, const QJsonObject& reply)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->requestLockReply(token, reply);
    }
    else {
        qint64 lease = 0;
        readUInt(reply, "lease", &lease);
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, lease] {
            channel->sendUnlock(lease);
        }, Qt::QueuedConnection);
    }
}

void FileProviderBridge::requestError(Token token, const QString& code)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->requestError(token, code);
    }
}

void FileProviderBridge::channelOpened(bool)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->tick();
    }
}

void FileProviderBridge::channelClosed()
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->channelClosed();
    }
}

void FileProviderBridge::writeContents(qint64 requestId, const QString& publicationId, qint64 entryIndex, int fd, void* reply)
{
    if (m_Stopped || m_Contents.contains(requestId)) {
        close(fd);
        void (^block)(NSError*) = (void (^)(NSError*))reply;
        block(replyError(ProviderPublisher::k_ReplyUnreachable));
        [block release];
        return;
    }
    m_Contents.insert(requestId, { fd, reply });
    m_Publisher->writeContents(requestId, publicationId, entryIndex);
}

void FileProviderBridge::cancelContents(qint64 requestId)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->cancelContents(requestId);
    }
}

void FileProviderBridge::touched(const QString& publicationId)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->touched(publicationId);
    }
}

void FileProviderBridge::stored(const QString& publicationId)
{
    if (m_Publisher && !m_Stopped) {
        m_Publisher->stored(publicationId);
    }
}

void FileProviderBridge::systemWoke()
{
    if (m_Publisher && !m_Stopped) {
        qInfo() << "Clipboard: the Mac woke; checking the host leases of published files";
        m_Publisher->systemWoke();
    }
}

void FileProviderBridge::reply(qint64 requestId, const QString& error)
{
    Content content = m_Contents.take(requestId);
    if (content.reply == nullptr) {
        return;
    }
    close(content.fd);
    void (^block)(NSError*) = (void (^)(NSError*))content.reply;
    block(replyError(error));
    [block release];
}

ProviderPublisher::Environment FileProviderBridge::environment()
{
    ProviderPublisher::Environment env;
    QElapsedTimer* clock = new QElapsedTimer();
    clock->start();
    std::shared_ptr<QElapsedTimer> sharedClock(clock);
    env.nowMs = [sharedClock] { return sharedClock->elapsed(); };
    env.changeCount = [] { return Pasteboard::changeCount(); };
    env.hostFiles = [state = m_State](qint64* channelEpoch, qint64* generation) {
        QMutexLocker lock(&state->mutex);
        bool hasFiles = false;
        for (const AnnouncedFormat& format : std::as_const(state->hostFormats)) {
            hasFiles |= format.mime == Mime::Files;
        }
        *channelEpoch = state->channelEpoch;
        *generation = state->hostGeneration;
        return state->open && state->files && state->hostToClient && hasFiles && state->hostGeneration != 0;
    };
    env.channelEpoch = [state = m_State] { return static_cast<qint64>(state->channelEpoch); };

    env.openRequest = [this](Token token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, sink = this, token, type, request, maxBytes, exactLength] {
            channel->openRequest(sink, token, type, request, maxBytes, exactLength);
        }, Qt::QueuedConnection);
    };
    env.cancelRequest = [this](Token token) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, sink = this, token] {
            channel->cancelRequest(sink, token);
        }, Qt::QueuedConnection);
    };
    env.consumed = [this](Token token, qint64 bytes) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, sink = this, token, bytes] {
            channel->consumed(sink, token, bytes);
        }, Qt::QueuedConnection);
    };
    env.unlock = [this](qint64 lease) {
        QMetaObject::invokeMethod(m_Channel, [channel = m_Channel, lease] {
            channel->sendUnlock(lease);
        }, Qt::QueuedConnection);
    };

    std::shared_ptr<BridgeGuard> guard = m_Native->guard;
    env.publish = [this, guard](const ProviderPublisher::PublicationData& data, std::function<void(const QString&)> done) {
        NSMutableArray<NSString*>* paths = [NSMutableArray arrayWithCapacity:data.paths.size()];
        NSMutableData* sizes = [NSMutableData dataWithLength:data.paths.size() * sizeof(int64_t)];
        NSMutableData* mtimes = [NSMutableData dataWithLength:data.paths.size() * sizeof(int64_t)];
        NSMutableData* dirs = [NSMutableData dataWithLength:data.paths.size()];
        for (int i = 0; i < data.paths.size(); i++) {
            [paths addObject:toNS(data.paths[i])];
            static_cast<int64_t*>(sizes.mutableBytes)[i] = data.sizes[i];
            static_cast<int64_t*>(mtimes.mutableBytes)[i] = data.mtimes[i];
            static_cast<uint8_t*>(dirs.mutableBytes)[i] = data.dirs[i] ? 1 : 0;
        }
        NSDictionary* publication = @{
            MLPubKeyId: toNS(data.id),
            MLPubKeyFolder: toNS(data.folderName),
            MLPubKeyPaths: paths,
            MLPubKeySizes: sizes,
            MLPubKeyMtimes: mtimes,
            MLPubKeyDirs: dirs,
        };

        id<MLProviderExtension> proxy = m_Native->proxy(^(NSError* error) {
            QString message = QString::fromNSString(error.localizedDescription);
            post(guard, [done, message](FileProviderBridge*) {
                done(message.isEmpty() ? QString("connection_lost") : message);
            });
        });
        if (proxy == nil) {
            done("not_connected");
            return;
        }
        [proxy publish:publication reply:^(NSError* error) {
            QString message = error != nil ? QString::fromNSString(error.localizedDescription) : QString();
            post(guard, [done, message](FileProviderBridge*) {
                done(message);
            });
        }];
    };
    env.retire = [this, guard](const QString& publicationId, std::function<void(bool)> done) {
        id<MLProviderExtension> proxy = m_Native->proxy(^(NSError*) {
            post(guard, [done](FileProviderBridge*) {
                done(false);
            });
        });
        if (proxy == nil) {
            done(false);
            return;
        }
        [proxy retire:toNS(publicationId) reply:^(BOOL accepted) {
            post(guard, [done, accepted](FileProviderBridge*) {
                done(accepted);
            });
        }];
    };
    env.withdraw = [this](const QString& publicationId) {
        id<MLProviderExtension> proxy = m_Native->proxy(^(NSError*) {
        });
        [proxy withdraw:toNS(publicationId) reply:^{
        }];
    };
    env.writeProgress = [this](qint64 requestId, qint64 bytes) {
        id<MLProviderExtension> proxy = m_Native->proxy(^(NSError*) {
        });
        [proxy writeProgress:requestId bytes:bytes];
    };

    env.resolve = [this, guard](const QString& publicationId, const QStringList& itemIds,
                                std::function<void(const QStringList&)> done) {
        NSFileProviderDomain* domain = [m_Native->domain retain];
        NSMutableArray<NSString*>* identifiers = [NSMutableArray array];
        for (const QString& itemId : itemIds) {
            [identifiers addObject:toNS(itemId)];
        }
        [identifiers retain];
        Q_UNUSED(publicationId);

        // The items must exist on disk before their URLs go on the pasteboard; the system
        // creates them from the working set, which can take a moment after publishing. Waiting
        // for the domain to stabilize would not do: an item the user put into the domain stays
        // unsynced, and the domain then never stabilizes.
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, k_ResolveTimeoutNs);
            NSFileProviderManager* manager = [NSFileProviderManager managerForDomain:domain];

            QStringList paths;
            for (NSString* identifier in identifiers) {
                // Asked again until the deadline: an item the system has not taken in yet has no
                // location
                NSURL* url = nil;
                QString lastError;
                while (url == nil && dispatch_time(DISPATCH_TIME_NOW, 0) < deadline) {
                    dispatch_semaphore_t resolved = dispatch_semaphore_create(0);
                    __block NSURL* found = nil;
                    __block NSError* failure = nil;
                    [manager getUserVisibleURLForItemIdentifier:identifier completionHandler:^(NSURL* location, NSError* error) {
                        found = [location retain];
                        failure = [error retain];
                        dispatch_semaphore_signal(resolved);
                    }];
                    // A late answer writes into the block's own copy of these variables and
                    // only leaks what it found
                    if (dispatch_semaphore_wait(resolved, deadline) != 0) {
                        dispatch_release(resolved);
                        break;
                    }
                    dispatch_release(resolved);
                    url = found;
                    if (failure != nil) {
                        lastError = QString::fromNSString(failure.description);
                        [failure release];
                    }
                    if (url == nil) {
                        usleep(100 * 1000);
                    }
                }
                if (url == nil) {
                    qWarning() << "Clipboard: no location for" << QString::fromNSString(identifier) << ":" << lastError;
                    paths.clear();
                    break;
                }

                BOOL scoped = [url startAccessingSecurityScopedResource];
                struct stat st;
                bool exists = false;
                while (!(exists = lstat(url.fileSystemRepresentation, &st) == 0) &&
                       dispatch_time(DISPATCH_TIME_NOW, 0) < deadline) {
                    usleep(50 * 1000);
                }
                if (scoped) {
                    [url stopAccessingSecurityScopedResource];
                }
                QString path = QString::fromNSString(url.path);
                [url release];
                if (!exists) {
                    qWarning() << "Clipboard:" << path << "did not appear on disk in time";
                    paths.clear();
                    break;
                }
                paths.append(path);
            }
            [identifiers release];
            [domain release];

            post(guard, [done, paths](FileProviderBridge*) {
                done(paths);
            });
        });
    };

    env.freeBytes = [this] {
        QStorageInfo storage(m_Native->rootPath.isEmpty() ? QDir::homePath() : m_Native->rootPath);
        return storage.isValid() ? storage.bytesAvailable() : std::numeric_limits<qint64>::max();
    };
    env.writeContent = [this](qint64 requestId, const QByteArray& data) {
        auto it = m_Contents.constFind(requestId);
        if (it == m_Contents.cend()) {
            return false;
        }
        const char* bytes = data.constData();
        qint64 remaining = data.size();
        while (remaining > 0) {
            ssize_t written = write(it.value().fd, bytes, remaining);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                return false;
            }
            bytes += written;
            remaining -= written;
        }
        return true;
    };
    env.replyContent = [this](qint64 requestId, const QString& error) {
        reply(requestId, error);
    };
    env.published = [this](const ProviderPublisher::Outcome& outcome) {
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker, outcome] {
            worker->filesPublished(outcome);
        }, Qt::QueuedConnection);
    };
    return env;
}
