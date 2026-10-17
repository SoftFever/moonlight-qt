#pragma once

// The XPC contract between a stream process (the publisher) and the File Provider extension
// that shows host files in Finder. Shared by app/streaming/clipboard/fileprovider_mac.mm and
// fileprovider/extension.mm; both sides are built from this tree, so there is no versioning.

#import <Foundation/Foundation.h>

#define MLProviderDomainIdentifier @"moonlight"
#define MLProviderDomainDisplayName @"Moonlight Host Files"
#define MLProviderServiceName @"com.moonlight-stream.Moonlight.FileProvider.publisher"

// Keys of a publication dictionary (publish) and of the per-publication state in hello's reply
#define MLPubKeyId @"id"               // NSString, 32 lowercase hex characters
#define MLPubKeyFolder @"folder"       // NSString, the preferred publication folder name
#define MLPubKeyPaths @"paths"         // NSArray<NSString>, mapped relative paths, parents first
#define MLPubKeySizes @"sizes"         // NSData, one int64_t per entry
#define MLPubKeyMtimes @"mtimes"       // NSData, one int64_t (seconds) per entry
#define MLPubKeyDirs @"dirs"           // NSData, one uint8_t per entry
#define MLPubKeyTouched @"touched"     // NSNumber (BOOL)
#define MLPubKeyStored @"stored"       // NSNumber (BOOL)

// Called by a stream process on the extension. Every method with a reply is answered exactly once.
@protocol MLProviderExtension

// Registers (or re-attaches) a publisher on this connection and returns the publications the
// extension holds for it, each as {id, touched, stored}. Fails when the publisher is attached
// to another live connection.
- (void)helloWithPublisher:(NSString*)publisherId
               displayName:(NSString*)displayName
                     reply:(void (^)(NSArray<NSDictionary*>* publications, NSError* error))reply;

// Adds a publication; idempotent for an id the extension already holds with the same entries
- (void)publish:(NSDictionary*)publication reply:(void (^)(NSError* error))reply;

// Removes a publication only if, on the extension's queue, it is untouched and has nothing
// outstanding
- (void)retire:(NSString*)publicationId reply:(void (^)(BOOL accepted))reply;

// Removes a publication unconditionally (stream end)
- (void)withdraw:(NSString*)publicationId reply:(void (^)(void))reply;

// Bytes written so far for a writeContents request
- (void)writeProgress:(int64_t)requestId bytes:(int64_t)bytes;

@end

// Called by the extension on the stream process that published the items
@protocol MLProviderPublisher

// Writes the whole entry to the handle and replies once it is written or has failed. The
// request id is unique on this connection.
- (void)writeContents:(int64_t)requestId
          publication:(NSString*)publicationId
                entry:(int64_t)entryIndex
               handle:(NSFileHandle*)handle
                reply:(void (^)(NSError* error))reply;

- (void)cancelContents:(int64_t)requestId;

// Something other than the system looked inside the publication
- (void)touched:(NSString*)publicationId;

// Every file entry of the publication has a persisted backing copy
- (void)stored:(NSString*)publicationId;

@end

static inline NSXPCInterface* MLProviderExtensionInterface()
{
    NSXPCInterface* interface = [NSXPCInterface interfaceWithProtocol:@protocol(MLProviderExtension)];
    NSSet* replyClasses = [NSSet setWithObjects:[NSArray class], [NSDictionary class], [NSString class], [NSNumber class], nil];
    [interface setClasses:replyClasses
              forSelector:@selector(helloWithPublisher:displayName:reply:)
            argumentIndex:0
                  ofReply:YES];
    NSSet* publicationClasses = [NSSet setWithObjects:[NSArray class], [NSDictionary class], [NSString class], [NSNumber class], [NSData class], nil];
    [interface setClasses:publicationClasses
              forSelector:@selector(publish:reply:)
            argumentIndex:0
                  ofReply:NO];
    return interface;
}

static inline NSXPCInterface* MLProviderPublisherInterface()
{
    return [NSXPCInterface interfaceWithProtocol:@protocol(MLProviderPublisher)];
}
