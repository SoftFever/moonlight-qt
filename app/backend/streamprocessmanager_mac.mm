#include "streamprocessmanager.h"

#import <AppKit/AppKit.h>

void StreamProcessManager::startProcess(const QString& uuid, const QString& name, const QStringList& arguments)
{
    NSURL* bundleURL = NSBundle.mainBundle.bundleURL;

    if (@available(macOS 10.15, *)) {
        if ([bundleURL.pathExtension isEqualToString:@"app"]) {
            NSMutableArray<NSString*>* launchArguments = [NSMutableArray arrayWithCapacity:arguments.size()];
            for (const QString& argument : arguments) {
                [launchArguments addObject:argument.toNSString()];
            }

            // Launch Services starts a separate instance of this app, as `open -n` would,
            // and brings its window to the front
            NSWorkspaceOpenConfiguration* configuration = [NSWorkspaceOpenConfiguration configuration];
            configuration.createsNewApplicationInstance = YES;
            configuration.activates = YES;
            configuration.addsToRecentItems = NO;
            configuration.arguments = launchArguments;

            QString hostUuid = uuid;
            QString hostName = name;
            [NSWorkspace.sharedWorkspace openApplicationAtURL:bundleURL
                                                configuration:configuration
                                            completionHandler:^(NSRunningApplication*, NSError* error) {
                if (error != nil) {
                    // This runs on an arbitrary queue
                    QMetaObject::invokeMethod(StreamProcessManager::get(), "handleLaunchFailure", Qt::QueuedConnection,
                                              Q_ARG(QString, hostUuid),
                                              Q_ARG(QString, hostName),
                                              Q_ARG(QString, QString::fromNSString(error.localizedDescription)));
                }
            }];
            return;
        }
    }

    // Not running from an app bundle
    if (!startDetached(arguments)) {
        handleLaunchFailure(uuid, name, tr("The stream process could not be started."));
    }
}

bool StreamProcessManager::activateProcess(qint64 pid)
{
    NSRunningApplication* application = [NSRunningApplication runningApplicationWithProcessIdentifier:static_cast<pid_t>(pid)];
    return application != nil && [application activateWithOptions:NSApplicationActivateAllWindows];
}
