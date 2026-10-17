// Moonlight's File Provider extension: shows the files a host copied as "Moonlight Host Files"
// in Finder and fetches their contents from the stream process that published them.
//
// Stream processes (publishers) connect through a restricted service, publish the manifests of
// host copies and serve file contents on request. The catalogue (ProviderTree) is persisted in
// the extension's container so items keep their identifiers across extension restarts, and
// every fetched file is cloned into a private store so a publication no longer needs the host
// once all of its files have been fetched.
//
// All state lives on one serial queue. File Provider and XPC callbacks hop onto it.

#import <FileProvider/FileProvider.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <os/log.h>

#include "providerprotocol.h"
#include "providertree.h"

#include <map>
#include <memory>

#include <copyfile.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FP = Clipboard::Provider;

static os_log_t s_Log;

static NSString* const k_ErrorDomain = @"com.moonlight-stream.Moonlight.FileProvider";

// How long a fetch waits for a detached publisher to come back, and how long a detached
// publisher's publications survive without it
static const int64_t k_DetachedFetchWaitSecs = 10;
static const int64_t k_DetachedRemovalSecs = 60;
static const size_t k_MaxOutstandingFetches = 64;

// A deleted item is reported back this long after its deletion was answered, and once more this
// much later
static const int64_t k_RestoreDelayMs = 1000;
static const int64_t k_RestoreFollowUpMs = 5000;

static std::string toStd(NSString* string)
{
    const char* utf8 = string.UTF8String;
    return utf8 != nullptr ? std::string(utf8) : std::string();
}

static NSString* toNS(const std::string& string)
{
    NSString* result = [[NSString alloc] initWithBytes:string.data() length:string.size() encoding:NSUTF8StringEncoding];
    return result != nil ? result : @"";
}

static std::string foldName(const std::string& name)
{
    return toStd(toNS(name).precomposedStringWithCanonicalMapping.lowercaseString);
}

static std::string treeId(NSFileProviderItemIdentifier identifier)
{
    if ([identifier isEqualToString:NSFileProviderRootContainerItemIdentifier]) {
        return FP::k_RootId;
    }
    return toStd(identifier);
}

static NSFileProviderItemIdentifier systemId(const std::string& id)
{
    if (id == FP::k_RootId) {
        return NSFileProviderRootContainerItemIdentifier;
    }
    return toNS(id);
}

static NSError* unreachableError()
{
    return [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorServerUnreachable userInfo:nil];
}

static NSError* publisherError(const std::string& reason)
{
    return [NSError errorWithDomain:k_ErrorDomain code:1 userInfo:@{ NSLocalizedDescriptionKey: toNS(reason) }];
}

static int64_t nowSecs()
{
    return static_cast<int64_t>([NSDate date].timeIntervalSince1970);
}

static int64_t nowMs()
{
    return static_cast<int64_t>([NSDate date].timeIntervalSince1970 * 1000);
}

#pragma mark - Items

@interface MLItem : NSObject <NSFileProviderItem>
- (instancetype)initWithInfo:(const FP::ItemInfo&)info;
@end

@implementation MLItem
{
    FP::ItemInfo _info;
}

- (instancetype)initWithInfo:(const FP::ItemInfo&)info
{
    self = [super init];
    if (self) {
        _info = info;
    }
    return self;
}

- (NSFileProviderItemIdentifier)itemIdentifier
{
    return systemId(_info.id);
}

- (NSFileProviderItemIdentifier)parentItemIdentifier
{
    return systemId(_info.parentId);
}

- (NSString*)filename
{
    return _info.kind == FP::Kind::Root ? MLProviderDomainDisplayName : toNS(_info.filename);
}

- (UTType*)contentType
{
    NSString* extension = toNS(_info.filename).pathExtension;
    UTType* byExtension = extension.length > 0 ? [UTType typeWithFilenameExtension:extension] : nil;
    if (_info.dir) {
        // A copied bundle (an .app, a .pages document) stays a bundle
        return _info.kind == FP::Kind::Entry && [byExtension conformsToType:UTTypePackage] ? byExtension : UTTypeFolder;
    }
    return byExtension != nil && ![byExtension conformsToType:UTTypeDirectory] ? byExtension : UTTypeData;
}

- (NSNumber*)documentSize
{
    return _info.dir ? nil : @(_info.size);
}

- (NSNumber*)childItemCount
{
    return _info.dir ? @(_info.childCount) : nil;
}

- (NSDate*)contentModificationDate
{
    return [NSDate dateWithTimeIntervalSince1970:_info.mtime];
}

- (NSDate*)creationDate
{
    return [NSDate dateWithTimeIntervalSince1970:_info.mtime];
}

- (NSFileProviderItemVersion*)itemVersion
{
    NSData* version = [toNS(_info.version) dataUsingEncoding:NSUTF8StringEncoding];
    return [[NSFileProviderItemVersion alloc] initWithContentVersion:version metadataVersion:version];
}

- (NSFileProviderFileSystemFlags)fileSystemFlags
{
    NSFileProviderFileSystemFlags flags = NSFileProviderFileSystemUserReadable | NSFileProviderFileSystemUserWritable;
    if (_info.dir) {
        flags |= NSFileProviderFileSystemUserExecutable;
    }
    return flags;
}

// Items the system may not change are locked on disk (uchg), and a Finder copy keeps the lock,
// so pasted files would come out locked. The items therefore allow every change, and the
// extension answers each change by restoring what was published (see modifyItem and deleteItem).
- (NSFileProviderItemCapabilities)capabilities
{
    return NSFileProviderItemCapabilitiesAllowsReading | NSFileProviderItemCapabilitiesAllowsWriting |
           NSFileProviderItemCapabilitiesAllowsRenaming | NSFileProviderItemCapabilitiesAllowsReparenting |
           NSFileProviderItemCapabilitiesAllowsTrashing | NSFileProviderItemCapabilitiesAllowsDeleting;
}

@end

static NSArray<MLItem*>* itemsOf(const std::vector<FP::ItemInfo>& infos)
{
    NSMutableArray<MLItem*>* items = [NSMutableArray arrayWithCapacity:infos.size()];
    for (const FP::ItemInfo& info : infos) {
        [items addObject:[[MLItem alloc] initWithInfo:info]];
    }
    return items;
}

// Our page cursors carry a prefix, so the system's initial-page constants read as the start
static NSFileProviderPage pageFromCursor(const std::string& cursor)
{
    return cursor.empty() ? nil : [toNS("m:" + cursor) dataUsingEncoding:NSUTF8StringEncoding];
}

