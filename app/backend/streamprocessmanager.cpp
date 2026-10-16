#include "streamprocessmanager.h"
#include "streamregistry.h"
#include "computermanager.h"
#include "cli/commandlineparser.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QProcess>
#include <QtDebug>

// How long a stream process this one started counts as open before it has registered
#define PENDING_LAUNCH_TIMEOUT_MS 10000

StreamProcessManager* StreamProcessManager::get()
{
    static StreamProcessManager* s_Instance = new StreamProcessManager();
    return s_Instance;
}

bool StreamProcessManager::showOpenStream(const QString& uuid, const QString& name, const std::optional<QString>& requestedApp)
{
    StreamRegistry::OpenStream stream;
    StreamRegistry::Lookup lookup = StreamRegistry::findOpenStream(uuid, &stream);
    if (lookup == StreamRegistry::Lookup::None) {
        // A stream started from the command line by host name is registered
        // under that name until it has found the host
        lookup = StreamRegistry::findOpenStream(name, &stream);
    }

    switch (lookup) {
    case StreamRegistry::Lookup::Found:
        m_PendingLaunches.remove(uuid);
        if (requestedApp && stream.appName != *requestedApp) {
            emit streamAlreadyOpen(name, stream.appName);
        }
        else if (!activateProcess(stream.pid)) {
            emit streamAlreadyOpen(name, stream.appName);
        }
        return true;

    case StreamRegistry::Lookup::Unresponsive:
        // Starting another stream would take the host from a stream that is still running
        emit streamAlreadyOpen(name, QString());
        return true;

    case StreamRegistry::Lookup::None:
        break;
    }

    auto pending = m_PendingLaunches.find(uuid);
    if (pending != m_PendingLaunches.end()) {
        if (pending->started.elapsed() < PENDING_LAUNCH_TIMEOUT_MS) {
            if (requestedApp && pending->appName != *requestedApp) {
                emit streamAlreadyOpen(name, pending->appName);
            }
            return true;
        }

        m_PendingLaunches.erase(pending);
    }

    return false;
}

void StreamProcessManager::launch(ComputerManager* computerManager, const QString& uuid, const QString& name, const QString& appName)
{
    // The new process reads hosts from QSettings, so it must see everything we know about
    // this host (pairing, addresses, and the app list the user picked from)
    if (!computerManager->waitForHostsSaved()) {
        emit launchFailed(name, tr("Moonlight could not finish saving host information."));
        return;
    }

    StreamingPreferences preferences(uuid);
    QStringList arguments = QStringList { "stream" } +
                            StreamCommandLineParser().toArguments(preferences) +
                            QStringList { "--", uuid, appName };
    qInfo() << "Starting stream process:" << arguments;

    PendingLaunch pending;
    pending.started.start();
    pending.appName = appName;
    m_PendingLaunches.insert(uuid, pending);

    startProcess(uuid, name, arguments);
}

void StreamProcessManager::streamApp(ComputerManager* computerManager, const QString& uuid, const QString& name,
                                     const QString& appName, bool appNameIsUnique)
{
    if (!appNameIsUnique) {
        refuseLaunch(name, tr("Another app on %1 is also named \"%2\", so it cannot be opened in its own window.").arg(name, appName));
    }
    else if (!showOpenStream(uuid, name, appName)) {
        launch(computerManager, uuid, name, appName);
    }
}

void StreamProcessManager::refuseLaunch(const QString& computerName, const QString& reason)
{
    emit launchFailed(computerName, reason);
}

bool StreamProcessManager::startDetached(const QStringList& arguments)
{
    return QProcess::startDetached(QCoreApplication::applicationFilePath(), arguments);
}

void StreamProcessManager::handleLaunchFailure(const QString& uuid, const QString& name, const QString& error)
{
    qWarning() << "Unable to start stream process for" << name << ":" << error;
    m_PendingLaunches.remove(uuid);
    emit launchFailed(name, error);
}

#ifndef Q_OS_DARWIN

void StreamProcessManager::startProcess(const QString& uuid, const QString& name, const QStringList& arguments)
{
    if (!startDetached(arguments)) {
        handleLaunchFailure(uuid, name, tr("The stream process could not be started."));
    }
}

bool StreamProcessManager::activateProcess(qint64)
{
    // Only macOS lets us bring another process's window forward reliably
    return false;
}

#endif
