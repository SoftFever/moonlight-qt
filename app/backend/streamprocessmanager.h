#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <optional>

class ComputerManager;

// Runs each stream in its own Moonlight process, so the computer list stays open while
// streams to several hosts run side by side. There is one stream per host. Streams register
// themselves (see StreamRegistry), so an open stream is found even when another Moonlight
// process started it. Callers pass copies of host data and must not hold NvComputer::lock,
// because these calls block briefly.
class StreamProcessManager : public QObject
{
    Q_OBJECT

public:
    static StreamProcessManager* get();

    // Handles a stream that is open or starting for the host and returns true, or returns
    // false if there is none. Without a requestedApp, any open stream is brought forward;
    // with one, an open stream of a different app (by exact title) is reported rather than
    // replaced.
    bool showOpenStream(const QString& uuid, const QString& name, const std::optional<QString>& requestedApp);

    // Streams the app in a new Moonlight process using the host's stream settings.
    void launch(ComputerManager* computerManager, const QString& uuid, const QString& name, const QString& appName);

    // Streams an app picked from the app grid. A stream process finds its app by title, so an
    // app whose title another app on the host shares is refused before anything else, rather
    // than being mistaken for the open stream of that other app or launched as it.
    void streamApp(ComputerManager* computerManager, const QString& uuid, const QString& name,
                   const QString& appName, bool appNameIsUnique);

    // Reports a stream that cannot be opened in its own window.
    void refuseLaunch(const QString& computerName, const QString& reason);

signals:
    // openAppName is empty when the open stream did not say which app it shows
    void streamAlreadyOpen(QString computerName, QString openAppName);

    void launchFailed(QString computerName, QString error);

private:
    StreamProcessManager() = default;

    // Implemented in streamprocessmanager_mac.mm on macOS
    void startProcess(const QString& uuid, const QString& name, const QStringList& arguments);
    static bool activateProcess(qint64 pid);

    static bool startDetached(const QStringList& arguments);

    Q_INVOKABLE void handleLaunchFailure(const QString& uuid, const QString& name, const QString& error);

    struct PendingLaunch
    {
        QElapsedTimer started;
        QString appName;
    };

    // Processes this one started that may not have registered yet, by host UUID
    QHash<QString, PendingLaunch> m_PendingLaunches;
};