static std::string cursorFromPage(NSFileProviderPage page)
{
    NSString* string = [[NSString alloc] initWithData:page encoding:NSUTF8StringEncoding];
    return [string hasPrefix:@"m:"] ? toStd([string substringFromIndex:2]) : std::string();
}

#pragma mark - Extension

@class MLFileProviderExtension;

// One stream process's connection
@interface MLPublisherSession : NSObject <MLProviderExtension>
@property (weak) MLFileProviderExtension* owner;
@property (weak) NSXPCConnection* connection;
@property (copy) NSString* publisherId;
@property BOOL invalidated;
@end

@interface MLFileProviderExtension : NSObject <NSFileProviderReplicatedExtension, NSFileProviderServicing, NSXPCListenerDelegate>
@property (readonly) NSXPCListener* listener;
@property (readonly) dispatch_queue_t queue;

// The rest runs on the queue
- (void)session:(MLPublisherSession*)session
          hello:(NSString*)publisherId
    displayName:(NSString*)displayName
          reply:(void (^)(NSArray<NSDictionary*>*, NSError*))reply;
- (void)session:(MLPublisherSession*)session publish:(NSDictionary*)publication reply:(void (^)(NSError*))reply;
- (void)session:(MLPublisherSession*)session retire:(NSString*)publicationId reply:(void (^)(BOOL))reply;
- (void)session:(MLPublisherSession*)session withdraw:(NSString*)publicationId;
- (void)writeProgress:(int64_t)requestId bytes:(int64_t)bytes;
- (void)sessionEnded:(MLPublisherSession*)session;
- (std::vector<FP::ItemInfo>)itemsFor:(const std::string&)containerId cursor:(std::string*)cursor;
- (std::vector<FP::ItemInfo>)workingSetFrom:(std::string*)cursor;
- (FP::Changes)changesSince:(const std::string&)anchor;
- (std::string)currentAnchor;
// An invalidated instance answers enumerations with an error: an empty answer would read as
// every item having gone
- (BOOL)isInvalidated;
@end

@interface MLPublisherServiceSource : NSObject <NSFileProviderServiceSource>
@property (weak) MLFileProviderExtension* owner;
@end

@implementation MLPublisherServiceSource

- (NSFileProviderServiceName)serviceName
{
    return MLProviderServiceName;
}

// Only processes that can manage the domain, that is Moonlight itself, may publish
- (BOOL)isRestricted
{
    return YES;
}

- (NSXPCListenerEndpoint*)makeListenerEndpointAndReturnError:(NSError**)error
{
    return self.owner.listener.endpoint;
}

@end

@implementation MLPublisherSession

- (void)helloWithPublisher:(NSString*)publisherId
               displayName:(NSString*)displayName
                     reply:(void (^)(NSArray<NSDictionary*>*, NSError*))reply
{
    MLFileProviderExtension* owner = self.owner;
    dispatch_async(owner.queue, ^{
        [owner session:self hello:publisherId displayName:displayName reply:reply];
    });
}

- (void)publish:(NSDictionary*)publication reply:(void (^)(NSError*))reply
{
    MLFileProviderExtension* owner = self.owner;
    dispatch_async(owner.queue, ^{
        [owner session:self publish:publication reply:reply];
    });
}

- (void)retire:(NSString*)publicationId reply:(void (^)(BOOL))reply
{
    MLFileProviderExtension* owner = self.owner;
    dispatch_async(owner.queue, ^{
        [owner session:self retire:publicationId reply:reply];
    });
}

- (void)withdraw:(NSString*)publicationId reply:(void (^)(void))reply
{
    MLFileProviderExtension* owner = self.owner;
    dispatch_async(owner.queue, ^{
        [owner session:self withdraw:publicationId];
        reply();
    });
}

- (void)writeProgress:(int64_t)requestId bytes:(int64_t)bytes
{
    MLFileProviderExtension* owner = self.owner;
    dispatch_async(owner.queue, ^{
        [owner writeProgress:requestId bytes:bytes];
    });
}

@end

@interface MLContainerEnumerator : NSObject <NSFileProviderEnumerator>
- (instancetype)initWithOwner:(MLFileProviderExtension*)owner container:(const std::string&)container;
@end

@implementation MLContainerEnumerator
{
    __weak MLFileProviderExtension* _owner;
    std::string _container;
}

- (instancetype)initWithOwner:(MLFileProviderExtension*)owner container:(const std::string&)container
{
    self = [super init];
    if (self) {
        _owner = owner;
        _container = container;
    }
    return self;
}

- (void)invalidate
{
}

- (void)enumerateItemsForObserver:(id<NSFileProviderEnumerationObserver>)observer startingAtPage:(NSFileProviderPage)page
{
    MLFileProviderExtension* owner = _owner;
    if (owner == nil || [owner isInvalidated]) {
        [observer finishEnumeratingWithError:unreachableError()];
        return;
    }
    std::string cursor = cursorFromPage(page);
    std::vector<FP::ItemInfo> items = [owner itemsFor:_container cursor:&cursor];
    [observer didEnumerateItems:itemsOf(items)];
    [observer finishEnumeratingUpToPage:pageFromCursor(cursor)];
}

@end

@interface MLWorkingSetEnumerator : NSObject <NSFileProviderEnumerator>
- (instancetype)initWithOwner:(MLFileProviderExtension*)owner;
@end

@implementation MLWorkingSetEnumerator
{
    __weak MLFileProviderExtension* _owner;
}

- (instancetype)initWithOwner:(MLFileProviderExtension*)owner
{
    self = [super init];
    if (self) {
        _owner = owner;
    }
    return self;
}

- (void)invalidate
{
}

- (void)enumerateItemsForObserver:(id<NSFileProviderEnumerationObserver>)observer startingAtPage:(NSFileProviderPage)page
{
    if (_owner == nil || [_owner isInvalidated]) {
        [observer finishEnumeratingWithError:unreachableError()];
        return;
    }
    std::string cursor = cursorFromPage(page);
    std::string from = cursor;
    std::vector<FP::ItemInfo> items = [_owner workingSetFrom:&cursor];
    os_log_debug(s_Log, "working set from '%{public}s': %zu items, next '%{public}s'", from.c_str(), items.size(), cursor.c_str());
    [observer didEnumerateItems:itemsOf(items)];
    [observer finishEnumeratingUpToPage:pageFromCursor(cursor)];
}

