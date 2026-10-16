#pragma once

#include <QObject>
#include <QString>
#include <QThread>

// Lets Moonlight processes find the stream window that is open for a host. A streaming
// process registers itself under its host (by UUID, and by whatever name the stream was
// started with), and any other Moonlight process can ask it for its process ID and app.
namespace StreamRegistry
{
    enum class Lookup
    {
        None,          // Nothing is registered for the host
        Found,
        Unresponsive,  // A process holds the host but did not answer in time
    };

    struct OpenStream
    {
        qint64 pid = 0;
        QString appName;
    };

    // Asks the process registered for hostKey (case-insensitive). Blocks for at most ~750 ms.
    Lookup findOpenStream(const QString& hostKey, OpenStream* stream);
}

class StreamRegistrationWorker;

// Held by a streaming process for as long as its stream window is open. Queries are served
// on a dedicated thread, because the main thread runs SDL's event loop while streaming and
// does not process Qt events.
class StreamRegistration : public QObject
{
    Q_OBJECT

public:
    explicit StreamRegistration(const QString& appName, QObject* parent = nullptr);
    ~StreamRegistration();

    // Registers this process as the open stream for hostKey. Returns false if another live
    // process holds it; keys already registered here are unaffected.
    bool addHost(const QString& hostKey);

    // Changes the app reported to other processes
    void setAppName(const QString& appName);

private:
    QThread m_Thread;
    StreamRegistrationWorker* m_Worker;
};
