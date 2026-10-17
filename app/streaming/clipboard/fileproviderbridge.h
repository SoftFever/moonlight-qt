#pragma once

#include "channelclient.h"
#include "clipboardstate.h"
#include "providerpublisher.h"

#include <QHash>
#include <QObject>

#include <functional>
#include <memory>

class ClipboardChannel;
class ClipboardWorker;
class QTimer;

// Host-to-Mac file paste through Moonlight's File Provider extension, for one stream process,
// on its own thread. It keeps the "moonlight" domain present, connects to the extension's
// publisher service, publishes the host's file copies there and serves the extension's
// requests for their contents straight from the channel. It never waits on the worker, so a
// worker reading one of this process's own placeholders (a copy pasted back into the stream)
// waits on this thread rather than on itself.
class FileProviderBridge : public QObject, public Clipboard::RequestSink
{
    Q_OBJECT

public:
    FileProviderBridge(std::shared_ptr<Clipboard::SharedState> state, const QString& hostName);
    ~FileProviderBridge();

    void setChannel(ClipboardChannel* channel) { m_Channel = channel; }
    void setWorker(ClipboardWorker* worker) { m_Worker = worker; }

    // All of the following run on the bridge's thread; other threads invoke them queued

    void start();
    // Withdraws this process's publications and closes the connection
    void stop();

    // From the worker: publish the host's files; the outcome goes to ClipboardWorker::filesPublished
    void publishGeneration(qint64 hostEpoch, qint64 channelEpoch, qint64 generation, qint64 maxTransferSize);
    void installed(const QString& publicationId, qint64 revision);
    void notInstalled(const QString& publicationId);

    QObject* receiver() override { return this; }
    void requestData(Clipboard::Token token, const QByteArray& data, bool end) override;
    void requestLockReply(Clipboard::Token token, const QJsonObject& reply) override;
    void requestError(Clipboard::Token token, const QString& code) override;
    void channelOpened(bool hostClipboard) override;
    void channelClosed() override;

    // From the extension's connection and the system (posted to this thread)
    void connectionLost();
    void writeContents(qint64 requestId, const QString& publicationId, qint64 entryIndex, int fd, void* reply);
    void cancelContents(qint64 requestId);
    void touched(const QString& publicationId);
    void stored(const QString& publicationId);
    void systemWoke();

private:
    enum class Availability
    {
        Connecting,
        Ready,
        Disabled,    // the user has not turned the provider on
        Unavailable, // no domain or no extension
    };

    struct Content
    {
        int fd = -1;
        void* reply = nullptr; // the XPC reply block, copied
    };

    struct PendingPublish;

    void refreshDomain(std::function<void()> then);
    void connectService();
    void scheduleReconnect();
    void setAvailability(Availability availability);
    void runPendingPublish();
    // Tells the worker the files stay on the host, with the hint for why
    void fallBack(const PendingPublish& pending, bool disabled);
    void reply(qint64 requestId, const QString& error);
    Clipboard::ProviderPublisher::Environment environment();

    std::shared_ptr<Clipboard::SharedState> m_State;
    QString m_HostName;
    QString m_PublisherId;
    ClipboardChannel* m_Channel = nullptr;
    ClipboardWorker* m_Worker = nullptr;
    std::unique_ptr<Clipboard::ProviderPublisher> m_Publisher;
    QTimer* m_TickTimer = nullptr;

    Availability m_Availability = Availability::Connecting;
    bool m_Stopped = false;
    bool m_Connecting = false;
    bool m_EnableHintShown = false;
    int m_ReconnectAttempt = 0;

    // A publication asked for while the connection was still being set up
    struct PendingPublish
    {
        qint64 hostEpoch = 0;
        qint64 channelEpoch = 0;
        qint64 generation = 0;
        qint64 maxTransferSize = 0;
    };
    std::unique_ptr<PendingPublish> m_PendingPublish;

    QHash<qint64, Content> m_Contents;

    // Objective-C objects (connection, exported object, wake observer), kept opaque here
    struct Native;
    std::unique_ptr<Native> m_Native;
};