- (void)enumerateChangesForObserver:(id<NSFileProviderChangeObserver>)observer fromSyncAnchor:(NSFileProviderSyncAnchor)anchor
{
    if (_owner == nil || [_owner isInvalidated]) {
        [observer finishEnumeratingWithError:unreachableError()];
        return;
    }
    NSString* anchorString = [[NSString alloc] initWithData:anchor encoding:NSUTF8StringEncoding];
    FP::Changes changes = [_owner changesSince:toStd(anchorString)];
    os_log_debug(s_Log, "changes since %{public}@: %{public}s%zu updated, %zu deleted, now %{public}s", anchorString,
                 changes.expired ? "expired, " : "", changes.updated.size(), changes.deleted.size(), changes.anchor.c_str());
    if (changes.expired) {
        os_log_error(s_Log, "the system's anchor %{public}@ has expired (current %{public}s)", anchorString, [_owner currentAnchor].c_str());
        [observer finishEnumeratingWithError:[NSError errorWithDomain:NSFileProviderErrorDomain
                                                                 code:NSFileProviderErrorSyncAnchorExpired
                                                             userInfo:nil]];
        return;
    }

    // Deletions first, so an item that takes a removed item's name never meets it
    if (!changes.deleted.empty()) {
        NSMutableArray<NSFileProviderItemIdentifier>* deleted = [NSMutableArray array];
        for (const std::string& id : changes.deleted) {
            [deleted addObject:systemId(id)];
        }
        [observer didDeleteItemsWithIdentifiers:deleted];
    }
    if (!changes.updated.empty()) {
        [observer didUpdateItems:itemsOf(changes.updated)];
    }
    [observer finishEnumeratingChangesUpToSyncAnchor:[toNS(changes.anchor) dataUsingEncoding:NSUTF8StringEncoding]
                                          moreComing:changes.moreComing];
}

- (void)currentSyncAnchorWithCompletionHandler:(void (^)(NSFileProviderSyncAnchor))completionHandler
{
    completionHandler([toNS([_owner currentAnchor]) dataUsingEncoding:NSUTF8StringEncoding]);
}

@end

@interface MLEmptyEnumerator : NSObject <NSFileProviderEnumerator>
@end

@implementation MLEmptyEnumerator

- (void)invalidate
{
}

- (void)enumerateItemsForObserver:(id<NSFileProviderEnumerationObserver>)observer startingAtPage:(NSFileProviderPage)page
{
    [observer finishEnumeratingUpToPage:nil];
}

@end

// A fetchContents call in flight
struct Fetch
{
    int64_t requestId = 0;
    std::string publicationId;
    int64_t entryIndex = 0;
    std::string publisherId;
    NSURL* url = nil;
    NSFileHandle* handle = nil;
    NSProgress* progress = nil;
    MLItem* item = nil;
    void (^completion)(NSURL*, NSFileProviderItem, NSError*) = nil;
    bool sent = false; // writeContents went to the publisher
};

// A publisher's connection state; publishers survive their connection for a while
struct PublisherState
{
    MLPublisherSession* session = nil;
    int64_t detachedSince = 0; // 0 while attached
};

@implementation MLFileProviderExtension
{
    NSFileProviderDomain* _domain;
    MLPublisherServiceSource* _serviceSource;
    std::unique_ptr<FP::Tree> _tree;
    std::map<std::string, PublisherState> _publishers;
    std::map<int64_t, std::shared_ptr<Fetch>> _fetches;
    int64_t _nextRequestId;
    NSURL* _stateURL;
    NSURL* _storeURL;
    NSURL* _fetchURL;
    BOOL _saveScheduled;
    BOOL _saveRetryScheduled;
    int _saveFailures;
    // Set by invalidate: the system has replaced this instance, which then changes nothing
    BOOL _invalidated;
    NSHashTable<MLPublisherSession*>* _sessions;
}

