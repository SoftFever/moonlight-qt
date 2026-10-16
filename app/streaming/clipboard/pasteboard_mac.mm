#include "pasteboard.h"
#include "protocol.h"

#import <AppKit/AppKit.h>

// Images larger than this are not converted, whatever the byte limits allow
static const NSInteger k_MaxImageDimension = 16384;
static const qint64 k_MaxDecodedImageBytes = 256LL * 1024 * 1024;

static NSString* const k_ConcealedType = @"org.nspasteboard.ConcealedType";
static NSString* const k_TransientType = @"org.nspasteboard.TransientType";

static QByteArray toLf(NSString* string)
{
    QByteArray utf8 = QByteArray([string UTF8String]);
    utf8.replace("\r\n", "\n");
    utf8.replace('\r', '\n');
    return utf8;
}

static NSData* toData(const QByteArray& bytes)
{
    return [NSData dataWithBytes:bytes.constData() length:bytes.size()];
}

static NSString* toString(const QByteArray& utf8)
{
    // This file is built without ARC
    NSString* string = [[[NSString alloc] initWithBytes:utf8.constData() length:utf8.size() encoding:NSUTF8StringEncoding] autorelease];
    return string != nil ? string : @"";
}

static bool imageWithinLimits(NSBitmapImageRep* rep)
{
    return rep != nil &&
           rep.pixelsWide <= k_MaxImageDimension && rep.pixelsHigh <= k_MaxImageDimension &&
           static_cast<qint64>(rep.pixelsWide) * rep.pixelsHigh * 4 <= k_MaxDecodedImageBytes;
}

qint64 Pasteboard::changeCount()
{
    @autoreleasepool {
        return [NSPasteboard generalPasteboard].changeCount;
    }
}

Pasteboard::Snapshot Pasteboard::inspect()
{
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        Snapshot snapshot;
        snapshot.changeCount = pb.changeCount;

        NSArray<NSPasteboardType>* types = pb.types;
        if ([types containsObject:k_ConcealedType] || [types containsObject:k_TransientType]) {
            snapshot.sensitive = true;
            return snapshot;
        }

        if ([types containsObject:NSPasteboardTypeFileURL]) {
            snapshot.formats.append(Clipboard::Mime::Files);
            return snapshot;
        }

        if ([types containsObject:NSPasteboardTypeString]) {
            snapshot.formats.append(Clipboard::Mime::Text);
        }
        if ([types containsObject:NSPasteboardTypeHTML]) {
            snapshot.formats.append(Clipboard::Mime::Html);
        }
        if ([types containsObject:NSPasteboardTypeRTF]) {
            snapshot.formats.append(Clipboard::Mime::Rtf);
        }
        if ([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF]) {
            snapshot.formats.append(Clipboard::Mime::Png);
        }
        return snapshot;
    }
}

bool Pasteboard::read(const QString& mime, qint64 maxBytes, QByteArray* data)
{
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];

        if (mime == Clipboard::Mime::Text || mime == Clipboard::Mime::Html) {
            NSString* string = [pb stringForType:mime == Clipboard::Mime::Text ? NSPasteboardTypeString : NSPasteboardTypeHTML];
            if (string == nil) {
                return false;
            }
            *data = toLf(string);
        }
        else if (mime == Clipboard::Mime::Rtf) {
            NSData* rtf = [pb dataForType:NSPasteboardTypeRTF];
            if (rtf == nil) {
                return false;
            }
            *data = QByteArray(static_cast<const char*>(rtf.bytes), rtf.length);
        }
        else if (mime == Clipboard::Mime::Png) {
            NSData* png = [pb dataForType:NSPasteboardTypePNG];
            if (png == nil) {
                NSData* tiff = [pb dataForType:NSPasteboardTypeTIFF];
                NSBitmapImageRep* rep = tiff != nil ? [NSBitmapImageRep imageRepWithData:tiff] : nil;
                if (!imageWithinLimits(rep)) {
                    return false;
                }
                png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            }
            if (png == nil) {
                return false;
            }
            *data = QByteArray(static_cast<const char*>(png.bytes), png.length);
        }
        else {
            return false;
        }

        return maxBytes <= 0 || data->size() <= maxBytes;
    }
}

QStringList Pasteboard::filePaths()
{
    @autoreleasepool {
        NSArray<NSURL*>* urls = [[NSPasteboard generalPasteboard] readObjectsForClasses:@[ [NSURL class] ]
                                                                                options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
        QStringList paths;
        for (NSURL* url in urls) {
            if (url.isFileURL && url.path != nil) {
                paths.append(QString::fromNSString(url.path));
            }
        }
        return paths;
    }
}

qint64 Pasteboard::write(const QHash<QString, QByteArray>& formats)
{
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];

        for (auto it = formats.cbegin(); it != formats.cend(); ++it) {
            if (it.key() == Clipboard::Mime::Text) {
                [pb setString:toString(it.value()) forType:NSPasteboardTypeString];
            }
            else if (it.key() == Clipboard::Mime::Html) {
                [pb setString:toString(it.value()) forType:NSPasteboardTypeHTML];
            }
            else if (it.key() == Clipboard::Mime::Rtf) {
                [pb setData:toData(it.value()) forType:NSPasteboardTypeRTF];
            }
            else if (it.key() == Clipboard::Mime::Png) {
                NSData* png = toData(it.value());
                [pb setData:png forType:NSPasteboardTypePNG];

                // Many Mac apps only read TIFF
                NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:png];
                if (imageWithinLimits(rep)) {
                    NSData* tiff = rep.TIFFRepresentation;
                    if (tiff != nil) {
                        [pb setData:tiff forType:NSPasteboardTypeTIFF];
                    }
                }
            }
        }

        return pb.changeCount;
    }
}

qint64 Pasteboard::writeFiles(const QStringList& paths)
{
    @autoreleasepool {
        NSMutableArray<NSURL*>* urls = [NSMutableArray array];
        for (const QString& path : paths) {
            [urls addObject:[NSURL fileURLWithPath:path.toNSString()]];
        }

        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb writeObjects:urls];
        return pb.changeCount;
    }
}

bool Pasteboard::readsDenied()
{
    @autoreleasepool {
        if (@available(macOS 15.4, *)) {
            return [NSPasteboard generalPasteboard].accessBehavior == NSPasteboardAccessBehaviorAlwaysDeny;
        }
        return false;
    }
}

void Pasteboard::revealInFinder(const QStringList& paths)
{
    @autoreleasepool {
        NSMutableArray<NSURL*>* urls = [NSMutableArray array];
        for (const QString& path : paths) {
            [urls addObject:[NSURL fileURLWithPath:path.toNSString()]];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:urls];
        });
    }
}

void* Pasteboard::beginTransferActivity()
{
    @autoreleasepool {
        id<NSObject> activity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                                               reason:@"Clipboard file transfer"];
        return (void*)[activity retain];
    }
}

void Pasteboard::endTransferActivity(void* activity)
{
    if (activity != nullptr) {
        @autoreleasepool {
            id<NSObject> object = (id<NSObject>)activity;
            [[NSProcessInfo processInfo] endActivity:object];
            [object release];
        }
    }
}