- (instancetype)initWithDomain:(NSFileProviderDomain*)domain
{
    self = [super init];
    if (self) {
        s_Log = os_log_create("com.moonlight-stream.Moonlight.FileProvider", "extension");
        _domain = domain;
        _queue = dispatch_queue_create("com.moonlight-stream.Moonlight.FileProvider.state", DISPATCH_QUEUE_SERIAL);
        _nextRequestId = 1;
        _sessions = [NSHashTable weakObjectsHashTable];
        _tree = std::make_unique<FP::Tree>(toStd(NSUUID.UUID.UUIDString), foldName);

        NSFileManager* fileManager = NSFileManager.defaultManager;
        NSURL* support = [[fileManager URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject
            URLByAppendingPathComponent:@"Moonlight" isDirectory:YES];
        _stateURL = [support URLByAppendingPathComponent:@"catalogue.txt"];
        _storeURL = [support URLByAppendingPathComponent:@"store" isDirectory:YES];
        [fileManager createDirectoryAtURL:_storeURL withIntermediateDirectories:YES attributes:nil error:nil];

        NSError* error = nil;
        NSURL* temporary = [[NSFileProviderManager managerForDomain:domain] temporaryDirectoryURLWithError:&error];
        if (temporary != nil) {
            // A file left here was abandoned by a crash before the system took it
            _fetchURL = [temporary URLByAppendingPathComponent:@"fetch" isDirectory:YES];
            [fileManager removeItemAtURL:_fetchURL error:nil];
            [fileManager createDirectoryAtURL:_fetchURL withIntermediateDirectories:YES attributes:nil error:nil];
        }
        else {
            os_log_error(s_Log, "no temporary directory: %{public}@", error);
        }

        dispatch_sync(_queue, ^{
            [self load];
        });

        _listener = [NSXPCListener anonymousListener];
        _listener.delegate = self;
        [_listener resume];
        _serviceSource = [MLPublisherServiceSource new];
        _serviceSource.owner = self;
        os_log(s_Log, "extension started for domain %{public}@", domain.identifier);
    }
    return self;
}

// The system can replace an instance within the same process. The old one saves what it has,
// ends its requests and connections, and every callback still scheduled on it finds it
// invalidated and does nothing, so it never writes over its successor's catalogue.
- (void)invalidate
{
    [_listener invalidate];
    dispatch_sync(_queue, ^{
        [self saveNow];
        self->_invalidated = YES;
        while (!self->_fetches.empty()) {
            [self finishFetch:self->_fetches.begin()->second error:unreachableError()];
        }
        for (MLPublisherSession* session in self->_sessions.allObjects) {
            session.invalidated = YES;
            [session.connection invalidate];
        }
    });
}

#pragma mark Persistence (queue)

- (void)load
{
    NSData* data = [NSData dataWithContentsOfURL:_stateURL];
    if (data != nil && !_tree->parse(std::string(static_cast<const char*>(data.bytes), data.length))) {
        os_log_error(s_Log, "discarding an unreadable catalogue");
    }

    // A store file counts only if it is complete; anything else in the store is left over, and a
    // publication whose store directory is gone has no copies at all
    _tree->clearAllStored();
    NSFileManager* fileManager = NSFileManager.defaultManager;
    for (NSString* name in [fileManager contentsOfDirectoryAtPath:_storeURL.path error:nil]) {
        std::string publicationId = toStd(name);
        NSURL* directory = [_storeURL URLByAppendingPathComponent:name isDirectory:YES];
        const std::vector<FP::Entry>* entries = _tree->entriesOf(publicationId);
        if (entries == nullptr) {
            [fileManager removeItemAtURL:directory error:nil];
            continue;
        }
        for (NSString* fileName in [fileManager contentsOfDirectoryAtPath:directory.path error:nil]) {
            NSURL* file = [directory URLByAppendingPathComponent:fileName];
            NSInteger index = fileName.integerValue;
            struct stat st;
            bool complete = [fileName isEqualToString:[NSString stringWithFormat:@"%ld", (long)index]] && index >= 0 &&
                            static_cast<size_t>(index) < entries->size() && !(*entries)[index].dir &&
                            lstat(file.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode) &&
                            st.st_size == (*entries)[index].size;
            if (complete) {
                _tree->markStored(publicationId, index);
            }
            else {
                [fileManager removeItemAtURL:file error:nil];
            }
        }
    }

    // Deletions the previous instance had not finished putting back
    _tree->armUnarmedRestores(nowMs() + k_RestoreDelayMs);
    [self scheduleRestore];

    // Every publisher starts detached and has the usual time to come back
    int64_t now = nowSecs();
    std::string root = FP::k_RootId;
    std::string cursor;
    do {
        FP::Page page;
        _tree->children(root, cursor, &page);
        for (const FP::ItemInfo& info : page.items) {
            std::string publisherId = info.id.substr(2);
            _publishers[publisherId].detachedSince = now;
            [self scheduleRemovalCheck:publisherId];
        }
        cursor = page.nextCursor;
    } while (!cursor.empty());
}

- (BOOL)saveNow
{
    _saveScheduled = NO;
    if (_invalidated) {
        return NO;
    }
    std::string data = _tree->serialize();
    NSError* error = nil;
    if (![[NSData dataWithBytes:data.data() length:data.size()] writeToURL:_stateURL options:NSDataWritingAtomic error:&error]) {
        // What is in memory is still to be saved; tried again, less and less often, until it is
        os_log_error(s_Log, "saving the catalogue failed: %{public}@", error);
        int64_t delaySecs = std::min<int64_t>(int64_t(1) << std::min(_saveFailures, 5), 30);
        _saveFailures++;
        if (!_saveRetryScheduled) {
            _saveRetryScheduled = YES;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delaySecs * NSEC_PER_SEC), _queue, ^{
                self->_saveRetryScheduled = NO;
                [self saveNow];
            });
        }
        return NO;
    }
    _saveFailures = 0;
    return YES;
}

// Coalesces saves of state whose loss only costs a re-enumeration
- (void)saveSoon
{
    if (_saveScheduled) {
        return;
    }
    _saveScheduled = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), _queue, ^{
        if (self->_saveScheduled && !self->_invalidated) {
            [self saveNow];
        }
    });
}

- (void)signalWorkingSet
{
    if (_invalidated) {
        return;
    }
    [[NSFileProviderManager managerForDomain:_domain]
        signalEnumeratorForContainerItemIdentifier:NSFileProviderWorkingSetContainerItemIdentifier
                                 completionHandler:^(NSError* error) {
        if (error != nil) {
            os_log_error(s_Log, "signalling the working set failed: %{public}@", error);
        }
    }];
}

- (NSURL*)storeDirectoryFor:(const std::string&)publicationId
{
    return [_storeURL URLByAppendingPathComponent:toNS(publicationId) isDirectory:YES];
}

- (void)removedPublication:(const std::string&)publicationId
{
    [NSFileManager.defaultManager removeItemAtURL:[self storeDirectoryFor:publicationId] error:nil];
    for (auto it = _fetches.begin(); it != _fetches.end();) {
        std::shared_ptr<Fetch> fetch = (it++)->second;
        if (fetch->publicationId == publicationId) {
            [self finishFetch:fetch error:unreachableError()];
        }
    }
}

// Reports deleted items as changed when their restore is due (see ProviderTree::restoreDue),
// and comes back for the next one
- (void)restoreDeleted
{
    if (_invalidated) {
        return;
    }
    if (_tree->restoreDue(nowMs(), k_RestoreFollowUpMs)) {
        [self saveNow];
        [self signalWorkingSet];
    }
    [self scheduleRestore];
}

- (void)scheduleRestore
{
    int64_t due = _tree->nextRestoreDue();
    if (due == 0) {
        return;
    }
    int64_t delayMs = std::max<int64_t>(due - nowMs(), 10);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC), _queue, ^{
        [self restoreDeleted];
    });
}

#pragma mark Publishers (queue)

- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection
{
    __block BOOL invalidated;
    dispatch_sync(_queue, ^{
        invalidated = self->_invalidated;
    });
    if (invalidated) {
        return NO;
    }
    MLPublisherSession* session = [MLPublisherSession new];
    session.owner = self;
    session.connection = connection;
    connection.exportedInterface = MLProviderExtensionInterface();
    connection.exportedObject = session;
    connection.remoteObjectInterface = MLProviderPublisherInterface();

    __weak MLPublisherSession* weakSession = session;
    void (^ended)(void) = ^{
        MLPublisherSession* ending = weakSession;
        if (ending != nil) {
            dispatch_async(self.queue, ^{
                [self sessionEnded:ending];
            });
        }
    };
    connection.interruptionHandler = ended;
    connection.invalidationHandler = ended;
    dispatch_sync(_queue, ^{
        [self->_sessions addObject:session];
    });
    [connection resume];
    os_log(s_Log, "accepted a publisher connection from pid %d", connection.processIdentifier);
    return YES;
}

- (void)session:(MLPublisherSession*)session
          hello:(NSString*)publisherId
    displayName:(NSString*)displayName
          reply:(void (^)(NSArray<NSDictionary*>*, NSError*))reply
{
    std::string id = toStd(publisherId);
    if (_invalidated || id.empty() || id.find_first_of(":\t\n") != std::string::npos || session.invalidated ||
            (session.publisherId != nil && ![session.publisherId isEqualToString:publisherId])) {
        reply(nil, publisherError("invalid_publisher"));
        return;
    }

    PublisherState& state = _publishers[id];
    if (state.session != nil && state.session != session && !state.session.invalidated) {
        reply(nil, publisherError("publisher_attached_elsewhere"));
        return;
    }
    state.session = session;
    state.detachedSince = 0;
    session.publisherId = publisherId;

    if (!_tree->hasPublisher(id)) {
        _tree->addPublisher(id, toStd(displayName), nowSecs());
        [self saveNow];
        [self signalWorkingSet];
    }

    NSMutableArray<NSDictionary*>* publications = [NSMutableArray array];
    for (const std::string& publicationId : _tree->publicationsOf(id)) {
        [publications addObject:@{
            MLPubKeyId: toNS(publicationId),
            MLPubKeyTouched: @(_tree->isTouched(publicationId)),
            MLPubKeyStored: @(_tree->isFullyStored(publicationId)),
        }];
    }
    os_log(s_Log, "publisher %{public}@ attached with %lu publications", publisherId, (unsigned long)publications.count);
    reply(publications, nil);

    // Fetches that waited for this publisher go out now
    for (auto& fetch : _fetches) {
        if (fetch.second->publisherId == id && !fetch.second->sent) {
            [self sendFetch:fetch.second];
        }
    }
}

- (void)sessionEnded:(MLPublisherSession*)session
{
    if (session.invalidated || _invalidated) {
        session.invalidated = YES;
        return;
    }
    session.invalidated = YES;
    if (session.publisherId == nil) {
        return;
    }

    std::string id = toStd(session.publisherId);
    auto it = _publishers.find(id);
    if (it == _publishers.end() || it->second.session != session) {
        return;
    }
    it->second.session = nil;
    it->second.detachedSince = nowSecs();
    os_log(s_Log, "publisher %{public}@ detached", session.publisherId);

    // Requests it was serving end; new ones wait for it to come back
    for (auto fetchIt = _fetches.begin(); fetchIt != _fetches.end();) {
        std::shared_ptr<Fetch> fetch = (fetchIt++)->second;
        if (fetch->publisherId == id && fetch->sent) {
            [self finishFetch:fetch error:unreachableError()];
        }
    }

    // A stream that ended normally withdrew everything first; its folder goes with it
    if (_tree->publicationsOf(id).empty()) {
        _tree->removePublisher(id);
        _publishers.erase(it);
        [self saveNow];
        [self signalWorkingSet];
        return;
    }
    [self scheduleRemovalCheck:id];
}

- (void)scheduleRemovalCheck:(const std::string&)publisherId
{
    std::string id = publisherId;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (k_DetachedRemovalSecs + 1) * NSEC_PER_SEC), _queue, ^{
        if (self->_invalidated) {
            return;
        }
        auto it = self->_publishers.find(id);
        if (it == self->_publishers.end() || it->second.detachedSince == 0 ||
                nowSecs() - it->second.detachedSince < k_DetachedRemovalSecs) {
            return;
        }
        os_log(s_Log, "removing publisher %{public}s, gone for %llds", id.c_str(), (long long)k_DetachedRemovalSecs);
        for (const std::string& publicationId : self->_tree->publicationsOf(id)) {
            [self removedPublication:publicationId];
        }
        self->_tree->removePublisher(id);
        self->_publishers.erase(it);
        [self saveNow];
        [self signalWorkingSet];
    });
}

- (BOOL)session:(MLPublisherSession*)session owns:(const std::string&)publicationId
{
    return session.publisherId != nil && !session.invalidated &&
           _tree->publisherOf(publicationId) == toStd(session.publisherId);
}

- (void)session:(MLPublisherSession*)session publish:(NSDictionary*)publication reply:(void (^)(NSError*))reply
{
    if (_invalidated || session.publisherId == nil || session.invalidated) {
        reply(publisherError("not_attached"));
        return;
    }

    NSString* publicationId = publication[MLPubKeyId];
    NSString* folder = publication[MLPubKeyFolder];
    NSArray* paths = publication[MLPubKeyPaths];
    NSData* sizes = publication[MLPubKeySizes];
    NSData* mtimes = publication[MLPubKeyMtimes];
    NSData* dirs = publication[MLPubKeyDirs];
    if (![publicationId isKindOfClass:NSString.class] || ![folder isKindOfClass:NSString.class] ||
            ![paths isKindOfClass:NSArray.class] || ![sizes isKindOfClass:NSData.class] ||
            ![mtimes isKindOfClass:NSData.class] || ![dirs isKindOfClass:NSData.class]) {
        reply(publisherError("malformed"));
        return;
    }

    NSUInteger count = paths.count;
    if (count > FP::k_MaxEntriesPerPublication || sizes.length != count * sizeof(int64_t) ||
            mtimes.length != count * sizeof(int64_t) || dirs.length != count) {
        reply(publisherError("malformed"));
        return;
    }

    std::vector<FP::Entry> entries(count);
    const int64_t* sizeValues = static_cast<const int64_t*>(sizes.bytes);
    const int64_t* mtimeValues = static_cast<const int64_t*>(mtimes.bytes);
    const uint8_t* dirValues = static_cast<const uint8_t*>(dirs.bytes);
    for (NSUInteger i = 0; i < count; i++) {
        NSString* path = paths[i];
        if (![path isKindOfClass:NSString.class]) {
            reply(publisherError("malformed"));
            return;
        }
        entries[i].path = toStd(path);
        entries[i].size = sizeValues[i];
        entries[i].mtime = mtimeValues[i];
        entries[i].dir = dirValues[i] != 0;
    }

    bool existed = _tree->hasPublication(toStd(publicationId));
    std::string error = _tree->publish(toStd(session.publisherId), toStd(publicationId), toStd(folder), entries, nowSecs());
    if (!error.empty()) {
        os_log_error(s_Log, "refused publication %{public}@: %{public}s", publicationId, error.c_str());
        reply(publisherError(error));
        return;
    }
    // A publication the catalogue cannot keep across a restart is not offered at all
    if (![self saveNow]) {
        if (!existed) {
            _tree->withdraw(toStd(publicationId));
        }
        reply(publisherError("save_failed"));
        return;
    }
    [self signalWorkingSet];
    os_log(s_Log, "published %{public}@ with %lu entries", publicationId, (unsigned long)count);
    reply(nil);
}

- (void)session:(MLPublisherSession*)session retire:(NSString*)publicationId reply:(void (^)(BOOL))reply
{
    if (_invalidated) {
        reply(NO);
        return;
    }
    std::string id = toStd(publicationId);
    if (!_tree->hasPublication(id)) {
        reply(YES);
        return;
    }
    if (![self session:session owns:id]) {
        reply(NO);
        return;
    }

    bool outstanding = false;
    for (const auto& fetch : _fetches) {
        outstanding |= fetch.second->publicationId == id;
    }
    if (!_tree->retire(id, outstanding)) {
        reply(NO);
        return;
    }
    [self removedPublication:id];
    [self saveNow];
    [self signalWorkingSet];
    os_log(s_Log, "retired %{public}@", publicationId);
    reply(YES);
}

- (void)session:(MLPublisherSession*)session withdraw:(NSString*)publicationId
{
    if (_invalidated) {
        return;
    }
    std::string id = toStd(publicationId);
    if (![self session:session owns:id]) {
        return;
    }
    _tree->withdraw(id);
    [self removedPublication:id];
    [self saveNow];
    [self signalWorkingSet];
    os_log(s_Log, "withdrew %{public}@", publicationId);
}

// Something other than the system looked inside a publication; it is never retired after this
- (void)touch:(const std::string&)publicationId
{
    if (_invalidated || !_tree->touch(publicationId)) {
        return;
    }
    [self saveNow];
    os_log(s_Log, "publication %{public}s touched", publicationId.c_str());
    id<MLProviderPublisher> publisher = [self publisherProxyFor:_tree->publisherOf(publicationId)];
    [publisher touched:toNS(publicationId)];
}

- (id<MLProviderPublisher>)publisherProxyFor:(const std::string&)publisherId
{
    auto it = _publishers.find(publisherId);
    if (it == _publishers.end() || it->second.session == nil || it->second.session.invalidated) {
        return nil;
    }
    return [it->second.session.connection remoteObjectProxyWithErrorHandler:^(NSError* error) {
        os_log_error(s_Log, "publisher call failed: %{public}@", error);
    }];
}

#pragma mark Fetching (queue)

- (void)finishFetch:(std::shared_ptr<Fetch>)fetch error:(NSError*)error
{
    // fetch is a copy: the caller may have passed the map's own entry, erased here
    if (_fetches.erase(fetch->requestId) == 0) {
        return;
    }
    [fetch->handle closeFile];
    if (error != nil) {
        [NSFileManager.defaultManager removeItemAtURL:fetch->url error:nil];
        fetch->completion(nil, nil, error);
    }
    else {
        fetch->completion(fetch->url, fetch->item, nil);
    }
}

- (void)sendFetch:(const std::shared_ptr<Fetch>&)fetch
{
    id<MLProviderPublisher> publisher = nil;
    auto it = _publishers.find(fetch->publisherId);
    MLPublisherSession* session = it != _publishers.end() ? it->second.session : nil;
    if (session == nil || session.invalidated) {
        return;
    }

    int64_t requestId = fetch->requestId;
    publisher = [session.connection remoteObjectProxyWithErrorHandler:^(NSError* error) {
        os_log_error(s_Log, "request %lld did not reach the publisher: %{public}@", (long long)requestId, error);
        dispatch_async(self.queue, ^{
            auto found = self->_fetches.find(requestId);
            if (found != self->_fetches.end()) {
                [self finishFetch:found->second error:unreachableError()];
            }
        });
    }];
    if (publisher == nil) {
        // The connection is already gone; the fetch waits for the publisher like any other
        return;
    }
    fetch->sent = true;
    [publisher writeContents:requestId
                 publication:toNS(fetch->publicationId)
                       entry:fetch->entryIndex
                      handle:fetch->handle
                       reply:^(NSError* error) {
        dispatch_async(self.queue, ^{
            [self contentsWritten:requestId error:error];
        });
    }];
}

- (void)writeProgress:(int64_t)requestId bytes:(int64_t)bytes
{
    auto it = _fetches.find(requestId);
    if (it != _fetches.end()) {
        it->second->progress.completedUnitCount = bytes;
    }
}

- (void)contentsWritten:(int64_t)requestId error:(NSError*)error
{
    auto it = _fetches.find(requestId);
    if (it == _fetches.end()) {
        return;
    }
    std::shared_ptr<Fetch> fetch = it->second;
    if (error != nil) {
        os_log_error(s_Log, "publisher failed request %lld: %{public}@", (long long)requestId, error);
        BOOL noSpace = [error.domain isEqualToString:NSCocoaErrorDomain] && error.code == NSFileWriteOutOfSpaceError;
        [self finishFetch:fetch
                    error:noSpace ? [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorInsufficientQuota userInfo:nil]
                                  : [error.domain isEqualToString:NSFileProviderErrorDomain] ? error
                                  : [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil]];
        return;
    }

    // The data must be on disk before a copy of it can stand in for the host
    struct stat st;
    const std::vector<FP::Entry>* entries = _tree->entriesOf(fetch->publicationId);
    if (entries == nullptr || fsync(fetch->handle.fileDescriptor) != 0 || lstat(fetch->url.fileSystemRepresentation, &st) != 0 ||
            st.st_size != (*entries)[fetch->entryIndex].size) {
        [self finishFetch:fetch error:[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil]];
        return;
    }

    [self storeFetch:fetch];
    [self finishFetch:fetch error:nil];
}

// Keeps a private clone of a fetched file, so the publication no longer needs the host for it.
// The clone is complete under its final name before the fetch completes.
- (void)storeFetch:(const std::shared_ptr<Fetch>&)fetch
{
    NSURL* directory = [self storeDirectoryFor:fetch->publicationId];
    [NSFileManager.defaultManager createDirectoryAtURL:directory withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* name = [NSString stringWithFormat:@"%lld", (long long)fetch->entryIndex];
    NSURL* partial = [directory URLByAppendingPathComponent:[name stringByAppendingString:@".partial"]];
    NSURL* final = [directory URLByAppendingPathComponent:name];

    unlink(partial.fileSystemRepresentation);
    if (clonefile(fetch->url.fileSystemRepresentation, partial.fileSystemRepresentation, 0) != 0) {
        os_log_error(s_Log, "cannot keep a copy of %{public}s:%lld: %{public}s", fetch->publicationId.c_str(),
                     (long long)fetch->entryIndex, strerror(errno));
        return;
    }
    int cloneFd = open(partial.fileSystemRepresentation, O_RDONLY);
    bool synced = cloneFd >= 0 && fsync(cloneFd) == 0;
    if (cloneFd >= 0) {
        close(cloneFd);
    }
    int directoryFd = open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
    bool stored = synced && rename(partial.fileSystemRepresentation, final.fileSystemRepresentation) == 0 &&
                  directoryFd >= 0 && fsync(directoryFd) == 0;
    if (directoryFd >= 0) {
        close(directoryFd);
    }
    if (!stored) {
        unlink(partial.fileSystemRepresentation);
        return;
    }

    if (_tree->markStored(fetch->publicationId, fetch->entryIndex)) {
        os_log(s_Log, "publication %{public}s fully stored", fetch->publicationId.c_str());
        id<MLProviderPublisher> publisher = [self publisherProxyFor:fetch->publisherId];
        [publisher stored:toNS(fetch->publicationId)];
    }
}

- (std::shared_ptr<Fetch>)fetchFor:(int64_t)requestId
{
    auto it = _fetches.find(requestId);
    return it != _fetches.end() ? it->second : nullptr;
}

#pragma mark Enumeration (any thread)

- (BOOL)isInvalidated
{
    __block BOOL invalidated;
    dispatch_sync(_queue, ^{
        invalidated = self->_invalidated;
    });
    return invalidated;
}

- (std::vector<FP::ItemInfo>)itemsFor:(const std::string&)containerId cursor:(std::string*)cursor
{
    __block std::vector<FP::ItemInfo> items;
    __block std::string next;
    std::string from = *cursor;
    dispatch_sync(_queue, ^{
        FP::Page page;
        if (self->_tree->children(containerId, from, &page)) {
            items = page.items;
            next = page.nextCursor;
        }
    });
    *cursor = next;
    return items;
}

- (std::vector<FP::ItemInfo>)workingSetFrom:(std::string*)cursor
{
    __block FP::Page page;
    std::string from = *cursor;
    dispatch_sync(_queue, ^{
        self->_tree->workingSet(from, &page);
    });
    *cursor = page.nextCursor;
    return page.items;
}

- (FP::Changes)changesSince:(const std::string&)anchor
{
    __block FP::Changes changes;
    dispatch_sync(_queue, ^{
        changes = self->_tree->changesSince(anchor);
    });
    return changes;
}

- (std::string)currentAnchor
{
    __block std::string anchor;
    dispatch_sync(_queue, ^{
        anchor = self->_tree->currentAnchor();
    });
    return anchor;
}

#pragma mark NSFileProviderServicing

- (NSProgress*)supportedServiceSourcesForItemIdentifier:(NSFileProviderItemIdentifier)itemIdentifier
                                      completionHandler:(void (^)(NSArray<id<NSFileProviderServiceSource>>*, NSError*))completionHandler
{
    completionHandler(@[ _serviceSource ], nil);
    return [NSProgress progressWithTotalUnitCount:1];
}

#pragma mark NSFileProviderReplicatedExtension

- (NSProgress*)itemForIdentifier:(NSFileProviderItemIdentifier)identifier
                         request:(NSFileProviderRequest*)request
               completionHandler:(void (^)(NSFileProviderItem, NSError*))completionHandler
{
    __block std::optional<FP::ItemInfo> info;
    __block BOOL invalidated;
    std::string id = treeId(identifier);
    dispatch_sync(_queue, ^{
        invalidated = self->_invalidated;
        info = self->_tree->item(id);
    });
    if (invalidated) {
        completionHandler(nil, unreachableError());
    }
    else if (info) {
        completionHandler([[MLItem alloc] initWithInfo:*info], nil);
    }
    else {
        completionHandler(nil, [NSError fileProviderErrorForNonExistentItemWithIdentifier:identifier]);
    }
    return [NSProgress progressWithTotalUnitCount:1];
}

- (NSProgress*)fetchContentsForItemWithIdentifier:(NSFileProviderItemIdentifier)itemIdentifier
                                          version:(NSFileProviderItemVersion*)requestedVersion
                                          request:(NSFileProviderRequest*)request
                                completionHandler:(void (^)(NSURL*, NSFileProviderItem, NSError*))completionHandler
{
    NSProgress* progress = [NSProgress progressWithTotalUnitCount:1];
    std::string id = treeId(itemIdentifier);
    dispatch_async(_queue, ^{
        std::optional<FP::ItemInfo> info = self->_tree->item(id);
        if (self->_invalidated) {
            completionHandler(nil, nil, unreachableError());
            return;
        }
        if (!info || info->kind != FP::Kind::Entry || info->dir) {
            completionHandler(nil, nil, [NSError fileProviderErrorForNonExistentItemWithIdentifier:itemIdentifier]);
            return;
        }
        if (self->_fetchURL == nil) {
            completionHandler(nil, nil, unreachableError());
            return;
        }
        [self touch:info->publicationId];

        auto fetch = std::make_shared<Fetch>();
        fetch->requestId = self->_nextRequestId++;
        fetch->publicationId = info->publicationId;
        fetch->entryIndex = info->entryIndex;
        fetch->publisherId = self->_tree->publisherOf(info->publicationId);
        fetch->url = [self->_fetchURL URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
        fetch->item = [[MLItem alloc] initWithInfo:*info];
        fetch->progress = progress;
        fetch->completion = completionHandler;
        progress.totalUnitCount = MAX(info->size, 1);

        // A stored file is served from its private copy, without the host and without taking
        // one of the outstanding-request slots
        if (self->_tree->isStored(info->publicationId, info->entryIndex)) {
            NSURL* stored = [[self storeDirectoryFor:info->publicationId]
                URLByAppendingPathComponent:[NSString stringWithFormat:@"%lld", (long long)info->entryIndex]];
            if (clonefile(stored.fileSystemRepresentation, fetch->url.fileSystemRepresentation, 0) == 0) {
                progress.completedUnitCount = progress.totalUnitCount;
                completionHandler(fetch->url, fetch->item, nil);
                return;
            }
            int error = errno;
            os_log_error(s_Log, "stored copy of %{public}s unusable: %{public}s", id.c_str(), strerror(error));
            if (error != ENOENT) {
                // The copy is still good (the clone failed for want of space, say); a retry can use it
                completionHandler(nil, nil, error == ENOSPC
                    ? [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorInsufficientQuota userInfo:nil]
                    : [NSError errorWithDomain:NSPOSIXErrorDomain code:error userInfo:nil]);
                return;
            }
            self->_tree->clearStored(info->publicationId, info->entryIndex);
        }

        if (self->_fetches.size() >= k_MaxOutstandingFetches) {
            completionHandler(nil, nil, unreachableError());
            return;
        }

        int fd = open(fetch->url.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            completionHandler(nil, nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil]);
            return;
        }
        fetch->handle = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
        self->_fetches[fetch->requestId] = fetch;

        int64_t requestId = fetch->requestId;
        progress.cancellationHandler = ^{
            dispatch_async(self.queue, ^{
                std::shared_ptr<Fetch> cancelled = [self fetchFor:requestId];
                if (cancelled == nullptr) {
                    return;
                }
                if (cancelled->sent) {
                    [[self publisherProxyFor:cancelled->publisherId] cancelContents:requestId];
                }
                [self finishFetch:cancelled error:[NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil]];
            });
        };

        // A detached publisher has a few seconds to come back before the fetch fails
        [self sendFetch:fetch];
        if (!fetch->sent) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, k_DetachedFetchWaitSecs * NSEC_PER_SEC), self.queue, ^{
                std::shared_ptr<Fetch> waiting = [self fetchFor:requestId];
                if (waiting != nullptr && !waiting->sent) {
                    [self finishFetch:waiting error:unreachableError()];
                }
            });
        }
    });
    return progress;
}

- (id<NSFileProviderEnumerator>)enumeratorForContainerItemIdentifier:(NSFileProviderItemIdentifier)containerItemIdentifier
                                                             request:(NSFileProviderRequest*)request
                                                               error:(NSError**)error
{
    if ([containerItemIdentifier isEqualToString:NSFileProviderWorkingSetContainerItemIdentifier]) {
        return [[MLWorkingSetEnumerator alloc] initWithOwner:self];
    }
    if ([containerItemIdentifier isEqualToString:NSFileProviderTrashContainerItemIdentifier]) {
        return [MLEmptyEnumerator new];
    }

    std::string id = treeId(containerItemIdentifier);
    __block bool known = false;
    __block BOOL invalidated;
    BOOL systemRequest = request.isSystemRequest;
    dispatch_sync(_queue, ^{
        invalidated = self->_invalidated;
        if (invalidated) {
            return;
        }
        std::optional<FP::ItemInfo> info = self->_tree->item(id);
        known = info && info->dir;
        if (known && info->kind == FP::Kind::Entry) {
            // Listing a copied folder puts its children in the working set, and a listing the
            // system did not start itself (a Finder copy walks folders before it reads files)
            // means someone is using the publication
            self->_tree->noteEnumerated(id);
            [self saveSoon];
            if (!systemRequest) {
                [self touch:info->publicationId];
            }
        }
    });
    if (invalidated) {
        if (error != nullptr) {
            *error = unreachableError();
        }
        return nil;
    }
    if (!known) {
        if (error != nullptr) {
            *error = [NSError fileProviderErrorForNonExistentItemWithIdentifier:containerItemIdentifier];
        }
        return nil;
    }
    return [[MLContainerEnumerator alloc] initWithOwner:self container:id];
}

// The domain is read-only in effect: every change made to it, in Finder or directly on disk,
// arrives here and is answered so the replica returns to what was published.

- (NSProgress*)createItemBasedOnTemplate:(NSFileProviderItem)itemTemplate
                                  fields:(NSFileProviderItemFields)fields
                                contents:(NSURL*)url
                                 options:(NSFileProviderCreateItemOptions)options
                                 request:(NSFileProviderRequest*)request
                       completionHandler:(void (^)(NSFileProviderItem, NSFileProviderItemFields, BOOL, NSError*))completionHandler
{
    // The user's new file stays on disk, unsynced, rather than being deleted
    completionHandler(nil, 0, NO, [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorExcludedFromSync userInfo:nil]);
    return [NSProgress progressWithTotalUnitCount:1];
}

- (NSProgress*)modifyItem:(NSFileProviderItem)item
              baseVersion:(NSFileProviderItemVersion*)version
            changedFields:(NSFileProviderItemFields)changedFields
                 contents:(NSURL*)newContents
                  options:(NSFileProviderModifyItemOptions)options
                  request:(NSFileProviderRequest*)request
        completionHandler:(void (^)(NSFileProviderItem, NSFileProviderItemFields, BOOL, NSError*))completionHandler
{
    __block std::optional<FP::ItemInfo> info;
    __block BOOL invalidated;
    std::string id = treeId(item.itemIdentifier);
    dispatch_sync(_queue, ^{
        invalidated = self->_invalidated;
        info = self->_tree->item(id);
    });
    if (invalidated) {
        completionHandler(nil, 0, NO, unreachableError());
    }
    else if (!info) {
        // Not a published item (a file the user put here, or a folder that outlived its
        // publication): it stays on disk, unsynced, rather than being deleted
        completionHandler(nil, 0, NO, [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorExcludedFromSync userInfo:nil]);
    }
    else {
        // The published item wins; changed contents are fetched again
        completionHandler([[MLItem alloc] initWithInfo:*info], 0, (changedFields & NSFileProviderItemContents) != 0, nil);
    }
    return [NSProgress progressWithTotalUnitCount:1];
}

- (NSProgress*)deleteItemWithIdentifier:(NSFileProviderItemIdentifier)identifier
                            baseVersion:(NSFileProviderItemVersion*)version
                                options:(NSFileProviderDeleteItemOptions)options
                                request:(NSFileProviderRequest*)request
                      completionHandler:(void (^)(NSError*))completionHandler
{
    // A published item comes back. Rejecting the deletion only makes the system retry it, so
    // the deletion is accepted and the item then reported changed under a new version, which the
    // system takes as an item it does not have and puts back on disk (a folder comes back
    // dataless and is listed again on access). The restore is armed only once the answer has
    // returned; see ProviderTree::markRestorePending.
    __block bool known = false;
    std::string id = treeId(identifier);
    dispatch_sync(_queue, ^{
        known = !self->_invalidated && self->_tree->markRestorePending(id);
        if (known && ![self saveNow]) {
            // Restored all the same while this instance runs; only a restart would lose it
            os_log_error(s_Log, "the pending restore of %{public}s is not saved", id.c_str());
        }
    });
    completionHandler(nil);
    if (known) {
        os_log(s_Log, "putting back deleted item %{public}s", id.c_str());
        dispatch_async(_queue, ^{
            self->_tree->armRestore(id, nowMs() + k_RestoreDelayMs);
            [self saveNow];
            [self scheduleRestore];
        });
    }
    return [NSProgress progressWithTotalUnitCount:1];
}

@end
