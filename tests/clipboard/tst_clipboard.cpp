#include <QtTest>

#include <QElapsedTimer>
#include <QJsonArray>
#include <QSslKey>
#include <QSslServer>
#include <QTemporaryDir>

#include <Limelight.h>

#include "channel.h"
#include "channelengine.h"
#include "filetransfer.h"
#include "pastebarrier.h"
#include "protocol.h"
#include "providerpublisher.h"
#include "providertree.h"
#include "shortcutmapper.h"
#include "syncstate.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace Clipboard;

namespace {

QList<Frame> decodeAll(const QByteArray& bytes)
{
    FrameDecoder decoder;
    decoder.append(bytes);
    QList<Frame> frames;
    Frame frame;
    while (decoder.next(&frame) == FrameDecoder::FrameReady) {
        frames.append(frame);
    }
    return frames;
}

QJsonObject json(const Frame& frame)
{
    QJsonObject object;
    parseJsonObject(frame.payload, &object);
    return object;
}

QByteArray hostFrame(quint16 type, quint32 streamId, const QJsonObject& object, quint16 flags = 0)
{
    return encodeJsonFrame(type, flags, streamId, object);
}

class Recorder : public ChannelEngine::Listener
{
public:
    void engineOpened(const HelloReply& r) override { opened = true; reply = r; }
    void engineClosed(const QString& r, int status) override { closed = true; reason = r; httpStatus = status; }
    void engineAnnounce(qint64 g, const QList<AnnouncedFormat>& f) override { announces.append({ g, f }); }
    void engineAnnounceAck(qint64 g, const QString& s) override { acks.append({ g, s }); }
    void engineClear(qint64 g) override { clears.append(g); }
    void engineRequest(quint32 id, quint16 type, const QJsonObject& r) override { requests.append({ id, type, r }); }
    void engineUnlock(qint64 l) override { unlocks.append(l); }
    void engineRequestCancelled(quint32 id) override { cancelled.append(id); }
    void engineWantData(quint32 id) override { wanted.append(id); }
    void engineResponseData(quint32 id, const QByteArray& d, bool end) override { data[id].append(d); if (end) ended.append(id); }
    void engineLockReply(quint32 id, const QJsonObject& r) override { lockReplies.append({ id, r }); }
    void engineResponseError(quint32 id, const QString& code, const QString&) override { errors.append({ id, code }); }

    struct Request { quint32 id; quint16 type; QJsonObject body; };

    bool opened = false;
    HelloReply reply;
    bool closed = false;
    QString reason;
    int httpStatus = -1;
    QList<QPair<qint64, QList<AnnouncedFormat>>> announces;
    QList<QPair<qint64, QString>> acks;
    QList<qint64> clears;
    QList<Request> requests;
    QList<qint64> unlocks;
    QList<quint32> cancelled;
    QList<quint32> wanted;
    QHash<quint32, QByteArray> data;
    QList<quint32> ended;
    QList<QPair<quint32, QJsonObject>> lockReplies;
    QList<QPair<quint32, QString>> errors;
};

QJsonObject defaultHello()
{
    return buildHello(true, true, true, false, 64 * 1024 * 1024, 1024LL * 1024 * 1024 * 1024);
}

QByteArray upgradeOk()
{
    return "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: sunshine-clipboard\r\n"
           "Sunshine-Clipboard-Version: 1\r\n\r\n";
}

QByteArray helloReply(bool hostClipboard = false)
{
    return hostFrame(MsgHelloReply, 0, QJsonObject {
        { "version", 1 },
        { "os", "linux" },
        { "formats", QJsonArray { Mime::Text, Mime::Png, Mime::Files } },
        { "policy", QJsonObject { { "host_to_client", true }, { "client_to_host", true }, { "files", true } } },
        { "limits", QJsonObject { { "max_item_size", 1000 }, { "max_transfer_size", 5000 } } },
        { "host_clipboard", hostClipboard },
    });
}

// An engine past the upgrade and HELLO, with its output drained
struct OpenEngine
{
    Recorder recorder;
    ChannelEngine engine { &recorder, "host:47984", defaultHello() };
    qint64 now = 1000;

    OpenEngine()
    {
        engine.start(now);
        engine.takeOutput(1 << 20, now);
        engine.feed(upgradeOk() + helloReply(), now);
        engine.takeOutput(1 << 20, now);
    }

    QList<Frame> drain(qint64 maxBytes = 1 << 24)
    {
        return decodeAll(engine.takeOutput(maxBytes, now));
    }
};

struct FakeBarrierHost : PasteBarrier::Host
{
    bool active = true;
    qint64 current = 5;
    qint64 synced = 4;
    bool announceable = true;
    QList<qint64> announced;
    QList<SDL_Event> replayed;
    int mappedIntercepts = 0;
    QList<QPair<qint64, PasteBarrier::DropReason>> drops;
    std::function<void()> onMappedIntercept;
    std::function<void(const SDL_Event&)> onReplay;

    bool barrierActive() override { return active; }
    qint64 currentRevision() override { return current; }
    qint64 syncedRevision() override { return synced; }
    // When set, the clipboard moved on before the announcement read its formats
    qint64 movedTo = -1;
    bool ensureAnnounced(qint64* r) override
    {
        if (movedTo >= 0) {
            *r = movedTo;
        }
        announced.append(*r);
        return announceable;
    }
    void replayEvent(const SDL_Event& e) override { replayed.append(e); if (onReplay) onReplay(e); }
    void mappedPasteIntercepted() override { mappedIntercepts++; if (onMappedIntercept) onMappedIntercept(); }
    void pasteDropped(qint64 r, PasteBarrier::DropReason reason) override { drops.append({ r, reason }); }
};

SDL_Event key(bool down, SDL_Scancode scancode, Uint16 mod)
{
    SDL_Event event = {};
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    event.key.keysym.scancode = scancode;
    event.key.keysym.mod = mod;
    return event;
}

SDL_Event mouse(Uint32 type)
{
    SDL_Event event = {};
    event.type = type;
    return event;
}

struct SentKey
{
    short keyCode;
    bool down;
    char modifiers;
};

struct FakeSink : ShortcutMapper::Sink
{
    QList<SentKey> sent;
    void sendMappedKey(short keyCode, bool down, char modifiers) override { sent.append({ keyCode, down, modifiers }); }
};

const short VK_V = static_cast<short>(0x56 | 0x8000);
const short VK_CTRL = static_cast<short>(0xA2 | 0x8000);
const short VK_LWIN = static_cast<short>(0x5B | 0x8000);

}


namespace FP = Clipboard::Provider;

static std::string lowerFold(const std::string& s)
{
    return QString::fromStdString(s).normalized(QString::NormalizationForm_C).toCaseFolded().toStdString();
}

static FP::Entry fileEntry(const std::string& path, int64_t size = 10)
{
    FP::Entry entry;
    entry.path = path;
    entry.size = size;
    entry.mtime = 1700000000;
    return entry;
}

static FP::Entry dirEntry(const std::string& path)
{
    FP::Entry entry;
    entry.path = path;
    entry.dir = true;
    entry.mtime = 1700000000;
    return entry;
}

static std::vector<FP::Entry> sampleEntries()
{
    return { fileEntry("a.txt", 5), dirEntry("dir"), fileEntry("dir/b.txt", 7), dirEntry("dir/sub"),
             fileEntry("dir/sub/c.bin", 9) };
}

// Every item reachable from a container through all of its pages
static QStringList allChildren(const FP::Tree& tree, const std::string& container)
{
    QStringList ids;
    std::string cursor;
    do {
        FP::Page page;
        if (!tree.children(container, cursor, &page)) {
            return { "<not a container>" };
        }
        for (const FP::ItemInfo& info : page.items) {
            ids.append(QString::fromStdString(info.id));
        }
        cursor = page.nextCursor;
    } while (!cursor.empty());
    return ids;
}

static QStringList allWorkingSet(const FP::Tree& tree)
{
    QStringList ids;
    std::string cursor;
    do {
        FP::Page page;
        tree.workingSet(cursor, &page);
        for (const FP::ItemInfo& info : page.items) {
            ids.append(QString::fromStdString(info.id));
        }
        cursor = page.nextCursor;
    } while (!cursor.empty());
    return ids;
}


// Drives a ProviderPublisher with a scripted channel, extension and pasteboard
struct PublisherHarness
{
    struct Sent
    {
        Token token;
        quint16 type;
        QJsonObject request;
        qint64 maxBytes;
        qint64 exactLength;
    };

    qint64 now = 1000000;
    qint64 changeCount = 1;
    qint64 channelEpoch = 1;
    qint64 hostGeneration = 1;
    bool hostHasFiles = true;
    qint64 freeBytes = 1LL << 40;
    bool writeFails = false;
    bool resolveOk = true;
    QString publishError;
    bool retireAccepts = true;

    QList<Sent> sent;
    QList<Token> cancelled;
    QList<qint64> unlocked;
    qint64 consumedBytes = 0;
    QList<ProviderPublisher::PublicationData> published;
    QStringList retired;
    QStringList withdrawn;
    QHash<qint64, QByteArray> written;
    QMap<qint64, QString> replies;
    QHash<qint64, qint64> progress;
    QList<ProviderPublisher::Outcome> outcomes;
    std::unique_ptr<ProviderPublisher> publisher;

    PublisherHarness()
    {
        ProviderPublisher::Environment env;
        env.nowMs = [this] { return now; };
        env.changeCount = [this] { return changeCount; };
        env.hostFiles = [this](qint64* epoch, qint64* generation) {
            *epoch = channelEpoch;
            *generation = hostGeneration;
            return hostHasFiles;
        };
        env.channelEpoch = [this] { return channelEpoch; };
        env.openRequest = [this](Token token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength) {
            sent.append({ token, type, request, maxBytes, exactLength });
        };
        env.cancelRequest = [this](Token token) { cancelled.append(token); };
        env.consumed = [this](Token, qint64 bytes) { consumedBytes += bytes; };
        env.unlock = [this](qint64 lease) { unlocked.append(lease); };
        env.publish = [this](const ProviderPublisher::PublicationData& data, std::function<void(const QString&)> done) {
            published.append(data);
            done(publishError);
        };
        env.retire = [this](const QString& id, std::function<void(bool)> done) {
            retired.append(id);
            done(retireAccepts);
        };
        env.withdraw = [this](const QString& id) { withdrawn.append(id); };
        env.writeProgress = [this](qint64 requestId, qint64 bytes) { progress[requestId] = bytes; };
        env.resolve = [this](const QString& id, const QStringList& itemIds, std::function<void(const QStringList&)> done) {
            QStringList paths;
            for (const QString& item : itemIds) {
                paths.append("/fp/" + item);
            }
            done(resolveOk ? paths : QStringList());
            Q_UNUSED(id);
        };
        env.freeBytes = [this] { return freeBytes; };
        env.writeContent = [this](qint64 requestId, const QByteArray& data) {
            written[requestId].append(data);
            return !writeFails;
        };
        env.replyContent = [this](qint64 requestId, const QString& error) {
            QVERIFY2(!replies.contains(requestId), "a content request was answered twice");
            replies.insert(requestId, error);
        };
        env.published = [this](const ProviderPublisher::Outcome& outcome) { outcomes.append(outcome); };
        publisher = std::make_unique<ProviderPublisher>(env);
    }

    Sent last() const { return sent.last(); }

    static QByteArray manifest(const QList<ManifestEntry>& entries)
    {
        QByteArray list;
        for (const ManifestEntry& entry : entries) {
            list += encodeManifestEntry(entry);
        }
        return list;
    }

    static QList<ManifestEntry> sampleFiles(qint64 size = 100)
    {
        auto entry = [](qint64 index, const QString& path, qint64 size, bool dir) {
            ManifestEntry e;
            e.index = index;
            e.path = path;
            e.size = size;
            e.mtime = 1700000000;
            e.dir = dir;
            return e;
        };
        return { entry(0, "a.txt", size, false), entry(1, "dir", 0, true), entry(2, "dir/b.txt", size * 2, false) };
    }

    // Answers the LOCK and the file list a publication starts with
    void answerLockAndList(qint64 lease, const QList<ManifestEntry>& entries)
    {
        qint64 total = 0;
        for (const ManifestEntry& entry : entries) {
            total += entry.dir ? 0 : entry.size;
        }
        Sent lock = last();
        QCOMPARE(lock.type, quint16(MsgLock));
        publisher->requestLockReply(lock.token, QJsonObject {
            { "lease", static_cast<double>(lease) }, { "count", static_cast<double>(entries.size()) },
            { "total_bytes", static_cast<double>(total) } });
        Sent list = last();
        QCOMPARE(list.type, quint16(MsgGetFileList));
        QCOMPARE(list.request.value("lease").toInteger(), lease);
        publisher->requestData(list.token, manifest(entries), true);
    }

    // Publishes host files and returns the publication id ("" when not published)
    QString publish(qint64 generation, qint64 lease, const QList<ManifestEntry>& entries)
    {
        publisher->publishGeneration(1, channelEpoch, generation, 1LL << 40, "folder");
        answerLockAndList(lease, entries);
        return outcomes.isEmpty() || !outcomes.last().published ? QString() : outcomes.last().publicationId;
    }

    QList<Sent> sentOfType(quint16 type) const
    {
        QList<Sent> result;
        for (const Sent& s : sent) {
            if (s.type == type) {
                result.append(s);
            }
        }
        return result;
    }
};


// The host end of a clipboard channel, played by the test over a local TLS server
class ScriptedHost : public QObject
{
public:
    QSslServer server;
    QSslSocket* socket = nullptr;
    int connections = 0;
    QList<Frame> frames;

    ScriptedHost()
    {
        QFile certFile(TEST_DATA_DIR "/host-cert.pem");
        QFile keyFile(TEST_DATA_DIR "/host-key.pem");
        QVERIFY(certFile.open(QIODevice::ReadOnly));
        QVERIFY(keyFile.open(QIODevice::ReadOnly));
        certificate = QSslCertificate(&certFile, QSsl::Pem);
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        config.setLocalCertificate(certificate);
        config.setPrivateKey(QSslKey(&keyFile, QSsl::Rsa, QSsl::Pem));
        config.setPeerVerifyMode(QSslSocket::VerifyNone);
        server.setSslConfiguration(config);
        server.listen(QHostAddress::LocalHost);

        // A QSslServer offers a connection once its TLS handshake is done
        connect(&server, &QTcpServer::pendingConnectionAvailable, this, [this] {
            socket = qobject_cast<QSslSocket*>(server.nextPendingConnection());
            connections++;
            upgraded = false;
            pending.clear();
            decoder = std::make_unique<FrameDecoder>();
            frames.clear();
            connect(socket, &QSslSocket::readyRead, this, [this, current = socket] {
                if (current == socket) {
                    read();
                }
            });
            read();
        });
    }

    QSslCertificate certificate;

    void send(const QByteArray& bytes) { socket->write(bytes); }

    bool has(quint16 type) const
    {
        for (const Frame& frame : frames) {
            if (frame.type == type) {
                return true;
            }
        }
        return false;
    }

    // Takes the first frame of the type the client has sent and the host has not yet handled
    bool take(quint16 type, Frame* frame)
    {
        for (int i = 0; i < frames.size(); i++) {
            if (frames[i].type == type) {
                *frame = frames.takeAt(i);
                return true;
            }
        }
        return false;
    }

    void drop()
    {
        socket->abort();
    }

private:
    void read()
    {
        QByteArray bytes = socket->readAll();
        if (!upgraded) {
            pending += bytes;
            int end = pending.indexOf("\r\n\r\n");
            if (end < 0) {
                return;
            }
            upgraded = true;
            bytes = pending.mid(end + 4);
            socket->write(upgradeOk());
        }
        decoder->append(bytes);
        Frame frame;
        while (decoder->next(&frame) == FrameDecoder::FrameReady) {
            if (frame.type == MsgPing) {
                socket->write(hostFrame(MsgPong, 0, json(frame)));
                continue;
            }
            frames.append(frame);
        }
    }

    bool upgraded = false;
    QByteArray pending;
    std::unique_ptr<FrameDecoder> decoder = std::make_unique<FrameDecoder>();
};

// Stands in for the worker: records what the channel hands it, and marks the channel open as
// the worker does
class RecordingClient : public QObject, public ChannelClient
{
public:
    explicit RecordingClient(std::shared_ptr<SharedState> state)
        : state(std::move(state)) {}

    std::shared_ptr<SharedState> state;
    int opened = 0;
    int closed = 0;
    int announced = 0;
    QHash<Token, QJsonObject> lockReplies;
    QHash<Token, QString> errors;

    QObject* receiver() override { return this; }
    void requestData(Token, const QByteArray&, bool) override {}
    void requestLockReply(Token token, const QJsonObject& reply) override { lockReplies.insert(token, reply); }
    void requestError(Token token, const QString& code) override { errors.insert(token, code); }
    void channelOpened(bool) override
    {
        QMutexLocker lock(&state->mutex);
        state->open = true;
        opened++;
    }
    void channelClosed() override { closed++; }
    void hostAnnounced() override { announced++; }
    void serveGet(qint64, quint32, qint64, const QString&, qint64) override {}
    void serveLock(qint64, quint32, qint64, qint64) override {}
    void serveFileList(qint64, quint32, const QJsonObject&) override {}
    void serveFile(qint64, quint32, const QJsonObject&) override {}
    void cancelServe(quint32) override {}
    void wantData(quint32) override {}
    void unlock(qint64) override {}
    void formatsFetched(Token, const QHash<QString, QByteArray>&, const QString&) override {}
};

// Stands in for the File Provider bridge: a real ProviderPublisher wired to the channel the way
// the bridge wires it, with the extension and Finder faked
class PublisherSink : public QObject, public RequestSink
{
public:
    std::unique_ptr<ProviderPublisher> publisher;
    QList<ProviderPublisher::Outcome> outcomes;
    QMap<qint64, QString> replies;
    QHash<qint64, QByteArray> contents;
    QStringList errorsSeen;
    int closed = 0;

    PublisherSink(ClipboardChannel* channel, std::shared_ptr<SharedState> state)
    {
        clock.start();
        ProviderPublisher::Environment env;
        env.nowMs = [this] { return clock.elapsed(); };
        env.changeCount = [] { return qint64(1); };
        env.hostFiles = [state](qint64* channelEpoch, qint64* generation) {
            QMutexLocker lock(&state->mutex);
            bool hasFiles = false;
            for (const AnnouncedFormat& format : std::as_const(state->hostFormats)) {
                hasFiles |= format.mime == Mime::Files;
            }
            *channelEpoch = state->channelEpoch;
            *generation = state->hostGeneration;
            return state->open && hasFiles;
        };
        env.channelEpoch = [state] { return static_cast<qint64>(state->channelEpoch); };
        env.openRequest = [this, channel](Token token, quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength) {
            channel->openRequest(this, token, type, request, maxBytes, exactLength);
        };
        env.cancelRequest = [this, channel](Token token) { channel->cancelRequest(this, token); };
        env.consumed = [this, channel](Token token, qint64 bytes) { channel->consumed(this, token, bytes); };
        env.unlock = [channel](qint64 lease) { channel->sendUnlock(lease); };
        env.publish = [](const ProviderPublisher::PublicationData&, std::function<void(const QString&)> done) { done(QString()); };
        env.retire = [](const QString&, std::function<void(bool)> done) { done(true); };
        env.withdraw = [](const QString&) {};
        env.writeProgress = [](qint64, qint64) {};
        env.resolve = [](const QString&, const QStringList& itemIds, std::function<void(const QStringList&)> done) { done(itemIds); };
        env.freeBytes = [] { return qint64(1) << 40; };
        env.writeContent = [this](qint64 requestId, const QByteArray& data) {
            contents[requestId].append(data);
            return true;
        };
        env.replyContent = [this](qint64 requestId, const QString& error) { replies.insert(requestId, error); };
        env.published = [this](const ProviderPublisher::Outcome& outcome) { outcomes.append(outcome); };
        publisher = std::make_unique<ProviderPublisher>(env);

        // The bridge ticks once a second; faster here to keep the test short
        connect(&ticker, &QTimer::timeout, this, [this] { publisher->tick(); });
        ticker.start(100);
    }

    QObject* receiver() override { return this; }
    void requestData(Token token, const QByteArray& data, bool end) override { publisher->requestData(token, data, end); }
    void requestLockReply(Token token, const QJsonObject& reply) override { publisher->requestLockReply(token, reply); }
    void requestError(Token token, const QString& code) override
    {
        errorsSeen.append(code);
        publisher->requestError(token, code);
    }
    void channelOpened(bool) override { publisher->tick(); }
    void channelClosed() override
    {
        closed++;
        publisher->channelClosed();
    }

private:
    QElapsedTimer clock;
    QTimer ticker;
};

class ClipboardTests : public QObject
{
    Q_OBJECT

private slots:



    // The channel delivers each request's results to the requester that opened it, fails a
    // closed channel's requests to their own requester, and a reconnect whose host clipboard
    // is the same files binds the publication to them again
    void channelRoutesRequestsAndRebindsAfterReconnect()
    {
        ScriptedHost host;
        QVERIFY(host.server.isListening());

        auto state = std::make_shared<SharedState>();
        ClipboardChannel::Target target;
        target.address = "127.0.0.1";
        target.httpsPort = host.server.serverPort();
        target.serverCert = host.certificate;
        target.sslConfig = QSslConfiguration::defaultConfiguration();
        target.hello = defaultHello();

        ClipboardChannel channel(state, target);
        RecordingClient client(state);
        PublisherSink sink(&channel, state);
        channel.setClient(&client);
        channel.addSink(&sink);
        channel.start();

        Frame frame;
        auto open = [&] {
            QTRY_VERIFY_WITH_TIMEOUT(host.has(MsgHello), 10000);
            QVERIFY(host.take(MsgHello, &frame));
            host.send(helloReply(true));
        };
        auto announceFiles = [&](qint64 generation) {
            host.send(hostFrame(MsgAnnounce, 0, QJsonObject {
                { "generation", generation },
                { "formats", QJsonArray { QJsonObject { { "mime", Mime::Files } } } } }));
        };
        auto manifest = [](qint64 size) { return PublisherHarness::manifest(PublisherHarness::sampleFiles(size)); };
        auto answerLock = [&](qint64 lease, qint64 size) {
            QTRY_VERIFY(host.has(MsgLock));
            QVERIFY(host.take(MsgLock, &frame));
            host.send(hostFrame(MsgLockReply, frame.streamId, QJsonObject {
                { "lease", static_cast<double>(lease) }, { "count", 3 }, { "total_bytes", static_cast<double>(3 * size) } }, k_FlagEnd));
            QTRY_VERIFY(host.has(MsgGetFileList));
            QVERIFY(host.take(MsgGetFileList, &frame));
            QCOMPARE(json(frame)["lease"].toInteger(), lease);
            host.send(encodeFrame(MsgData, k_FlagEnd, frame.streamId, manifest(size)));
        };

        open();
        QTRY_COMPARE(client.opened, 1);
        announceFiles(4);
        QTRY_COMPARE(client.announced, 1);

        // Publishing goes through the publisher's own requests
        sink.publisher->publishGeneration(state->hostEpoch, state->channelEpoch, 4, 1LL << 40, "f");
        answerLock(5, 100);
        QTRY_COMPARE(sink.outcomes.size(), 1);
        QVERIFY(sink.outcomes[0].published);
        QString id = sink.outcomes[0].publicationId;

        // A worker request on the same channel gets its own reply, and the publisher's file
        // contents arrive at the publisher
        channel.openRequest(&client, 77, MsgLock, QJsonObject { { "generation", 4 } }, 0, -1);
        QTRY_VERIFY(host.has(MsgLock));
        QVERIFY(host.take(MsgLock, &frame));
        host.send(hostFrame(MsgLockReply, frame.streamId, QJsonObject { { "lease", 6 }, { "count", 3 }, { "total_bytes", 300 } }, k_FlagEnd));
        QTRY_VERIFY(client.lockReplies.contains(77));
        QCOMPARE(client.lockReplies[77]["lease"].toInteger(), 6);

        sink.publisher->writeContents(1, id, 0);
        QTRY_VERIFY(host.has(MsgGetFile));
        QVERIFY(host.take(MsgGetFile, &frame));
        QCOMPARE(json(frame)["lease"].toInteger(), 5);
        QCOMPARE(json(frame)["index"].toInteger(), 0);
        host.send(encodeFrame(MsgData, k_FlagEnd, frame.streamId, QByteArray(100, 'a')));
        QTRY_VERIFY(sink.replies.contains(1));
        QCOMPARE(sink.replies[1], QString());
        QCOMPARE(sink.contents[1], QByteArray(100, 'a'));

        // The connection drops with a request of each in flight
        sink.publisher->writeContents(2, id, 2);
        QTRY_VERIFY(host.has(MsgGetFile));
        QVERIFY(host.take(MsgGetFile, &frame));
        channel.openRequest(&client, 78, MsgLock, QJsonObject { { "generation", 4 } }, 0, -1);
        QTRY_VERIFY(host.has(MsgLock));
        QVERIFY(host.take(MsgLock, &frame));
        host.drop();
        QTRY_COMPARE(client.closed, 1);
        QTRY_COMPARE(sink.closed, 1);
        QCOMPARE(client.errors.value(78), QString(Error::IoError));
        QVERIFY(!client.errors.contains(1));
        QVERIFY(sink.errorsSeen.contains(Error::IoError));
        QVERIFY(!sink.publisher->isBound(id));
        QVERIFY(!sink.replies.contains(2));

        // The host is back after a few announcements of its own; generations start again at 1
        // and the current files are the same, so the held request is served on the new lease
        qint64 firstChannel = state->channelEpoch - 1; // closed, then the reconnect opened
        QTRY_VERIFY_WITH_TIMEOUT(host.connections == 2, 10000);
        open();
        QTRY_COMPARE(client.opened, 2);

        // An ACK decided for the first channel never reaches this one; one for this channel does
        channel.sendAck(4, Error::IoError, firstChannel);
        channel.sendAck(1, Error::IoError, state->channelEpoch);
        QTRY_VERIFY(host.has(MsgAnnounceAck));
        QVERIFY(host.take(MsgAnnounceAck, &frame));
        QCOMPARE(json(frame)["generation"].toInteger(), 1);
        QVERIFY(!host.has(MsgAnnounceAck));
        announceFiles(1);
        answerLock(9, 100);
        QTRY_VERIFY(sink.publisher->isBound(id));
        QTRY_VERIFY(host.has(MsgGetFile));
        QVERIFY(host.take(MsgGetFile, &frame));
        QCOMPARE(json(frame)["lease"].toInteger(), 9);
        host.send(encodeFrame(MsgData, k_FlagEnd, frame.streamId, QByteArray(200, 'b')));
        QTRY_VERIFY(sink.replies.contains(2));
        QCOMPARE(sink.replies[2], QString());
        QCOMPARE(sink.publisher->publicationCount(), 1);

        // Back again with different files: nothing can serve the publication any more
        host.drop();
        QTRY_COMPARE(sink.closed, 2);
        sink.publisher->writeContents(3, id, 0);
        QTRY_VERIFY_WITH_TIMEOUT(host.connections == 3, 10000);
        open();
        announceFiles(1);
        answerLock(11, 101);
        QTRY_VERIFY(sink.replies.contains(3));
        QCOMPARE(sink.replies[3], QString(ProviderPublisher::k_ReplyUnreachable));
        QVERIFY(!sink.publisher->isBound(id));
        QTRY_VERIFY(host.has(MsgUnlock));
        QVERIFY(host.take(MsgUnlock, &frame));
        QCOMPARE(json(frame)["lease"].toInteger(), 11);

        channel.stop();
    }


    void filesOutcomeActionAnswersOnTheAttemptsChannel()
    {
        HostFilesMark waiting { 3, 7, -1 };

        // The awaited generation: failure answered and done, success installed
        FilesOutcomeAction failed = filesOutcomeAction(false, Error::TooLarge, 3, 7, 11, waiting, 11, 3, 7);
        QCOMPARE(failed.ack, QString(Error::TooLarge));
        QVERIFY(failed.doneWaiting && failed.clearUnpulled && !failed.install);
        FilesOutcomeAction ok = filesOutcomeAction(true, QString(), 3, 7, 11, waiting, 11, 3, 7);
        QVERIFY(ok.install && ok.doneWaiting && ok.ack.isEmpty() && !ok.notInstalled);

        // A generation the worker has moved past still gets its answer
        FilesOutcomeAction superseded = filesOutcomeAction(false, Error::IoError, 3, 6, 10, waiting, 11, 3, 7);
        QCOMPARE(superseded.ack, QString(Error::IoError));
        QVERIFY(!superseded.doneWaiting && !superseded.clearUnpulled);
        FilesOutcomeAction late = filesOutcomeAction(true, QString(), 3, 6, 10, waiting, 11, 3, 7);
        QCOMPARE(late.ack, QString(Error::StaleGeneration));
        QVERIFY(late.notInstalled && !late.install && !late.doneWaiting);

        // Nothing goes to a newer channel, where generation 7 is something else
        FilesOutcomeAction oldChannel = filesOutcomeAction(false, Error::IoError, 2, 7, 11, waiting, 11, 3, 7);
        QVERIFY(oldChannel.ack.isEmpty() && !oldChannel.clearUnpulled && !oldChannel.doneWaiting);
        FilesOutcomeAction oldPublished = filesOutcomeAction(true, QString(), 2, 7, 11, HostFilesMark { 2, 7, -1 }, 11, 3, 7);
        QVERIFY(oldPublished.ack.isEmpty() && oldPublished.notInstalled && !oldPublished.install);

        // Not attempted (provider off): no answer, but done and not retried on focus gain
        FilesOutcomeAction skipped = filesOutcomeAction(false, QString(), 3, 7, 11, waiting, 11, 3, 7);
        QVERIFY(skipped.ack.isEmpty() && skipped.doneWaiting && skipped.clearUnpulled);
    }

    void bringFilesActionFollowsTheCurrentGeneration()
    {
        HostFilesMark none;
        HostFilesMark publishing { 2, 5, -1 };
        HostFilesMark installed { 2, 5, 40 };
        HostFilesMark older { 2, 4, 40 };

        QCOMPARE(bringFilesAction(publishing, none, 2, 5, 40), BringFilesAction::InProgress);
        QCOMPARE(bringFilesAction(none, installed, 2, 5, 40), BringFilesAction::OnClipboard);
        // Copied over on the Mac since
        QCOMPARE(bringFilesAction(none, installed, 2, 5, 41), BringFilesAction::Download);
        // A newer host copy that could not be published, with an older one still installed
        QCOMPARE(bringFilesAction(none, older, 2, 5, 40), BringFilesAction::Download);
        // The same generation number on a newer channel is other files
        QCOMPARE(bringFilesAction(none, installed, 3, 5, 40), BringFilesAction::Download);
        QCOMPARE(bringFilesAction(publishing, none, 3, 5, 40), BringFilesAction::Download);
    }
    // File Provider publisher

    void publisherPublishesHostFiles()
    {
        PublisherHarness h;
        h.publisher->publishGeneration(7, h.channelEpoch, 3, 1LL << 40, "2026-10-17 10.00.00");
        QCOMPARE(h.last().type, quint16(MsgLock));
        QCOMPARE(h.last().request.value("generation").toInteger(), 3);
        h.answerLockAndList(41, PublisherHarness::sampleFiles());

        QCOMPARE(h.published.size(), 1);
        const ProviderPublisher::PublicationData& data = h.published[0];
        QCOMPARE(data.paths, QStringList({ "a.txt", "dir", "dir/b.txt" }));
        QCOMPARE(data.sizes, QList<qint64>({ 100, 0, 200 }));
        QCOMPARE(data.dirs, QList<bool>({ false, true, false }));
        QCOMPARE(data.folderName, QString("2026-10-17 10.00.00"));
        QCOMPARE(data.id.size(), 32);

        QCOMPARE(h.outcomes.size(), 1);
        const ProviderPublisher::Outcome& outcome = h.outcomes[0];
        QVERIFY(outcome.published);
        QCOMPARE(outcome.generation, 3);
        QCOMPARE(outcome.hostEpoch, 7);
        QCOMPARE(outcome.publicationId, data.id);
        QCOMPARE(outcome.paths, QStringList({ "/fp/e:" + data.id + ":0", "/fp/e:" + data.id + ":1" }));
        QVERIFY(h.publisher->isBound(data.id));
        QCOMPARE(h.publisher->leasedCount(), 1);
        QVERIFY(h.unlocked.isEmpty());
    }

    void publisherRefusesBadHostFiles()
    {
        // A list that does not match the LOCK_REPLY
        PublisherHarness h;
        h.publisher->publishGeneration(1, h.channelEpoch, 1, 1LL << 40, "f");
        h.publisher->requestLockReply(h.last().token, QJsonObject { { "lease", 5.0 }, { "count", 2.0 }, { "total_bytes", 300.0 } });
        h.publisher->requestData(h.last().token, PublisherHarness::manifest(PublisherHarness::sampleFiles()), true);
        QVERIFY(!h.outcomes.last().published);
        QCOMPARE(h.outcomes.last().notice, QString("The host sent a file list this Mac cannot use"));
        QCOMPARE(h.unlocked, QList<qint64>({ 5 }));
        QVERIFY(h.published.isEmpty());

        // Over the transfer limit
        h.publisher->publishGeneration(1, h.channelEpoch, 2, 100, "f");
        h.publisher->requestLockReply(h.last().token, QJsonObject { { "lease", 6.0 }, { "count", 3.0 }, { "total_bytes", 300.0 } });
        QCOMPARE(h.outcomes.last().notice, QString("The host files are larger than the transfer size limit"));
        QCOMPARE(h.unlocked, QList<qint64>({ 5, 6 }));

        // Refused by the extension, or never appearing in Finder
        h.publishError = "budget";
        QVERIFY(h.publish(3, 7, PublisherHarness::sampleFiles()).isEmpty());
        QVERIFY(h.outcomes.last().notice.contains("Ctrl+Alt+Shift+H"));
        QCOMPARE(h.unlocked.last(), 7);
        h.publishError.clear();
        h.resolveOk = false;
        QVERIFY(h.publish(4, 8, PublisherHarness::sampleFiles()).isEmpty());
        QCOMPARE(h.retired.size(), 1);
        QCOMPARE(h.publisher->publicationCount(), 0);
        QCOMPARE(h.unlocked.last(), 8);

        // A host generation that went stale says nothing
        h.publisher->publishGeneration(1, h.channelEpoch, 5, 1LL << 40, "f");
        h.publisher->requestError(h.last().token, Error::StaleGeneration);
        QVERIFY(!h.outcomes.last().published);
        QVERIFY(h.outcomes.last().notice.isEmpty());
    }

    void publisherServesContents()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        int before = h.sent.size();

        h.publisher->writeContents(1, id, 2);
        QCOMPARE(h.sent.size(), before + 1);
        PublisherHarness::Sent get = h.last();
        QCOMPARE(get.type, quint16(MsgGetFile));
        QCOMPARE(get.request.value("lease").toInteger(), 9);
        QCOMPARE(get.request.value("index").toInteger(), 2);
        QCOMPARE(get.request.value("length").toInteger(), 200);
        QCOMPARE(get.exactLength, 200);

        h.publisher->requestData(get.token, QByteArray(150, 'x'), false);
        h.now += 300;
        h.publisher->requestData(get.token, QByteArray(50, 'y'), true);
        QCOMPARE(h.written[1].size(), 200);
        QCOMPARE(h.consumedBytes, qint64(200 + PublisherHarness::manifest(PublisherHarness::sampleFiles()).size()));
        QCOMPARE(h.progress[1], 200);
        QCOMPARE(h.replies.value(1, "<none>"), QString());

        // Late data for a finished request goes nowhere
        h.publisher->requestData(get.token, QByteArray(10, 'z'), true);
        QCOMPARE(h.written[1].size(), 200);

        // A directory, an unknown publication, a short transfer, no space, a failed write
        h.publisher->writeContents(2, id, 1);
        QCOMPARE(h.replies.value(2), QString(ProviderPublisher::k_ReplyUnreachable));
        h.publisher->writeContents(3, "nope", 0);
        QCOMPARE(h.replies.value(3), QString(ProviderPublisher::k_ReplyUnreachable));
        h.publisher->writeContents(4, id, 0);
        h.publisher->requestData(h.last().token, QByteArray(10, 'x'), true);
        QCOMPARE(h.replies.value(4), QString(ProviderPublisher::k_ReplyIoError));
        h.freeBytes = 1000;
        h.publisher->writeContents(5, id, 0);
        QCOMPARE(h.replies.value(5), QString(ProviderPublisher::k_ReplyNoSpace));
        h.freeBytes = 1LL << 40;
        h.writeFails = true;
        h.publisher->writeContents(6, id, 0);
        Token token = h.last().token;
        h.publisher->requestData(token, QByteArray(10, 'x'), false);
        QCOMPARE(h.replies.value(6), QString(ProviderPublisher::k_ReplyIoError));
        QCOMPARE(h.cancelled.last(), token);
        h.writeFails = false;

        // An empty file needs no transfer
        QList<ManifestEntry> withEmpty = PublisherHarness::sampleFiles();
        withEmpty[0].size = 0;
        QString second = h.publish(2, 10, withEmpty);
        int count = h.sent.size();
        h.publisher->writeContents(7, second, 0);
        QCOMPARE(h.replies.value(7, "<none>"), QString());
        QCOMPARE(h.sent.size(), count);
    }

    void publisherLimitsAndCancelsTransfers()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        int before = h.sent.size();
        for (qint64 request = 1; request <= 6; request++) {
            h.publisher->writeContents(request, id, request % 2 == 0 ? 0 : 2);
        }
        QCOMPARE(h.sent.size(), before + ProviderPublisher::k_MaxRunningFetches);

        // Cancelling a queued request sends nothing; a running one is cancelled on the channel
        h.publisher->cancelContents(6);
        QCOMPARE(h.replies.value(6), QString(ProviderPublisher::k_ReplyCancelled));
        QCOMPARE(h.sent.size(), before + 4);
        Token running = h.sent[before].token;
        h.publisher->cancelContents(1);
        QCOMPARE(h.cancelled, QList<Token>({ running }));
        QCOMPARE(h.replies.value(1), QString(ProviderPublisher::k_ReplyCancelled));
        QCOMPARE(h.sent.size(), before + 5); // the fifth request took the free slot
        h.publisher->requestData(running, QByteArray(200, 'x'), true);
        QVERIFY(!h.written.contains(1));
        h.publisher->cancelContents(1);
        QCOMPARE(h.replies.size(), 2);
    }

    void publisherRebindsLostLeases()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());

        // The host forgot the lease: the request waits while the same files are locked again
        h.publisher->writeContents(1, id, 0);
        h.publisher->requestError(h.last().token, Error::UnknownLease);
        QVERIFY(!h.publisher->isBound(id));
        QVERIFY(!h.replies.contains(1));
        QCOMPARE(h.last().type, quint16(MsgLock));
        QCOMPARE(h.last().request.value("generation").toInteger(), 1);
        h.answerLockAndList(12, PublisherHarness::sampleFiles());
        QVERIFY(h.publisher->isBound(id));
        QCOMPARE(h.last().type, quint16(MsgGetFile));
        QCOMPARE(h.last().request.value("lease").toInteger(), 12);
        h.publisher->requestData(h.last().token, QByteArray(100, 'x'), true);
        QCOMPARE(h.replies.value(1, "<none>"), QString());

        // After a reconnect the host's generations start again; the same files bind again
        h.publisher->channelClosed();
        QVERIFY(!h.publisher->isBound(id));
        h.channelEpoch = 2;
        h.hostGeneration = 1;
        h.publisher->tick();
        QCOMPARE(h.last().type, quint16(MsgLock));
        h.answerLockAndList(20, PublisherHarness::sampleFiles());
        QVERIFY(h.publisher->isBound(id));
        QCOMPARE(h.publisher->publicationCount(), 1);

        // Different files cannot stand in: held requests fail and the lease goes back
        h.hostGeneration = 2;
        h.publisher->writeContents(2, id, 2);
        h.publisher->requestError(h.last().token, Error::UnknownLease);
        QCOMPARE(h.last().type, quint16(MsgLock));
        QCOMPARE(h.last().request.value("generation").toInteger(), 2);
        QList<ManifestEntry> other = PublisherHarness::sampleFiles(101);
        h.answerLockAndList(21, other);
        QVERIFY(!h.publisher->isBound(id));
        QCOMPARE(h.replies.value(2), QString(ProviderPublisher::k_ReplyUnreachable));
        QCOMPARE(h.unlocked.last(), 21);

        // Tried once per host generation
        int count = h.sent.size();
        h.publisher->tick();
        QCOMPARE(h.sent.size(), count);
    }

    void publisherRepublishesSameFilesAsSamePublication()
    {
        PublisherHarness h;
        QString id = h.publish(5, 9, PublisherHarness::sampleFiles());
        h.publisher->channelClosed();
        h.channelEpoch = 2;
        h.hostHasFiles = false; // the host's announcement has not arrived yet
        h.publisher->tick();

        // The host's first announcement on the new channel is the same files
        QString again = h.publish(1, 30, PublisherHarness::sampleFiles());
        QCOMPARE(again, id);
        QCOMPARE(h.published.size(), 1);
        QVERIFY(h.publisher->isBound(id));
        QCOMPARE(h.publisher->publicationCount(), 1);
    }

    void publisherHeldRequestsExpire()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        h.publisher->channelClosed();
        h.hostHasFiles = false;
        h.publisher->writeContents(1, id, 0);
        h.now += ProviderPublisher::k_HeldRequestMs - 1;
        h.publisher->tick();
        QVERIFY(!h.replies.contains(1));
        h.now += 1;
        h.publisher->tick();
        QCOMPARE(h.replies.value(1), QString(ProviderPublisher::k_ReplyUnreachable));
    }

    void publisherKeepsLeasesAlive()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        int count = h.sent.size();
        h.now += ProviderPublisher::k_KeepaliveMs - 1;
        h.publisher->tick();
        QCOMPARE(h.sent.size(), count);
        h.now += 1;
        h.publisher->tick();
        QCOMPARE(h.sent.size(), count + 1);
        QCOMPARE(h.last().type, quint16(MsgGetFile));
        QCOMPARE(h.last().request.value("length").toInteger(), 0);
        QCOMPARE(h.last().request.value("index").toInteger(), 0);
        QCOMPARE(h.last().exactLength, 0);
        h.publisher->requestData(h.last().token, QByteArray(), true);

        // Right after a wake, whatever the timer says
        h.now += 1000;
        h.publisher->systemWoke();
        QCOMPARE(h.sent.size(), count + 2);
        h.publisher->requestError(h.last().token, Error::UnknownLease);
        QVERIFY(!h.publisher->isBound(id));
        QCOMPARE(h.last().type, quint16(MsgLock)); // trying to bind it again

        // Once stored, the lease is released and nothing keeps it alive
        h.answerLockAndList(14, PublisherHarness::sampleFiles());
        h.publisher->stored(id);
        QCOMPARE(h.unlocked.last(), 14);
        QCOMPARE(h.publisher->leasedCount(), 0);
        count = h.sent.size();
        h.now += 2 * ProviderPublisher::k_KeepaliveMs;
        h.publisher->tick();
        QCOMPARE(h.sent.size(), count);
    }

    void publisherRetiresOnlyUnusedPublications()
    {
        PublisherHarness h;
        QString a = h.publish(1, 1, PublisherHarness::sampleFiles());
        h.publisher->installed(a, 10);
        QString b = h.publish(2, 2, PublisherHarness::sampleFiles(1));
        h.publisher->installed(b, 11);
        QString c = h.publish(3, 3, PublisherHarness::sampleFiles(2));
        h.publisher->installed(c, 12);
        h.changeCount = 12;
        QCOMPARE(h.publisher->leasedCount(), 3);

        // Too soon after the newest went on the pasteboard
        h.now += ProviderPublisher::k_RetireAfterMs - 1;
        QVERIFY(h.publish(4, 4, PublisherHarness::sampleFiles(3)).isEmpty());
        QVERIFY(h.outcomes.last().notice.contains("Ctrl+Alt+Shift+H"));
        QVERIFY(h.retired.isEmpty());

        // Re-copied (the pasteboard moved on without a publication of ours)
        h.now += 1;
        h.changeCount = 13;
        QVERIFY(h.publish(5, 5, PublisherHarness::sampleFiles(3)).isEmpty());
        QVERIFY(h.retired.isEmpty());

        // Used: touched publications are never retired; the oldest untouched one goes
        h.changeCount = 12;
        h.publisher->touched(a);
        QString d = h.publish(6, 6, PublisherHarness::sampleFiles(3));
        QVERIFY(!d.isEmpty());
        QCOMPARE(h.retired, QStringList({ b }));
        QVERIFY(!h.publisher->hasPublication(b));
        QVERIFY(h.unlocked.contains(2));

        // The extension has the last word: a refusal marks it touched
        h.publisher->installed(d, 14);
        h.changeCount = 14;
        h.now += ProviderPublisher::k_RetireAfterMs;
        h.retireAccepts = false;
        QVERIFY(h.publish(7, 7, PublisherHarness::sampleFiles(4)).isEmpty());
        QCOMPARE(h.retired.last(), c);
        QVERIFY(h.publisher->isTouched(c));
        QVERIFY(h.publisher->hasPublication(c));
    }

    void publisherRetiresUninstalledPublications()
    {
        PublisherHarness h;
        QString a = h.publish(1, 1, PublisherHarness::sampleFiles());
        h.publisher->notInstalled(a);
        QCOMPARE(h.retired, QStringList({ a }));
        QVERIFY(!h.publisher->hasPublication(a));

        QString b = h.publish(2, 2, PublisherHarness::sampleFiles());
        h.retireAccepts = false;
        h.publisher->notInstalled(b);
        QVERIFY(h.publisher->hasPublication(b));
        QVERIFY(h.publisher->isTouched(b));
    }

    void publisherRecoversAfterExtensionRestart()
    {
        PublisherHarness h;
        QString a = h.publish(1, 1, PublisherHarness::sampleFiles());
        QString b = h.publish(2, 2, PublisherHarness::sampleFiles(7));
        h.published.clear();

        ProviderPublisher::HeldPublication heldA;
        heldA.id = a;
        heldA.touched = true;
        heldA.stored = true;
        ProviderPublisher::HeldPublication stray;
        stray.id = "stray";
        h.publisher->attached({ heldA, stray });

        QVERIFY(h.publisher->isTouched(a));
        QCOMPARE(h.unlocked, QList<qint64>({ 1 }));
        QCOMPARE(h.published.size(), 1);
        QCOMPARE(h.published[0].id, b);
        QCOMPARE(h.withdrawn, QStringList({ "stray" }));
    }

    void publisherQueuesGenerations()
    {
        PublisherHarness h;
        h.publisher->publishGeneration(1, h.channelEpoch, 1, 1LL << 40, "f");
        Token first = h.last().token;
        h.publisher->publishGeneration(1, h.channelEpoch, 2, 1LL << 40, "f");
        h.publisher->publishGeneration(1, h.channelEpoch, 3, 1LL << 40, "f");
        QCOMPARE(h.outcomes.size(), 1); // generation 2 was replaced before it started
        QCOMPARE(h.outcomes[0].generation, 2);
        QVERIFY(!h.outcomes[0].published);

        h.publisher->requestError(first, Error::StaleGeneration);
        QCOMPARE(h.outcomes.last().generation, 1);
        QCOMPARE(h.last().request.value("generation").toInteger(), 3);
    }

    void publisherAcksFailedAttempts()
    {
        PublisherHarness h;
        h.publisher->publishGeneration(1, h.channelEpoch, 1, 100, "f");
        h.publisher->requestLockReply(h.last().token, QJsonObject { { "lease", 5.0 }, { "count", 3.0 }, { "total_bytes", 300.0 } });
        QCOMPARE(h.outcomes.last().ackStatus, QString(Error::TooLarge));

        h.publisher->publishGeneration(1, h.channelEpoch, 2, 1LL << 40, "f");
        h.publisher->requestLockReply(h.last().token, QJsonObject { { "lease", 6.0 }, { "count", 2.0 }, { "total_bytes", 300.0 } });
        h.publisher->requestData(h.last().token, PublisherHarness::manifest(PublisherHarness::sampleFiles()), true);
        QCOMPARE(h.outcomes.last().ackStatus, QString(Error::BadRequest));

        h.publishError = "budget";
        h.publish(3, 7, PublisherHarness::sampleFiles());
        QCOMPARE(h.outcomes.last().ackStatus, QString(Error::IoError));
        h.publishError.clear();

        h.resolveOk = false;
        h.publish(4, 8, PublisherHarness::sampleFiles());
        QCOMPARE(h.outcomes.last().ackStatus, QString(Error::IoError));
        h.resolveOk = true;

        h.publisher->publishGeneration(1, h.channelEpoch, 5, 1LL << 40, "f");
        h.publisher->requestError(h.last().token, Error::NotPermitted);
        QCOMPARE(h.outcomes.last().ackStatus, QString(Error::NotPermitted));

        // No ACK to a channel the generation was not announced on
        h.publisher->publishGeneration(1, h.channelEpoch, 6, 1LL << 40, "f");
        h.channelEpoch = 2;
        h.publisher->requestError(h.last().token, Error::IoError);
        QVERIFY(h.outcomes.last().ackStatus.isEmpty());

        // Published: no failure status
        h.channelEpoch = 1;
        QVERIFY(!h.publish(7, 9, PublisherHarness::sampleFiles()).isEmpty());
        QVERIFY(h.outcomes.last().ackStatus.isEmpty());
    }

    void publisherKeepsInstalledPublicationsWhenReinstallFails()
    {
        PublisherHarness h;
        QString id = h.publish(1, 1, PublisherHarness::sampleFiles());
        h.publisher->installed(id, 10);
        h.publisher->channelClosed();
        h.channelEpoch = 2;
        h.hostHasFiles = false;

        // The reconnect binds it again, and the worker could not install it this time
        QCOMPARE(h.publish(1, 2, PublisherHarness::sampleFiles()), id);
        h.publisher->notInstalled(id);
        QVERIFY(h.retired.isEmpty());
        QVERIFY(h.publisher->hasPublication(id));
    }

    void publisherRebindsAgainAfterASecondExpiry()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        for (qint64 lease : { 12, 13 }) {
            h.publisher->writeContents(lease, id, 0);
            h.publisher->requestError(h.last().token, Error::UnknownLease);
            QCOMPARE(h.last().type, quint16(MsgLock));
            h.answerLockAndList(lease, PublisherHarness::sampleFiles());
            QVERIFY(h.publisher->isBound(id));
            QCOMPARE(h.last().request.value("lease").toInteger(), lease);
            h.publisher->requestData(h.last().token, QByteArray(100, 'x'), true);
            QCOMPARE(h.replies.value(lease, "<none>"), QString());
        }
    }

    void publisherFetchesAgainWhenTheExtensionLostItsCopies()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        h.publisher->stored(id);
        QCOMPARE(h.unlocked, QList<qint64>({ 9 }));

        // After an extension restart the copies are gone: the publication needs the host again
        ProviderPublisher::HeldPublication held;
        held.id = id;
        h.publisher->attached({ held });
        QCOMPARE(h.last().type, quint16(MsgLock));
        h.answerLockAndList(15, PublisherHarness::sampleFiles());
        QVERIFY(h.publisher->isBound(id));
        QCOMPARE(h.publisher->leasedCount(), 1);
    }

    void publisherFetchesAgainAfterARebindThenLostCopies()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        h.publisher->writeContents(1, id, 0);
        h.publisher->requestError(h.last().token, Error::UnknownLease);
        h.answerLockAndList(12, PublisherHarness::sampleFiles());
        h.publisher->requestData(h.last().token, QByteArray(100, 'x'), true);
        h.publisher->stored(id);

        ProviderPublisher::HeldPublication held;
        held.id = id;
        int count = h.sent.size();
        h.publisher->attached({ held });
        QCOMPARE(h.sent.size(), count + 1);
        QCOMPARE(h.last().type, quint16(MsgLock));
        QCOMPARE(h.last().request.value("generation").toInteger(), 1);
    }

    void publisherStopReleasesEveryLeaseOnce()
    {
        PublisherHarness h;
        QString a = h.publish(1, 9, PublisherHarness::sampleFiles());
        h.publisher->writeContents(1, a, 0); // a fetch on lease 9
        h.publisher->stop();
        QCOMPARE(h.unlocked, QList<qint64>({ 9 }));
    }

    void publisherStopReleasesARebindInProgress()
    {
        PublisherHarness h;
        QString id = h.publish(1, 9, PublisherHarness::sampleFiles());
        h.publisher->writeContents(1, id, 0);
        h.publisher->requestError(h.last().token, Error::UnknownLease);
        h.publisher->requestLockReply(h.last().token, QJsonObject { { "lease", 21.0 }, { "count", 3.0 }, { "total_bytes", 300.0 } });
        QCOMPARE(h.last().type, quint16(MsgGetFileList));
        h.publisher->stop();
        QVERIFY(h.unlocked.contains(21));
    }

    void publisherStopWithdrawsEverything()
    {
        PublisherHarness h;
        QString a = h.publish(1, 1, PublisherHarness::sampleFiles());
        h.publisher->writeContents(1, a, 0);
        h.publisher->stop();
        QCOMPARE(h.withdrawn, QStringList({ a }));
        QCOMPARE(h.unlocked, QList<qint64>({ 1 }));
        QCOMPARE(h.replies.value(1), QString(ProviderPublisher::k_ReplyUnreachable));
        h.publisher->writeContents(2, a, 0);
        QCOMPARE(h.replies.value(2), QString(ProviderPublisher::k_ReplyUnreachable));
    }
    // File Provider catalogue

    void providerTreeItems()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 100);
        QCOMPARE(QString::fromStdString(tree.publish("pub1", "c1", "2026-10-17 10.00.00", sampleEntries(), 200)), QString());

        QCOMPARE(allChildren(tree, FP::k_RootId), QStringList({ "p:pub1" }));
        QCOMPARE(allChildren(tree, "p:pub1"), QStringList({ "c:c1" }));
        QCOMPARE(allChildren(tree, "c:c1"), QStringList({ "e:c1:0", "e:c1:1" }));
        QCOMPARE(allChildren(tree, "e:c1:1"), QStringList({ "e:c1:2", "e:c1:3" }));
        QCOMPARE(allChildren(tree, "e:c1:3"), QStringList({ "e:c1:4" }));
        QCOMPARE(allChildren(tree, "e:c1:0"), QStringList({ "<not a container>" }));

        FP::ItemInfo publisher = *tree.item("p:pub1");
        QCOMPARE(QString::fromStdString(publisher.filename), QString("Ally"));
        QCOMPARE(QString::fromStdString(publisher.parentId), QString(FP::k_RootId));
        QCOMPARE(publisher.childCount, 1);

        FP::ItemInfo folder = *tree.item("c:c1");
        QCOMPARE(QString::fromStdString(folder.filename), QString("2026-10-17 10.00.00"));
        QCOMPARE(QString::fromStdString(folder.parentId), QString("p:pub1"));
        QCOMPARE(folder.mtime, 200);

        FP::ItemInfo file = *tree.item("e:c1:4");
        QCOMPARE(QString::fromStdString(file.filename), QString("c.bin"));
        QCOMPARE(QString::fromStdString(file.parentId), QString("e:c1:3"));
        QVERIFY(!file.dir);
        QCOMPARE(file.size, 9);
        QCOMPARE(file.mtime, 1700000000);
        QCOMPARE(QString::fromStdString(file.publicationId), QString("c1"));
        QCOMPARE(file.entryIndex, 4);

        FP::ItemInfo dir = *tree.item("e:c1:1");
        QVERIFY(dir.dir);
        QCOMPARE(dir.size, 0);
        QCOMPARE(dir.childCount, 2);
        QVERIFY(dir.version != file.version);

        QVERIFY(!tree.item("e:c1:5"));
        QVERIFY(!tree.item("e:c2:0"));
        QVERIFY(!tree.item("x"));
    }

    void providerTreeValidation()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        QCOMPARE(tree.publish("nobody", "c0", "f", sampleEntries(), 0), std::string("unknown_publisher"));
        QCOMPARE(tree.publish("pub1", "c0", "f", {}, 0), std::string("empty"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("../x") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("/x") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("a\tb") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("a:b") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("a//b") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry(std::string(256, 'a')) }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("\xff") }, 0), std::string("invalid_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("A.txt"), fileEntry("a.TXT") }, 0), std::string("duplicate_path"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("d/x") }, 0), std::string("parent_missing"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("d/x"), dirEntry("d") }, 0), std::string("parent_missing"));
        QCOMPARE(tree.publish("pub1", "c0", "f", { fileEntry("d"), fileEntry("d/x") }, 0), std::string("parent_missing"));
        QCOMPARE(tree.publish("pub1", "c:0", "f", sampleEntries(), 0), std::string("invalid_id"));

        std::vector<FP::Entry> wide;
        for (int i = 0; i < 1001; i++) {
            wide.push_back(fileEntry("f" + std::to_string(i)));
        }
        QCOMPARE(tree.publish("pub1", "c0", "f", wide, 0), std::string("too_many_top_level_entries"));
        wide.pop_back();
        QCOMPARE(tree.publish("pub1", "c0", "f", wide, 0), std::string());

        // The same id again: idempotent with the same entries, refused with others
        QCOMPARE(tree.publish("pub1", "c0", "f", wide, 0), std::string());
        QCOMPARE(tree.publish("pub1", "c0", "f", sampleEntries(), 0), std::string("exists"));
        QCOMPARE(tree.publicationsOf("pub1").size(), size_t(1));
    }

    void providerTreeBudgets()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "A", 0);
        tree.addPublisher("pub2", "B", 0);
        for (size_t i = 0; i < FP::k_MaxPublicationsPerPublisher; i++) {
            QCOMPARE(tree.publish("pub1", "c" + std::to_string(i), "f", { fileEntry("x") }, 0), std::string());
        }
        QCOMPARE(tree.publish("pub1", "over", "f", { fileEntry("x") }, 0), std::string("budget"));
        tree.withdraw("c0");
        QCOMPARE(tree.publish("pub1", "over", "f", { fileEntry("x") }, 0), std::string());

        // Entries per publisher, then across publishers
        auto big = [](size_t count) {
            std::vector<FP::Entry> entries = { dirEntry("d") };
            for (size_t i = 1; i < count; i++) {
                entries.push_back(fileEntry("d/f" + std::to_string(i)));
            }
            return entries;
        };
        QCOMPARE(tree.publish("pub2", "b1", "f", big(100000), 0), std::string());
        QCOMPARE(tree.publish("pub2", "b2", "f", big(50001), 0), std::string("budget"));
        QCOMPARE(tree.publish("pub2", "b2", "f", big(50000 - 32), 0), std::string());
        tree.addPublisher("pub3", "C", 0);
        QCOMPARE(tree.totalEntries(), size_t(150000));
        QCOMPARE(tree.publish("pub3", "x1", "f", big(100001), 0), std::string("too_many_entries"));
        QCOMPARE(tree.publish("pub3", "x1", "f", big(100000), 0), std::string());
        QCOMPARE(tree.totalEntries(), FP::k_MaxEntriesTotal);
        QCOMPARE(tree.publish("pub3", "x2", "f", { fileEntry("x") }, 0), std::string("budget"));
    }

    void providerTreeUniqueNames()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        tree.addPublisher("pub2", "ally", 0);
        tree.addPublisher("pub3", "Ally", 0);
        tree.addPublisher("pub4", "a/b:c\nd", 0);
        tree.addPublisher("pub5", "", 0);
        QCOMPARE(QString::fromStdString(tree.item("p:pub1")->filename), QString("Ally"));
        QCOMPARE(QString::fromStdString(tree.item("p:pub2")->filename), QString("ally (2)"));
        QCOMPARE(QString::fromStdString(tree.item("p:pub3")->filename), QString("Ally (3)"));
        QCOMPARE(QString::fromStdString(tree.item("p:pub4")->filename), QString("a_b_c_d"));
        QCOMPARE(QString::fromStdString(tree.item("p:pub5")->filename), QString("Host"));

        // Long names keep the counter within the segment limit without splitting a character
        std::string longName;
        for (int i = 0; i < 100; i++) {
            longName += "\xc3\xa9"; // é
        }
        tree.addPublisher("pub6", longName, 0);
        tree.addPublisher("pub7", longName, 0);
        std::string second = tree.item("p:pub7")->filename;
        QVERIFY(second.size() <= 255);
        QVERIFY(QString::fromStdString(second).endsWith(" (2)"));
        QVERIFY(QString::fromStdString(second).toStdString() == second);

        tree.publish("pub1", "c1", "2026-10-17 10.00.00", sampleEntries(), 0);
        tree.publish("pub1", "c2", "2026-10-17 10.00.00", sampleEntries(), 0);
        QCOMPARE(QString::fromStdString(tree.item("c:c2")->filename), QString("2026-10-17 10.00.00 (2)"));
    }

    void providerTreePagingAndWorkingSet()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        std::vector<FP::Entry> entries = { dirEntry("big"), fileEntry("top.txt") };
        for (int i = 0; i < 99998; i++) {
            entries.push_back(fileEntry("big/f" + std::to_string(i)));
        }
        QCOMPARE(tree.publish("pub1", "c1", "f", entries, 0), std::string());

        QStringList children = allChildren(tree, "e:c1:0");
        QCOMPARE(children.size(), 99998);
        QCOMPARE(QSet<QString>(children.begin(), children.end()).size(), 99998);

        FP::Page first;
        QVERIFY(tree.children("e:c1:0", "", &first));
        QCOMPARE(first.items.size(), FP::k_PageSize);
        QCOMPARE(QString::fromStdString(first.nextCursor), QString("500"));

        // Only the folders and top-level items until the system lists the big folder
        QCOMPARE(allWorkingSet(tree), QStringList({ "p:pub1", "c:c1", "e:c1:0", "e:c1:1" }));
        tree.noteEnumerated("e:c1:0");
        QStringList workingSet = allWorkingSet(tree);
        QCOMPARE(workingSet.size(), 100002);
        QCOMPARE(QSet<QString>(workingSet.begin(), workingSet.end()).size(), 100002);

        // Enumerating a file or an unknown container changes nothing
        tree.noteEnumerated("e:c1:1");
        tree.noteEnumerated("e:zz:0");
        QCOMPARE(allWorkingSet(tree).size(), 100002);
    }

    void providerTreeChangeLog()
    {
        FP::Tree tree("i1", lowerFold);
        std::string start = tree.currentAnchor();
        tree.addPublisher("pub1", "Ally", 0);
        tree.publish("pub1", "c1", "f", sampleEntries(), 0);

        FP::Changes changes = tree.changesSince(start);
        QVERIFY(!changes.expired);
        QStringList updated;
        for (const FP::ItemInfo& info : changes.updated) {
            updated.append(QString::fromStdString(info.id));
        }
        QCOMPARE(updated, QStringList({ "p:pub1", "c:c1", "e:c1:0", "e:c1:1" }));
        QVERIFY(changes.deleted.empty());
        QCOMPARE(changes.anchor, tree.currentAnchor());
        QVERIFY(!changes.moreComing);

        // Removal reports what the system can know, including enumerated children
        std::string beforeRemoval = tree.currentAnchor();
        tree.noteEnumerated("e:c1:1");
        tree.withdraw("c1");
        changes = tree.changesSince(beforeRemoval);
        QStringList deleted;
        for (const std::string& id : changes.deleted) {
            deleted.append(QString::fromStdString(id));
        }
        QCOMPARE(deleted, QStringList({ "e:c1:0", "e:c1:1", "e:c1:2", "e:c1:3", "c:c1" }));

        // Anchors from another instance, from the future or past the retained history expire
        QVERIFY(tree.changesSince("i0:0").expired);
        QVERIFY(tree.changesSince("i1:999").expired);
        QVERIFY(tree.changesSince("garbage").expired);
        std::string old = tree.currentAnchor();
        std::vector<FP::Entry> wide;
        for (int i = 0; i < 1000; i++) {
            wide.push_back(fileEntry("f" + std::to_string(i)));
        }
        for (int round = 0; round < 6; round++) {
            tree.publish("pub1", "w" + std::to_string(round), "f", wide, 0);
            tree.withdraw("w" + std::to_string(round));
        }
        QVERIFY(tree.changesSince(old).expired);

        // A recent anchor pages through the changes
        std::string recent = tree.currentAnchor();
        tree.publish("pub1", "w9", "f", wide, 0);
        changes = tree.changesSince(recent);
        QVERIFY(!changes.expired);
        QVERIFY(changes.moreComing);
        QCOMPARE(changes.updated.size(), FP::k_PageSize);
        changes = tree.changesSince(changes.anchor);
        changes = tree.changesSince(changes.anchor);
        QVERIFY(!changes.moreComing);
        QCOMPARE(changes.anchor, tree.currentAnchor());
    }

    void providerTreeRetireTouchStore()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        tree.publish("pub1", "c1", "f", sampleEntries(), 0);
        tree.publish("pub1", "c2", "g", sampleEntries(), 0);
        tree.publish("pub1", "c3", "h", { dirEntry("only") }, 0);

        QVERIFY(!tree.retire("c1", true));
        QVERIFY(tree.hasPublication("c1"));
        QVERIFY(tree.touch("c1"));
        QVERIFY(!tree.touch("c1"));
        QVERIFY(!tree.retire("c1", false));
        QVERIFY(tree.retire("c2", false));
        QVERIFY(!tree.hasPublication("c2"));
        QVERIFY(tree.retire("c2", false));
        tree.withdraw("c1");
        QVERIFY(!tree.hasPublication("c1"));

        tree.publish("pub1", "c4", "f", sampleEntries(), 0);
        QVERIFY(!tree.markStored("c4", 1)); // a directory
        QVERIFY(!tree.markStored("c4", 0));
        QVERIFY(!tree.markStored("c4", 0));
        QVERIFY(!tree.markStored("c4", 2));
        QVERIFY(!tree.isFullyStored("c4"));
        QVERIFY(tree.markStored("c4", 4));
        QVERIFY(tree.isFullyStored("c4"));
        tree.clearStored("c4", 2);
        QVERIFY(!tree.isStored("c4", 2));
        QVERIFY(!tree.isFullyStored("c4"));
        QVERIFY(tree.isFullyStored("c3"));

        // Restoring a deleted item reports it changed under a new version
        std::string anchor = tree.currentAnchor();
        std::string before = tree.item("e:c4:2")->version;
        QVERIFY(tree.restore("e:c4:2"));
        QVERIFY(tree.item("e:c4:2")->version != before);
        FP::Changes changes = tree.changesSince(anchor);
        QCOMPARE(changes.updated.size(), size_t(1));
        QCOMPARE(QString::fromStdString(changes.updated[0].id), QString("e:c4:2"));
        QVERIFY(!tree.restore("e:c4:99"));
        FP::Tree reloaded("i2", lowerFold);
        QVERIFY(reloaded.parse(tree.serialize()));
        QCOMPARE(reloaded.item("e:c4:2")->version, tree.item("e:c4:2")->version);

        tree.removePublisher("pub1");
        QVERIFY(!tree.hasPublisher("pub1"));
        QVERIFY(!tree.hasPublication("c4"));
        QCOMPARE(allChildren(tree, FP::k_RootId), QStringList());
    }

    void providerTreeRestoresAfterTheDeletion()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        tree.publish("pub1", "c1", "f", sampleEntries(), 0);
        std::string anchor = tree.currentAnchor();
        std::string before = tree.item("e:c1:1")->version;
        const int64_t t = 1000000;

        // Marked while its deletion is being answered: nothing is reported, whatever the time
        QVERIFY(tree.markRestorePending("e:c1:1"));
        QVERIFY(!tree.markRestorePending("e:c1:9"));
        QVERIFY(!tree.restoreDue(t + 100000, 5000));
        QVERIFY(tree.changesSince(anchor).updated.empty());
        QCOMPARE(tree.nextRestoreDue(), 0);

        // Another deletion armed meanwhile does not bring the unarmed one along
        QVERIFY(tree.markRestorePending("e:c1:3"));
        tree.armRestore("e:c1:3", t + 1000);
        QVERIFY(!tree.restoreDue(t + 999, 5000));
        QVERIFY(tree.restoreDue(t + 1000, 5000));
        FP::Changes changes = tree.changesSince(anchor);
        QCOMPARE(changes.updated.size(), size_t(1));
        QCOMPARE(QString::fromStdString(changes.updated[0].id), QString("e:c1:3"));
        QCOMPARE(tree.nextRestoreDue(), t + 6000);

        // Stopped after the first report: the follow-up comes after a restart
        FP::Tree restarted("i2", lowerFold);
        QVERIFY(restarted.parse(tree.serialize()));
        std::string afterFirst = restarted.currentAnchor();
        QVERIFY(!restarted.restoreDue(t + 5999, 5000));
        QVERIFY(restarted.restoreDue(t + 6000, 5000));
        changes = restarted.changesSince(afterFirst);
        QCOMPARE(changes.updated.size(), size_t(1));
        QCOMPARE(QString::fromStdString(changes.updated[0].id), QString("e:c1:3"));

        // Stopped while a deletion was being answered: armed on start, then reported twice
        restarted.armUnarmedRestores(t + 7000);
        QVERIFY(restarted.restoreDue(t + 7000, 5000));
        QVERIFY(restarted.item("e:c1:1")->version != before);
        QVERIFY(restarted.restoreDue(t + 12000, 5000));
        QVERIFY(!restarted.restoreDue(t + 100000, 5000));
        QCOMPARE(restarted.nextRestoreDue(), 0);

        // A pending restore of an item withdrawn meanwhile is dropped
        tree.withdraw("c1");
        tree.restoreDue(t + 100000, 5000);
        QCOMPARE(tree.nextRestoreDue(), 0);
    }

    void providerTreeKeepsTheLastChangeOfAnItem()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        std::string anchor = tree.currentAnchor();

        // A publisher that ended empty and came back under the same id, then published
        tree.removePublisher("pub1");
        FP::Tree reloaded("i1", lowerFold);
        QVERIFY(reloaded.parse(tree.serialize()));
        reloaded.addPublisher("pub1", "Ally", 1);
        reloaded.publish("pub1", "c1", "f", sampleEntries(), 1);

        FP::Changes changes = reloaded.changesSince(anchor);
        QVERIFY(!changes.expired);
        QVERIFY(changes.deleted.empty());
        QStringList updated;
        for (const FP::ItemInfo& info : changes.updated) {
            updated.append(QString::fromStdString(info.id));
        }
        QCOMPARE(updated, QStringList({ "p:pub1", "c:c1", "e:c1:0", "e:c1:1" }));

        // And the other way round: created, then removed, within one batch
        std::string later = reloaded.currentAnchor();
        reloaded.publish("pub1", "c2", "g", sampleEntries(), 2);
        reloaded.withdraw("c2");
        changes = reloaded.changesSince(later);
        QVERIFY(changes.updated.empty());
        QCOMPARE(changes.deleted.size(), size_t(3));
    }

    void providerTreeNeverReusesPublicationNumbers()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        tree.publish("pub1", "c1", "f", sampleEntries(), 0);
        tree.publish("pub1", "c2", "g", sampleEntries(), 0);
        tree.noteEnumerated("e:c2:1");
        FP::Page first;
        tree.workingSet("", &first);
        tree.withdraw("c2");

        // A restart, then a new publication: a cursor into the removed one (number 2) still
        // lists the new one from its start, folder included
        FP::Tree reloaded("i2", lowerFold);
        QVERIFY(reloaded.parse(tree.serialize()));
        reloaded.publish("pub1", "c3", "h", sampleEntries(), 0);
        FP::Page page;
        reloaded.workingSet("2:3", &page);
        QStringList ids;
        for (const FP::ItemInfo& info : page.items) {
            ids.append(QString::fromStdString(info.id));
        }
        QCOMPARE(ids, QStringList({ "c:c3", "e:c3:0", "e:c3:1" }));
    }

    void providerTreeRestartsTheRestoreOfAnItemDeletedAgain()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 0);
        tree.publish("pub1", "c1", "f", sampleEntries(), 0);
        const int64_t t = 1000000;

        // Deleted, reported once, and deleted again before the follow-up: the new deletion
        // starts over (nothing until it is armed, then two reports)
        tree.markRestorePending("e:c1:0");
        tree.armRestore("e:c1:0", t + 1000);
        QVERIFY(tree.restoreDue(t + 1000, 5000));
        QVERIFY(tree.markRestorePending("e:c1:0"));
        QCOMPARE(tree.nextRestoreDue(), 0);
        QVERIFY(!tree.restoreDue(t + 6000, 5000));
        tree.armRestore("e:c1:0", t + 7000);
        QVERIFY(tree.restoreDue(t + 7000, 5000));
        QVERIFY(tree.restoreDue(t + 12000, 5000));
        QCOMPARE(tree.nextRestoreDue(), 0);
    }

    void providerTreePersistence()
    {
        FP::Tree tree("i1", lowerFold);
        tree.addPublisher("pub1", "Ally", 10);
        tree.addPublisher("pub2", "Desk", 11);
        tree.publish("pub1", "c1", "first", sampleEntries(), 20);
        tree.publish("pub2", "d1", "other", { fileEntry("x.txt", 3) }, 21);
        tree.publish("pub1", "c2", "second", sampleEntries(), 22);
        tree.touch("c2");
        tree.markStored("c2", 0);
        tree.noteEnumerated("e:c2:1");
        std::string anchor = tree.currentAnchor();

        FP::Tree loaded("i2", lowerFold);
        QVERIFY(loaded.parse(tree.serialize()));
        QCOMPARE(loaded.serialize(), tree.serialize());
        QCOMPARE(loaded.publicationsOf("pub1"), std::vector<std::string>({ "c1", "c2" }));
        QVERIFY(loaded.isTouched("c2"));
        QVERIFY(!loaded.isTouched("c1"));
        QVERIFY(loaded.isStored("c2", 0));
        QVERIFY(!loaded.isStored("c2", 2));
        QCOMPARE(allWorkingSet(loaded), allWorkingSet(tree));
        QCOMPARE(QString::fromStdString(loaded.item("c:c2")->filename), QString("second"));
        QCOMPARE(loaded.item("c:c2")->mtime, 22);

        // Every anchor the system held before the restart stays valid
        FP::Changes resumed = loaded.changesSince(anchor);
        QVERIFY(!resumed.expired);
        QVERIFY(resumed.updated.empty() && resumed.deleted.empty());
        QCOMPARE(loaded.currentAnchor(), anchor);
        FP::Changes fromStart = loaded.changesSince("i1:0");
        QVERIFY(!fromStart.expired);
        QCOMPARE(fromStart.updated.size(), tree.changesSince("i1:0").updated.size());
        QVERIFY(loaded.changesSince("i0:0").expired);
        loaded.withdraw("c1");
        resumed = loaded.changesSince(anchor);
        QVERIFY(!resumed.expired);
        QCOMPARE(resumed.deleted.size(), size_t(3)); // its two top-level entries and its folder
        QVERIFY(loaded.publish("pub1", "c1", "first", sampleEntries(), 20).empty());

        // New publications continue the order (c1 was published again above)
        loaded.publish("pub1", "c3", "third", sampleEntries(), 30);
        QCOMPARE(loaded.publicationsOf("pub1"), std::vector<std::string>({ "c2", "c1", "c3" }));

        FP::Tree broken("i3", lowerFold);
        std::string data = tree.serialize();
        QVERIFY(!broken.parse(data + "E\t0\t1\t1\t0\t../escape\n"));
        QVERIFY(allChildren(broken, FP::k_RootId).isEmpty());
        QVERIFY(!broken.parse("something else"));
        QVERIFY(!broken.parse(data.substr(0, data.size() / 2) + "\nZ\n"));
    }
    // Wire codec

    void frameRoundTrip()
    {
        QByteArray bytes = encodeFrame(MsgData, k_FlagEnd, 7, "hello");
        QCOMPARE(bytes.size(), k_HeaderSize + 5);
        QList<Frame> frames = decodeAll(bytes);
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgData));
        QVERIFY(frames[0].isEnd());
        QCOMPARE(frames[0].streamId, 7u);
        QCOMPARE(frames[0].payload, QByteArray("hello"));
    }

    void decoderHandlesPartialInput()
    {
        QByteArray bytes = encodeJsonFrame(MsgPing, 0, 0, QJsonObject { { "nonce", 3 } }) + encodeFrame(MsgData, 0, 1, "");
        FrameDecoder decoder;
        Frame frame;
        int frames = 0;
        for (char c : bytes) {
            decoder.append(QByteArray(1, c));
            while (decoder.next(&frame) == FrameDecoder::FrameReady) {
                frames++;
            }
        }
        QCOMPARE(frames, 2);
    }

    void decoderRejectsBadLengths()
    {
        QByteArray tooShort(12, '\0');
        tooShort[0] = 7;
        FrameDecoder a;
        a.append(tooShort);
        Frame frame;
        QCOMPARE(a.next(&frame), FrameDecoder::Invalid);

        QByteArray tooLong(12, '\0');
        quint32 length = 8 + k_MaxPayload + 1;
        qToLittleEndian(length, reinterpret_cast<uchar*>(tooLong.data()));
        FrameDecoder b;
        b.append(tooLong);
        QCOMPARE(b.next(&frame), FrameDecoder::Invalid);
    }

    void integersAreStrict()
    {
        qint64 v;
        QVERIFY(readUInt(QJsonObject { { "n", 42 } }, "n", &v) && v == 42);
        QVERIFY(readUInt(QJsonObject { { "n", 0 } }, "n", &v) && v == 0);
        QVERIFY(!readUInt(QJsonObject { { "n", 1.5 } }, "n", &v));
        QVERIFY(!readUInt(QJsonObject { { "n", -1 } }, "n", &v));
        QVERIFY(!readUInt(QJsonObject { { "n", "5" } }, "n", &v));
        QVERIFY(!readUInt(QJsonObject { { "n", 9007199254740993.0 } }, "n", &v));
        QVERIFY(!readUInt(QJsonObject(), "n", &v));
        QVERIFY(readOptionalUInt(QJsonObject(), "n", 9, &v) && v == 9);
        bool b;
        QVERIFY(readOptionalBool(QJsonObject(), "b", false, &b) && !b);
        QVERIFY(!readOptionalBool(QJsonObject { { "b", 1 } }, "b", false, &b));
    }

    void manifestEntryRoundTrip()
    {
        ManifestEntry entry;
        entry.index = 3;
        entry.path = "dir/fé #%.txt";
        entry.size = 12;
        entry.mtime = 1700000000;
        QByteArray line = encodeManifestEntry(entry);
        QVERIFY(line.endsWith('\n'));
        ManifestEntry parsed;
        QVERIFY(parseManifestEntry(line.trimmed(), &parsed));
        QCOMPARE(parsed.index, 3);

        // Files from before 1970 have negative mtimes
        ManifestEntry old;
        QVERIFY(parseManifestEntry("{\"index\":0,\"path\":\"x\",\"size\":1,\"mtime\":-86400,\"dir\":false}", &old));
        QCOMPARE(old.mtime, -86400);
        QVERIFY(!parseManifestEntry("{\"index\":0,\"path\":\"x\",\"size\":1,\"mtime\":1.5}", &old));
        QCOMPARE(parsed.path, entry.path);
        QCOMPARE(parsed.size, 12);
        QVERIFY(!parsed.dir);
    }

    void helloLeavesOutClientToHostWhenReadsDenied()
    {
        QJsonObject allowed = buildHello(true, true, true, false, 1, 2);
        QVERIFY(allowed["policy"].toObject()["client_to_host"].toBool());
        QJsonObject denied = buildHello(true, true, true, true, 1, 2);
        QVERIFY(!denied["policy"].toObject()["client_to_host"].toBool());
        QVERIFY(denied["policy"].toObject()["host_to_client"].toBool());
        QCOMPARE(denied["limits"].toObject()["max_item_size"].toInt(), 1);
    }

    void focusGainRules()
    {
        // The Mac clipboard changed in the background: it goes to the host
        QCOMPARE(focusGainAction(7, 5, true, true, true), FocusAction::AnnounceClient);
        // Unchanged Mac clipboard and a host announcement made in the background: install it
        QCOMPARE(focusGainAction(5, 5, true, true, true), FocusAction::InstallHost);
        QCOMPARE(focusGainAction(5, 5, true, true, false), FocusAction::None);
        // Nothing synced yet counts as changed
        QCOMPARE(focusGainAction(5, -1, true, true, false), FocusAction::AnnounceClient);
        QCOMPARE(focusGainAction(7, 5, false, true, true), FocusAction::InstallHost);
        QCOMPARE(focusGainAction(7, 5, false, false, true), FocusAction::None);
    }

    // Channel engine

    void upgradeRequestThenHello()
    {
        Recorder recorder;
        ChannelEngine engine(&recorder, "10.0.0.2:47984", defaultHello());
        engine.start(0);
        QByteArray request = engine.takeOutput(1 << 20, 0);
        QVERIFY(request.startsWith("GET /clipboard HTTP/1.1\r\n"));
        QVERIFY(request.contains("\r\nHost: 10.0.0.2:47984\r\n"));
        QVERIFY(request.contains("\r\nConnection: Upgrade\r\n"));
        QVERIFY(request.contains("\r\nUpgrade: sunshine-clipboard\r\n"));
        QVERIFY(request.contains("\r\nSunshine-Clipboard-Version: 1\r\n"));
        QVERIFY(request.endsWith("\r\n\r\n"));
        QVERIFY(!request.contains("Content-Length"));

        // Nothing more until the 101
        QVERIFY(!engine.hasOutput());

        // The 101 and the HELLO_REPLY arrive in one read
        engine.feed(upgradeOk() + helloReply(true), 5);
        QVERIFY(recorder.opened);
        QVERIFY(recorder.reply.hostClipboard);
        QList<Frame> frames = decodeAll(engine.takeOutput(1 << 20, 5));
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgHello));
        QCOMPARE(json(frames[0])["version"].toInt(), 1);
    }

    void helloReplyIsIntersected()
    {
        Recorder recorder;
        QJsonObject hello = buildHello(true, false, true, false, 500, 9000);
        ChannelEngine engine(&recorder, "h:1", hello);
        engine.start(0);
        engine.feed(upgradeOk() + helloReply(), 0);
        QVERIFY(recorder.opened);
        QVERIFY(recorder.reply.hostToClient);
        QVERIFY(!recorder.reply.clientToHost);
        QCOMPARE(recorder.reply.maxItemSize, 500);
        QCOMPARE(recorder.reply.maxTransferSize, 5000);
    }

    void refusedUpgradeReportsStatus()
    {
        Recorder recorder;
        ChannelEngine engine(&recorder, "h:1", defaultHello());
        engine.start(0);
        engine.feed("HTTP/1.1 409 Conflict\r\nContent-Length: 0\r\n\r\n", 0);
        QVERIFY(recorder.closed);
        QCOMPARE(recorder.httpStatus, 409);

        QCOMPARE(ChannelEngine::conflictRetryDelayMs(0), 500);
        QCOMPARE(ChannelEngine::conflictRetryDelayMs(1), 1000);
        QCOMPARE(ChannelEngine::conflictRetryDelayMs(2), 2000);
        QCOMPARE(ChannelEngine::conflictRetryDelayMs(3), 4000);
        QCOMPARE(ChannelEngine::conflictRetryDelayMs(4), 4000);
        QCOMPARE(ChannelEngine::conflictRetryDelayMs(5), -1);
    }

    void gameStreamRefusalCarriesItsXmlStatus()
    {
        Recorder recorder;
        ChannelEngine engine(&recorder, "h:1", defaultHello());
        engine.start(0);
        QByteArray body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                          "<root status_code=\"401\" status_message=\"The client is not authorized. Certificate verification failed.\"/>";
        QByteArray response = "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;

        // The body arrives after the header
        engine.feed(response.left(response.size() - 20), 0);
        QVERIFY(!recorder.closed);
        engine.feed(response.right(20), 0);
        QVERIFY(recorder.closed);
        QCOMPARE(recorder.httpStatus, 401);
    }

    void helloReplyMustComeFirst()
    {
        Recorder recorder;
        ChannelEngine engine(&recorder, "h:1", defaultHello());
        engine.start(0);
        engine.takeOutput(1 << 20, 0);
        engine.feed(upgradeOk() + hostFrame(MsgAnnounce, 0, QJsonObject { { "generation", 1 }, { "formats", QJsonArray() } }), 0);
        QVERIFY(recorder.closed);
        QList<Frame> frames = decodeAll(engine.takeOutput(1 << 20, 0));
        QCOMPARE(frames.last().type, quint16(MsgError));
        QCOMPARE(frames.last().streamId, 0u);
        QCOMPARE(json(frames.last())["code"].toString(), QString(Error::BadRequest));
    }

    void dataBeforeHelloReplyIsFatal()
    {
        Recorder recorder;
        ChannelEngine engine(&recorder, "h:1", defaultHello());
        engine.start(0);
        engine.feed(upgradeOk() + encodeFrame(MsgData, 0, 2, "x"), 0);
        QVERIFY(recorder.closed);
    }

    void channelMessagesMustUseStreamZero()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgAnnounceAck, 1, QJsonObject { { "generation", 1 }, { "status", k_AckInstalled } }), e.now);
        QVERIFY(e.recorder.closed);
        QVERIFY(e.recorder.acks.isEmpty());
    }

    void mistypedHelloReplyIsFatal()
    {
        for (const QJsonObject& reply : { QJsonObject { { "version", 1 }, { "limits", "big" } },
                                          QJsonObject { { "version", 1 }, { "policy", QJsonArray() } },
                                          QJsonObject { { "version", 1 }, { "formats", QJsonArray { 1 } } },
                                          QJsonObject { { "version", 1 }, { "formats", "text" } } }) {
            Recorder recorder;
            ChannelEngine engine(&recorder, "h:1", defaultHello());
            engine.start(0);
            engine.feed(upgradeOk() + hostFrame(MsgHelloReply, 0, reply), 0);
            QVERIFY(recorder.closed);
            QVERIFY(!recorder.opened);
        }
    }

    void hostStreamIdsMayArriveOutOfOrder()
    {
        OpenEngine e;
        for (quint32 id : { 2u, 6u, 4u, 8u }) {
            e.engine.feed(hostFrame(MsgGet, id, QJsonObject()), e.now);
            e.engine.respondError(id, Error::IoError);
        }
        QVERIFY(!e.recorder.closed);
        e.engine.feed(hostFrame(MsgGet, 6, QJsonObject()), e.now);
        QVERIFY(e.recorder.closed);
    }

    void pingIsAnswered()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgPing, 0, QJsonObject { { "nonce", 7 } }), e.now);
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgPong));
        QCOMPARE(json(frames[0])["nonce"].toInt(), 7);
    }

    void pingSentAndIdleTimeout()
    {
        OpenEngine e;
        e.now += k_PingIntervalMs;
        e.engine.tick(e.now);
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgPing));
        QVERIFY(!e.recorder.closed);

        e.now += k_IdleTimeoutMs;
        e.engine.tick(e.now);
        QVERIFY(e.recorder.closed);
    }

    void announceValidation()
    {
        OpenEngine e;
        QJsonArray formats;
        for (int i = 0; i < k_MaxAnnounceFormats + 1; i++) {
            formats.append(QJsonObject { { "mime", QString("x/%1").arg(i) } });
        }
        e.engine.feed(hostFrame(MsgAnnounce, 0, QJsonObject { { "generation", 3 }, { "formats", formats } }), e.now);
        QVERIFY(e.recorder.announces.isEmpty());
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgAnnounceAck));
        QCOMPARE(json(frames[0])["status"].toString(), QString(Error::BadRequest));
        QVERIFY(!e.recorder.closed);

        e.engine.feed(hostFrame(MsgAnnounce, 0, QJsonObject {
            { "generation", 4 }, { "formats", QJsonArray { QJsonObject { { "mime", Mime::Text }, { "size", 3 } } } } }), e.now);
        QCOMPARE(e.recorder.announces.size(), 1);
        QCOMPARE(e.recorder.announces[0].first, 4);
        QCOMPARE(e.recorder.announces[0].second[0].size, 3);

        // A missing generation in a channel message is fatal
        e.engine.feed(hostFrame(MsgAnnounce, 0, QJsonObject { { "formats", QJsonArray() } }), e.now);
        QVERIFY(e.recorder.closed);
    }

    void creditViolationIsFatal()
    {
        OpenEngine e;
        quint32 id = e.engine.sendRequest(MsgGet, QJsonObject { { "generation", 1 }, { "mime", Mime::Text } });
        QCOMPARE(id, 1u);
        e.drain();

        QByteArray chunk(k_MaxPayload, 'x');
        QByteArray stream;
        for (qint64 sent = 0; sent < k_InitialCredit; sent += chunk.size()) {
            stream += encodeFrame(MsgData, 0, id, chunk);
        }
        e.engine.feed(stream, e.now);
        QVERIFY(!e.recorder.closed);

        e.engine.feed(encodeFrame(MsgData, 0, id, "!"), e.now);
        QVERIFY(e.recorder.closed);
        QList<Frame> frames = e.drain();
        QCOMPARE(json(frames.last())["code"].toString(), QString(Error::LimitExceeded));
    }

    void grantedCreditAllowsMore()
    {
        OpenEngine e;
        quint32 id = e.engine.sendRequest(MsgGetFile, QJsonObject());
        e.drain();
        QByteArray chunk(k_MaxPayload, 'x');
        for (qint64 sent = 0; sent < k_InitialCredit; sent += chunk.size()) {
            e.engine.feed(encodeFrame(MsgData, 0, id, chunk), e.now);
        }
        e.engine.grantCredit(id, chunk.size());
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgCredit));
        QCOMPARE(json(frames[0])["bytes"].toInt(), chunk.size());
        e.engine.feed(encodeFrame(MsgData, k_FlagEnd, id, chunk), e.now);
        QVERIFY(!e.recorder.closed);
        QVERIFY(e.recorder.ended.contains(id));
    }

    void responseOverLimitIsCancelled()
    {
        OpenEngine e;
        quint32 id = e.engine.sendRequest(MsgGet, QJsonObject(), 10);
        e.drain();
        e.engine.feed(encodeFrame(MsgData, 0, id, QByteArray(11, 'a')), e.now);
        QCOMPARE(e.recorder.errors.size(), 1);
        QCOMPARE(e.recorder.errors[0].second, QString(Error::TooLarge));
        QList<Frame> frames = e.drain();
        QCOMPARE(frames[0].type, quint16(MsgCancel));
        QCOMPARE(frames[0].streamId, id);

        // Frames still in flight for the cancelled stream are dropped
        e.engine.feed(encodeFrame(MsgData, k_FlagEnd, id, "zz"), e.now);
        QVERIFY(!e.recorder.closed);
        QVERIFY(!e.recorder.ended.contains(id));
    }

    void fileResponseMustHaveExactLength()
    {
        OpenEngine e;
        quint32 shortId = e.engine.sendRequest(MsgGetFile, QJsonObject(), 0, 10);
        quint32 longId = e.engine.sendRequest(MsgGetFile, QJsonObject(), 0, 4);
        quint32 exactId = e.engine.sendRequest(MsgGetFile, QJsonObject(), 0, 4);
        e.drain();

        e.engine.feed(encodeFrame(MsgData, k_FlagEnd, shortId, "12345"), e.now);
        e.engine.feed(encodeFrame(MsgData, 0, longId, "12345"), e.now);
        e.engine.feed(encodeFrame(MsgData, 0, exactId, "12") + encodeFrame(MsgData, k_FlagEnd, exactId, "34"), e.now);

        QCOMPARE(e.recorder.errors.size(), 2);
        QCOMPARE(e.recorder.errors[0], qMakePair(shortId, QString(Error::IoError)));
        QCOMPARE(e.recorder.errors[1], qMakePair(longId, QString(Error::IoError)));
        QVERIFY(e.recorder.ended.contains(exactId));
        QCOMPARE(e.recorder.data[exactId], QByteArray("1234"));
    }

    void lockReplyEndsRequest()
    {
        OpenEngine e;
        quint32 id = e.engine.sendRequest(MsgLock, QJsonObject { { "generation", 2 } });
        e.drain();
        e.engine.feed(hostFrame(MsgLockReply, id, QJsonObject { { "lease", 1 }, { "count", 3 }, { "total_bytes", 9 } }, k_FlagEnd), e.now);
        QCOMPARE(e.recorder.lockReplies.size(), 1);
        QCOMPARE(e.recorder.lockReplies[0].second["count"].toInt(), 3);
    }

    void responsesStayWithinCredit()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgGetFile, 2, QJsonObject { { "lease", 1 } }), e.now);
        QCOMPARE(e.recorder.requests.size(), 1);
        QCOMPARE(e.recorder.requests[0].id, 2u);

        QByteArray payload(2 * k_InitialCredit, 'p');
        e.engine.respondData(2, payload, true);
        qint64 sent = 0;
        for (const Frame& frame : e.drain()) {
            QCOMPARE(frame.type, quint16(MsgData));
            QVERIFY(!frame.isEnd());
            sent += frame.payload.size();
        }
        QCOMPARE(sent, k_InitialCredit);
        QVERIFY(!e.engine.hasOutput());

        e.engine.feed(hostFrame(MsgCredit, 2, QJsonObject { { "bytes", static_cast<double>(k_InitialCredit) } }), e.now);
        QList<Frame> frames = e.drain();
        sent = 0;
        for (const Frame& frame : frames) {
            sent += frame.payload.size();
        }
        QCOMPARE(sent, k_InitialCredit);
        QVERIFY(frames.last().isEnd());
    }

    void emptyResponseNeedsNoCredit()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgGet, 2, QJsonObject { { "generation", 1 }, { "mime", Mime::Text } }), e.now);
        e.engine.respondData(2, QByteArray(), true);
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QVERIFY(frames[0].isEnd());
        QVERIFY(frames[0].payload.isEmpty());
    }

    void controlFramesGoFirst()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgGetFile, 2, QJsonObject()), e.now);
        e.engine.respondData(2, QByteArray(512 * 1024, 'd'), false);
        e.engine.sendAnnounce(1, { Mime::Text });
        QList<Frame> frames = decodeAll(e.engine.takeOutput(1, e.now));
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgAnnounce));
    }

    void producersAreAskedForMoreData()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgGetFile, 2, QJsonObject()), e.now);
        QCOMPARE(e.recorder.wanted, QList<quint32> { 2 });

        // Above the stream's low-water mark it is not asked again until the backlog drains
        e.engine.respondData(2, QByteArray(ChannelEngine::k_StreamLowWater + 1, 'd'), false);
        e.engine.feed(hostFrame(MsgPing, 0, QJsonObject { { "nonce", 1 } }), e.now);
        QCOMPARE(e.recorder.wanted.size(), 1);
        e.drain();
        QCOMPARE(e.recorder.wanted.size(), 2);
    }

    void busyBeyondEightStreams()
    {
        OpenEngine e;
        for (quint32 i = 1; i <= 9; i++) {
            e.engine.feed(hostFrame(MsgGet, i * 2, QJsonObject { { "generation", 1 }, { "mime", Mime::Text } }), e.now);
        }
        QCOMPARE(e.recorder.requests.size(), 8);
        QList<Frame> frames = e.drain();
        QCOMPARE(frames.size(), 1);
        QCOMPARE(frames[0].type, quint16(MsgError));
        QCOMPARE(frames[0].streamId, 18u);
        QCOMPARE(json(frames[0])["code"].toString(), QString(Error::Busy));
    }

    void hostStreamIdsAreChecked()
    {
        OpenEngine reused;
        reused.engine.feed(hostFrame(MsgGet, 2, QJsonObject()), reused.now);
        reused.engine.respondError(2, Error::IoError);
        reused.engine.feed(hostFrame(MsgGet, 2, QJsonObject()), reused.now);
        QVERIFY(reused.recorder.closed);

        OpenEngine odd;
        odd.engine.feed(hostFrame(MsgGet, 3, QJsonObject()), odd.now);
        QVERIFY(odd.recorder.closed);
    }

    void hostCancelEndsResponse()
    {
        OpenEngine e;
        e.engine.feed(hostFrame(MsgGetFile, 2, QJsonObject()), e.now);
        e.engine.feed(hostFrame(MsgCancel, 2, QJsonObject()), e.now);
        QCOMPARE(e.recorder.cancelled, QList<quint32> { 2 });
        e.engine.respondData(2, "late", true);
        QVERIFY(!e.engine.hasOutput());
    }

    void stalledRequestIsCancelled()
    {
        OpenEngine e;
        quint32 id = e.engine.sendRequest(MsgGetFile, QJsonObject());
        e.drain();
        e.now += k_StreamNoProgressMs - 1000;
        e.engine.feed(hostFrame(MsgPong, 0, QJsonObject { { "nonce", 1 } }), e.now);
        e.engine.tick(e.now);
        QVERIFY(e.recorder.errors.isEmpty());
        e.now += 1000;
        e.engine.tick(e.now);
        QCOMPARE(e.recorder.errors.size(), 1);
        QCOMPARE(e.recorder.errors[0], qMakePair(id, QString(Error::IoError)));
        QVERIFY(!e.recorder.closed);
    }

    void acksForOlderGenerationsAreDelivered()
    {
        // The engine passes every ACK on; the barrier releases on the ACK for its own revision
        // even after a newer generation was announced
        OpenEngine e;
        e.engine.sendAnnounce(1, { Mime::Text });
        e.engine.sendAnnounce(2, { Mime::Text });
        e.drain();

        FakeBarrierHost host;
        host.current = 10;
        host.synced = 4;
        PasteBarrier barrier(&host);
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QVERIFY(barrier.isHolding());

        e.engine.feed(hostFrame(MsgAnnounceAck, 0, QJsonObject { { "generation", 1 }, { "status", k_AckInstalled } }), e.now);
        QCOMPARE(e.recorder.acks.size(), 1);
        QCOMPARE(e.recorder.acks[0].first, 1);

        // Generation 1 announced revision 10; generation 2 a newer one
        barrier.ackResolved(10, e.recorder.acks[0].second == k_AckInstalled);
        QVERIFY(!barrier.isHolding());
        QCOMPARE(host.replayed.size(), 1);
    }


    // Sync state rules, driven by the engine and feeding the barrier as ClipboardChannel does

    void announcementsNeedAnOpenFocusedChannel()
    {
        SharedState state;
        state.formats = supportedFormats();
        QStringList announced;
        QCOMPARE(recordAnnouncement(state, 7, { Mime::Text }, &announced), 0);

        state.open = true;
        state.clientToHost = true;
        QCOMPARE(recordAnnouncement(state, 7, { Mime::Text }, &announced), 0);

        // Only the focused stream offers the Mac clipboard, checked when it is published
        state.focused = true;
        QCOMPARE(recordAnnouncement(state, 7, { Mime::Text, Mime::Files }, &announced), 1);
        QCOMPARE(announced, QStringList({ Mime::Text }));

        // A pending announcement or the synced revision is not announced again
        QCOMPARE(recordAnnouncement(state, 7, { Mime::Text }, &announced), 0);
        state.syncedRevision = 8;
        QCOMPARE(recordAnnouncement(state, 8, { Mime::Text }, &announced), 0);

        state.files = true;
        QCOMPARE(recordAnnouncement(state, 9, { Mime::Files }, &announced), 2);
        QVERIFY(state.pending.value(2).hasFiles);
        QCOMPARE(state.currentGeneration, 2);
        QCOMPARE(state.currentRevision, 9);
    }

    void installedAckReleasesThePasteAndSupersedesTheHostAnnouncement()
    {
        SharedState state;
        state.open = state.clientToHost = state.focused = true;
        state.formats = supportedFormats();

        OpenEngine e;
        QStringList announced;
        qint64 first = recordAnnouncement(state, 10, { Mime::Text }, &announced);
        e.engine.sendAnnounce(first, announced);
        qint64 second = recordAnnouncement(state, 11, { Mime::Text }, &announced);
        e.engine.sendAnnounce(second, announced);
        QVERIFY(recordHostAnnouncement(state, 4, { AnnouncedFormat { Mime::Text, -1 } }));
        qint64 epoch = state.hostEpoch;

        FakeBarrierHost host;
        host.current = 10;
        host.synced = 4;
        PasteBarrier barrier(&host);
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));

        // The ACK for the older generation arrives after the newer one was announced
        e.engine.feed(hostFrame(MsgAnnounceAck, 0, QJsonObject { { "generation", 1 }, { "status", k_AckInstalled } }), e.now);
        QCOMPARE(e.recorder.acks.size(), 1);
        AckResult result = resolveAck(state, e.recorder.acks[0].first, e.recorder.acks[0].second);
        QVERIFY(result.known && result.installed);
        barrier.ackResolved(result.revision, result.installed);
        QVERIFY(!barrier.isHolding());
        QCOMPARE(state.syncedRevision, 10);

        // The host's own announcement is superseded and pulls of it are invalidated
        QVERIFY(!state.hostUnpulled);
        QVERIFY(state.hostFormats.isEmpty());
        QVERIFY(state.hostEpoch != epoch);

        // Resolved generations are ignored afterwards
        QVERIFY(!resolveAck(state, 1, k_AckInstalled).known);
        AckResult stale = resolveAck(state, 2, Error::StaleGeneration);
        QVERIFY(stale.known && !stale.installed);
        QCOMPARE(state.syncedRevision, 10);
    }

    void hostAnnouncementsAndClears()
    {
        SharedState state;
        QVERIFY(recordHostAnnouncement(state, 3, {}));
        QVERIFY(!recordHostAnnouncement(state, 3, {}));
        QVERIFY(state.hostUnpulled);
        state.syncedRevision = 9;
        QVERIFY(!recordHostClear(state, 2));
        QCOMPARE(state.syncedRevision, 9);
        QVERIFY(recordHostClear(state, 3));
        QCOMPARE(state.syncedRevision, k_NothingSynced);
        QVERIFY(!state.hostUnpulled);
    }

    // Paste barrier

    void pastePredicate()
    {
        bool mapped;
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI), true, &mapped) && mapped);
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT), true, &mapped) && mapped);
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI), false, &mapped));
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LCTRL), false, &mapped) && !mapped);
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LCTRL | KMOD_LSHIFT), true, &mapped) && !mapped);
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LCTRL | KMOD_LALT), true, &mapped));
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LALT), true, &mapped));
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LCTRL), true, &mapped));
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_C, KMOD_LCTRL), true, &mapped));
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(false, SDL_SCANCODE_V, KMOD_LCTRL), true, &mapped));

        // A Mac host pastes on Cmd+V alone, with or without the mapper
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI), true, &mapped, true) && mapped);
        QVERIFY(PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT), false, &mapped, true) && !mapped);
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LCTRL), true, &mapped, true));
        QVERIFY(!PasteBarrier::isPasteKeyDown(key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LALT), true, &mapped, true));
    }

    void pasteWithNothingPendingPasses()
    {
        FakeBarrierHost host;
        host.current = host.synced = 4;
        PasteBarrier barrier(&host);
        QVERIFY(!barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QVERIFY(host.announced.isEmpty());
    }

    void inactiveBarrierPasses()
    {
        // Channel not open, host_to_client only, or a host-side denial
        FakeBarrierHost host;
        host.active = false;
        PasteBarrier barrier(&host);
        QVERIFY(!barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QVERIFY(host.announced.isEmpty());
    }

    void sensitiveContentPasses()
    {
        FakeBarrierHost host;
        host.announceable = false;
        PasteBarrier barrier(&host);
        QVERIFY(!barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QVERIFY(!barrier.isHolding());
    }

    void barrierWaitsForTheRevisionItAnnounced()
    {
        FakeBarrierHost host;
        host.movedTo = 6;
        PasteBarrier barrier(&host);
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QCOMPARE(host.announced, QList<qint64> { 6 });
        barrier.ackResolved(5, true);
        QVERIFY(barrier.isHolding());
        barrier.ackResolved(6, true);
        QVERIFY(!barrier.isHolding());
    }

    void heldInputReplaysOnInstalledAck()
    {
        FakeBarrierHost host;
        PasteBarrier barrier(&host);
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QCOMPARE(host.announced, QList<qint64> { 5 });
        QVERIFY(barrier.filter(key(false, SDL_SCANCODE_V, KMOD_LCTRL), 10));
        QVERIFY(barrier.filter(mouse(SDL_MOUSEBUTTONDOWN), 20));
        QVERIFY(barrier.filter(mouse(SDL_MOUSEWHEEL), 30));
        // Motion and controller input never wait
        QVERIFY(!barrier.filter(mouse(SDL_MOUSEMOTION), 40));
        QVERIFY(!barrier.filter(mouse(SDL_CONTROLLERBUTTONDOWN), 40));

        barrier.ackResolved(6, true);
        QVERIFY(barrier.isHolding());
        barrier.ackResolved(5, true);
        QVERIFY(!barrier.isHolding());
        QCOMPARE(host.replayed.size(), 4);
        QCOMPARE(host.replayed[0].type, Uint32(SDL_KEYDOWN));
        QCOMPARE(host.replayed[3].type, Uint32(SDL_MOUSEWHEEL));
        QVERIFY(host.drops.isEmpty());
    }

    void timeoutDropsPasteAndItsKeyUp()
    {
        FakeBarrierHost host;
        PasteBarrier barrier(&host);
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0));
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_A, KMOD_NONE), 10));
        QCOMPARE(barrier.msUntilDeadline(500), PasteBarrier::k_AckDeadlineMs - 500);

        barrier.tick(PasteBarrier::k_AckDeadlineMs - 1);
        QVERIFY(barrier.isHolding());
        barrier.tick(PasteBarrier::k_AckDeadlineMs);
        QVERIFY(!barrier.isHolding());
        QCOMPARE(host.drops.size(), 1);
        QCOMPARE(host.drops[0].second, PasteBarrier::DropReason::Timeout);
        QCOMPARE(host.replayed.size(), 1);
        QCOMPARE(host.replayed[0].key.keysym.scancode, SDL_SCANCODE_A);

        // The paste key is still down; its key-up never reaches the host
        QVERIFY(barrier.filter(key(false, SDL_SCANCODE_V, KMOD_LCTRL), 3000));
        QVERIFY(!barrier.filter(key(false, SDL_SCANCODE_A, KMOD_NONE), 3000));
    }

    void errorAckDrops()
    {
        FakeBarrierHost host;
        PasteBarrier barrier(&host);
        barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.filter(key(false, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.ackResolved(5, false);
        QVERIFY(!barrier.isHolding());
        QVERIFY(host.replayed.isEmpty());
        QCOMPARE(host.drops[0].second, PasteBarrier::DropReason::Error);

        // The next paste starts over with a new announcement
        QVERIFY(barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 100));
        QCOMPARE(host.announced.size(), 2);
    }

    void repeatedPastesShareTheDeadline()
    {
        FakeBarrierHost host;
        PasteBarrier barrier(&host);
        barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.filter(key(false, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 1500);
        QCOMPARE(host.announced.size(), 1);
        barrier.tick(PasteBarrier::k_AckDeadlineMs);
        QVERIFY(!barrier.isHolding());
        QVERIFY(host.replayed.isEmpty());
    }

    void focusLossAndCloseDrop()
    {
        FakeBarrierHost host;
        PasteBarrier barrier(&host);
        barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.focusLost();
        QCOMPARE(host.drops.last().second, PasteBarrier::DropReason::FocusLost);

        barrier.filter(key(true, SDL_SCANCODE_V, KMOD_LCTRL), 0);
        barrier.channelClosed();
        QCOMPARE(host.drops.last().second, PasteBarrier::DropReason::ChannelClosed);
    }

    // Shortcut mapper

    void mappedChordWithoutCapture()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);

        SDL_Event down = key(true, SDL_SCANCODE_V, KMOD_LGUI);
        SDL_Event up = key(false, SDL_SCANCODE_V, KMOD_LGUI);
        QVERIFY(mapper.handleKeyEvent(&down.key, false));
        QVERIFY(mapper.handleKeyEvent(&up.key, false));
        QCOMPARE(sink.sent.size(), 4);
        QCOMPARE(sink.sent[0].keyCode, VK_CTRL);
        QVERIFY(sink.sent[0].down);
        QCOMPARE(sink.sent[1].keyCode, VK_V);
        QCOMPARE(sink.sent[1].modifiers, char(MODIFIER_CTRL));
        QCOMPARE(sink.sent[2].keyCode, VK_V);
        QVERIFY(!sink.sent[2].down);
        QCOMPARE(sink.sent[3].keyCode, VK_CTRL);
        QVERIFY(!sink.sent[3].down);

        // Cmd itself is left to the input handler, which drops it without capture
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        QVERIFY(!mapper.handleKeyEvent(&cmd.key, false));
    }

    void mappedChordKeepsShift()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event down = key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT);
        QVERIFY(mapper.handleKeyEvent(&down.key, false));
        QCOMPARE(sink.sent[1].modifiers, char(MODIFIER_CTRL | MODIFIER_SHIFT));

        // Other keys with Cmd are not mapped
        SDL_Event other = key(true, SDL_SCANCODE_Q, KMOD_LGUI);
        QVERIFY(!mapper.handleKeyEvent(&other.key, false));
    }

    void disabledMapperDoesNothing()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        SDL_Event down = key(true, SDL_SCANCODE_V, KMOD_LGUI);
        QVERIFY(!mapper.handleKeyEvent(&down.key, true));
        QVERIFY(sink.sent.isEmpty());
    }

    void macHostChordWithoutCapture()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        mapper.setHostKey(ShortcutMapper::HostKey::Command);

        SDL_Event down = key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT);
        SDL_Event up = key(false, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT);
        QVERIFY(mapper.handleKeyEvent(&down.key, false));
        QVERIFY(mapper.handleKeyEvent(&up.key, false));
        QCOMPARE(sink.sent.size(), 4);
        QCOMPARE(sink.sent[0].keyCode, VK_LWIN);
        QVERIFY(sink.sent[0].down);
        QCOMPARE(sink.sent[0].modifiers, char(MODIFIER_META | MODIFIER_SHIFT | MODIFIER_EXTENDED));
        QCOMPARE(sink.sent[1].keyCode, VK_V);
        QCOMPARE(sink.sent[1].modifiers, char(MODIFIER_META | MODIFIER_SHIFT));
        QVERIFY(!sink.sent[2].down);
        QCOMPARE(sink.sent[3].keyCode, VK_LWIN);
        QVERIFY(!sink.sent[3].down);
        QCOMPARE(sink.sent[3].modifiers, char(MODIFIER_SHIFT | MODIFIER_EXTENDED));
    }

    void macHostWithCaptureNeedsNoMapping()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        mapper.setHostKey(ShortcutMapper::HostKey::Command);

        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event v = key(true, SDL_SCANCODE_V, KMOD_LGUI);
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        QVERIFY(!mapper.handleKeyEvent(&cmd.key, true));
        QVERIFY(!mapper.handleKeyEvent(&v.key, true));
        QVERIFY(!mapper.handleKeyEvent(&cmdUp.key, true));
        QVERIFY(sink.sent.isEmpty());
    }

    void chordFinishesWithTheKeyItStartedWith()
    {
        // The host turns out to be a Mac while Cmd+C is down: C goes up with Ctrl as it went down
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event down = key(true, SDL_SCANCODE_C, KMOD_LGUI);
        SDL_Event up = key(false, SDL_SCANCODE_C, KMOD_LGUI);
        QVERIFY(mapper.handleKeyEvent(&down.key, false));
        mapper.setHostKey(ShortcutMapper::HostKey::Command);
        QVERIFY(mapper.handleKeyEvent(&up.key, false));
        QCOMPARE(sink.sent.size(), 4);
        QCOMPARE(sink.sent[2].modifiers, char(MODIFIER_CTRL));
        QCOMPARE(sink.sent[3].keyCode, VK_CTRL);

        // The next chord uses Cmd
        QVERIFY(mapper.handleKeyEvent(&down.key, false));
        QCOMPARE(sink.sent[4].keyCode, VK_LWIN);
    }

    void captureHeldCommandTap()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event down = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event up = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        QVERIFY(mapper.handleKeyEvent(&down.key, true));
        QVERIFY(sink.sent.isEmpty());
        QVERIFY(mapper.handleKeyEvent(&up.key, true));
        QCOMPARE(sink.sent.size(), 2);
        QCOMPARE(sink.sent[0].keyCode, VK_LWIN);
        QVERIFY(sink.sent[0].down);
        QVERIFY(!sink.sent[1].down);
    }

    void captureCommandBeforeOtherKey()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event tab = key(true, SDL_SCANCODE_TAB, KMOD_LGUI);
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        mapper.handleKeyEvent(&cmd.key, true);
        QVERIFY(!mapper.handleKeyEvent(&tab.key, true));
        QCOMPARE(sink.sent.size(), 1);
        QCOMPARE(sink.sent[0].keyCode, VK_LWIN);
        // Its key-up takes the normal path, which sends it
        QVERIFY(!mapper.handleKeyEvent(&cmdUp.key, true));
    }

    void captureShiftBeforeMappedKeyNeverSendsCommand()
    {
        // Cmd, then Shift, then V: the terminal paste must reach the host as Ctrl+Shift+V alone
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event shift = key(true, SDL_SCANCODE_LSHIFT, KMOD_LGUI | KMOD_LSHIFT);
        SDL_Event v = key(true, SDL_SCANCODE_V, KMOD_LGUI | KMOD_LSHIFT);
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_LSHIFT);
        mapper.handleKeyEvent(&cmd.key, true);
        QVERIFY(!mapper.handleKeyEvent(&shift.key, true));
        QVERIFY(mapper.handleKeyEvent(&v.key, true));
        QVERIFY(mapper.handleKeyEvent(&cmdUp.key, true));
        for (const SentKey& sent : std::as_const(sink.sent)) {
            QVERIFY(sent.keyCode != VK_LWIN);
        }
        QCOMPARE(sink.sent[1].modifiers, char(MODIFIER_CTRL | MODIFIER_SHIFT));
    }

    void captureMappedChordAfterCommandWentOut()
    {
        // Cmd+Tab, then Cmd+V without releasing Cmd: Cmd is released on the host before the chord
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event tab = key(true, SDL_SCANCODE_TAB, KMOD_LGUI);
        SDL_Event v = key(true, SDL_SCANCODE_V, KMOD_LGUI);
        mapper.handleKeyEvent(&cmd.key, true);
        QVERIFY(!mapper.handleKeyEvent(&tab.key, true));
        QVERIFY(mapper.handleKeyEvent(&v.key, true));
        QCOMPARE(sink.sent.size(), 4);
        QCOMPARE(sink.sent[0].keyCode, VK_LWIN);
        QVERIFY(sink.sent[0].down);
        QCOMPARE(sink.sent[1].keyCode, VK_LWIN);
        QVERIFY(!sink.sent[1].down);
        QCOMPARE(sink.sent[2].keyCode, VK_CTRL);
        QCOMPARE(sink.sent[3].keyCode, VK_V);

        // Cmd was already released on the host, so its key-up goes nowhere
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        QVERIFY(mapper.handleKeyEvent(&cmdUp.key, true));
    }

    void captureCommandReturnsAfterAMappedChord()
    {
        // Cmd+C, then Cmd+Tab without releasing Cmd: Tab needs Cmd held on the host
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event c = key(true, SDL_SCANCODE_C, KMOD_LGUI);
        SDL_Event cUp = key(false, SDL_SCANCODE_C, KMOD_LGUI);
        SDL_Event tab = key(true, SDL_SCANCODE_TAB, KMOD_LGUI);
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        mapper.handleKeyEvent(&cmd.key, true);
        mapper.handleKeyEvent(&c.key, true);
        mapper.handleKeyEvent(&cUp.key, true);
        QCOMPARE(sink.sent.size(), 4);
        QVERIFY(!mapper.handleKeyEvent(&tab.key, true));
        QCOMPARE(sink.sent.size(), 5);
        QCOMPARE(sink.sent[4].keyCode, VK_LWIN);
        QVERIFY(sink.sent[4].down);
        // Its key-up now takes the normal path
        QVERIFY(!mapper.handleKeyEvent(&cmdUp.key, true));
    }

    void captureChordNeverSendsCommand()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        SDL_Event cmd = key(true, SDL_SCANCODE_LGUI, KMOD_LGUI);
        SDL_Event v = key(true, SDL_SCANCODE_V, KMOD_LGUI);
        SDL_Event vUp = key(false, SDL_SCANCODE_V, KMOD_LGUI);
        SDL_Event cmdUp = key(false, SDL_SCANCODE_LGUI, KMOD_NONE);
        mapper.handleKeyEvent(&cmd.key, true);
        mapper.handleKeyEvent(&v.key, true);
        mapper.handleKeyEvent(&vUp.key, true);
        QVERIFY(mapper.handleKeyEvent(&cmdUp.key, true));
        for (const SentKey& sent : std::as_const(sink.sent)) {
            QVERIFY(sent.keyCode != VK_LWIN);
        }
        QCOMPARE(sink.sent.size(), 4);
    }

    // Barrier and mapper together, as Session runs them: raw event -> barrier -> mapper

    void droppedMappedPasteSendsNoCommandTap()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        FakeBarrierHost host;
        host.onMappedIntercept = [&] { mapper.consumeHeldCommand(); };
        host.onReplay = [&](const SDL_Event& e) { mapper.handleKeyEvent(&e.key, true); };
        PasteBarrier barrier(&host);
        barrier.setMapperEnabled(true);

        auto feed = [&](const SDL_Event& e, qint64 now) {
            if (!barrier.filter(e, now)) {
                mapper.handleKeyEvent(&e.key, true);
            }
        };

        feed(key(true, SDL_SCANCODE_LGUI, KMOD_LGUI), 0);
        feed(key(true, SDL_SCANCODE_V, KMOD_LGUI), 0);
        QCOMPARE(host.mappedIntercepts, 1);
        // Both keys released before the host answers
        feed(key(false, SDL_SCANCODE_V, KMOD_LGUI), 10);
        feed(key(false, SDL_SCANCODE_LGUI, KMOD_NONE), 20);
        barrier.tick(PasteBarrier::k_AckDeadlineMs);

        QVERIFY(sink.sent.isEmpty());
    }

    void releasedMappedPasteSendsChordOnce()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        FakeBarrierHost host;
        host.onMappedIntercept = [&] { mapper.consumeHeldCommand(); };
        host.onReplay = [&](const SDL_Event& e) { mapper.handleKeyEvent(&e.key, true); };
        PasteBarrier barrier(&host);
        barrier.setMapperEnabled(true);

        auto feed = [&](const SDL_Event& e, qint64 now) {
            if (!barrier.filter(e, now)) {
                mapper.handleKeyEvent(&e.key, true);
            }
        };

        feed(key(true, SDL_SCANCODE_LGUI, KMOD_LGUI), 0);
        feed(key(true, SDL_SCANCODE_V, KMOD_LGUI), 0);
        feed(key(false, SDL_SCANCODE_V, KMOD_LGUI), 10);
        feed(key(false, SDL_SCANCODE_LGUI, KMOD_NONE), 20);
        barrier.ackResolved(5, true);

        QCOMPARE(sink.sent.size(), 4);
        QCOMPARE(sink.sent[0].keyCode, VK_CTRL);
        QCOMPARE(sink.sent[1].keyCode, VK_V);
        QCOMPARE(sink.sent[2].keyCode, VK_V);
        QCOMPARE(sink.sent[3].keyCode, VK_CTRL);
    }

    void focusLossWithMappedPasteHeld()
    {
        FakeSink sink;
        ShortcutMapper mapper(&sink);
        mapper.setEnabled(true);
        FakeBarrierHost host;
        host.onMappedIntercept = [&] { mapper.consumeHeldCommand(); };
        host.onReplay = [&](const SDL_Event& e) { mapper.handleKeyEvent(&e.key, true); };
        PasteBarrier barrier(&host);
        barrier.setMapperEnabled(true);

        auto feed = [&](const SDL_Event& e, qint64 now) {
            if (!barrier.filter(e, now)) {
                mapper.handleKeyEvent(&e.key, true);
            }
        };

        feed(key(true, SDL_SCANCODE_LGUI, KMOD_LGUI), 0);
        feed(key(true, SDL_SCANCODE_V, KMOD_LGUI), 0);
        barrier.focusLost();
        feed(key(false, SDL_SCANCODE_V, KMOD_LGUI), 10);
        feed(key(false, SDL_SCANCODE_LGUI, KMOD_NONE), 20);
        QVERIFY(sink.sent.isEmpty());
    }

    // Received paths

    void receivedPathRules()
    {
        QVERIFY(isValidReceivedPath("a.txt"));
        QVERIFY(isValidReceivedPath("dir/sub/fé.txt"));
        QVERIFY(isValidReceivedPath("name with spaces #1 %2"));
        QVERIFY(!isValidReceivedPath(""));
        QVERIFY(!isValidReceivedPath("/etc/passwd"));
        QVERIFY(!isValidReceivedPath("a/../b"));
        QVERIFY(!isValidReceivedPath("a/./b"));
        QVERIFY(!isValidReceivedPath("a//b"));
        QVERIFY(!isValidReceivedPath("a\\b"));
        QVERIFY(!isValidReceivedPath("C:x"));
        QVERIFY(!isValidReceivedPath("a\tb"));
        QVERIFY(!isValidReceivedPath("aux.txt"));
        QVERIFY(!isValidReceivedPath("dir/COM1"));
        QVERIFY(!isValidReceivedPath("trailing."));
        QVERIFY(!isValidReceivedPath("trailing "));
        QVERIFY(!isValidReceivedPath(QString(256, 'a')));
        QVERIFY(isValidReceivedPath(QString(255, 'a')));
        QStringList deep;
        for (int i = 0; i < k_MaxPathDepth + 1; i++) {
            deep.append("d");
        }
        QVERIFY(!isValidReceivedPath(deep.join('/')));
    }

    void collidingNamesAreRenamed()
    {
        ReceivedPathMapper mapper;
        QCOMPARE(mapper.map("Dir", true), QString("Dir"));
        QCOMPARE(mapper.map("Dir/a.txt", false), QString("Dir/a.txt"));
        QCOMPARE(mapper.map("dir", true), QString("dir (2)"));
        QCOMPARE(mapper.map("dir/A.TXT", false), QString("dir (2)/A.TXT"));
        QCOMPARE(mapper.map("Dir/A.txt", false), QString("Dir/A (2).txt"));
        // Composed and decomposed forms of the same name collide
        QCOMPARE(mapper.map(QString::fromUtf8("caf\xc3\xa9"), false), QString::fromUtf8("caf\xc3\xa9"));
        QCOMPARE(mapper.map(QString::fromUtf8("cafe\xcc\x81"), false), QString::fromUtf8("cafe\xcc\x81 (2)"));
        // Contents must follow their directory
        QVERIFY(mapper.map("missing/x", false).isEmpty());
    }

    void renamedNamesStayWithinTheSegmentLimit()
    {
        ReceivedPathMapper mapper;
        QString name = QString(251, 'a') + ".txt";
        QCOMPARE(mapper.map(name, false), name);
        QString renamed = mapper.map(name.toUpper(), false);
        QVERIFY(renamed.endsWith(" (2).TXT"));
        QVERIFY(renamed.toUtf8().size() <= k_MaxPathSegment);
        QVERIFY(isValidReceivedPath(renamed));

        // An extension too long to leave room for the counter: the name gives way as a whole
        QString longExtension = "a." + QString(253, 'x');
        QCOMPARE(mapper.map(longExtension, false), longExtension);
        QString longRenamed = mapper.map("A." + QString(253, 'x'), false);
        QVERIFY(longRenamed.endsWith(" (2)"));
        QVERIFY(longRenamed.toUtf8().size() <= k_MaxPathSegment);
        QVERIFY(isValidReceivedPath(longRenamed));

        // Multi-byte characters are never split
        QString wide = QString(84, QChar(0x00e9)) + QString::fromUtf8("\xf0\x9f\x98\x80") + "x";
        QVERIFY(wide.toUtf8().size() <= k_MaxPathSegment);
        QCOMPARE(mapper.map(wide, true), wide);
        QString wideRenamed = mapper.map(wide.toUpper(), true);
        QVERIFY(wideRenamed.toUtf8().size() <= k_MaxPathSegment);
        QVERIFY(!wideRenamed.toUtf8().contains("\xef\xbf\xbd"));
    }

    // Local files

    void manifestSkipsLinksAndSpecialFiles()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir(dir.path()).mkpath("top/sub");
        QFile f1(dir.filePath("top/sub/b.txt"));
        QVERIFY(f1.open(QIODevice::WriteOnly));
        f1.write("12345");
        f1.close();
        QFile f2(dir.filePath("top/a.txt"));
        QVERIFY(f2.open(QIODevice::WriteOnly));
        f2.write("xy");
        f2.close();
        QVERIFY(symlink("/etc/hosts", QFile::encodeName(dir.filePath("top/link")).constData()) == 0);
        // Legal on macOS, refused by receivers: left out rather than failing the copy
        QFile colon(dir.filePath("top/a:b.txt"));
        QVERIFY(colon.open(QIODevice::WriteOnly));
        colon.close();
        QFile trailing(dir.filePath("top/trailing."));
        QVERIFY(trailing.open(QIODevice::WriteOnly));
        trailing.close();
        QVERIFY(mkfifo(QFile::encodeName(dir.filePath("top/fifo")).constData(), 0600) == 0);

        LocalManifest manifest;
        QString error;
        QVERIFY(buildManifest({ dir.filePath("top"), dir.filePath("top/a.txt") }, 1 << 20, &manifest, &error));

        QStringList paths;
        for (const ManifestEntry& entry : std::as_const(manifest.entries)) {
            paths.append(entry.path);
        }
        QCOMPARE(paths, QStringList({ "top", "top/a.txt", "top/sub", "top/sub/b.txt", "a.txt" }));
        QVERIFY(manifest.entries[0].dir);
        QCOMPARE(manifest.totalBytes, 9);
        QCOMPARE(manifest.fileCount, 3);

        // Names go out composed (NFC) whatever form the file system reports
        QDir(dir.path()).mkpath(QString::fromUtf8("cafe\xcc\x81"));
        LocalManifest composed;
        QVERIFY(buildManifest({ dir.filePath(QString::fromUtf8("cafe\xcc\x81")) }, 1 << 20, &composed, &error));
        QCOMPARE(composed.entries[0].path, QString::fromUtf8("caf\xc3\xa9"));

        LocalManifest small;
        QVERIFY(!buildManifest({ dir.filePath("top") }, 6, &small, &error));
        QCOMPARE(error, QString(Error::TooLarge));
    }

    void entryReaderIsExact()
    {
        QTemporaryDir dir;
        QString path = dir.filePath("f.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("0123456789");
        file.close();

        LocalManifest manifest;
        QString error;
        QVERIFY(buildManifest({ path }, 100, &manifest, &error));
        const LocalEntry& entry = manifest.local[0];

        EntryReader reader;
        QVERIFY(reader.open(entry, 2, 5, &error));
        QCOMPARE(reader.read(3, &error), QByteArray("234"));
        QCOMPARE(reader.read(10, &error), QByteArray("56"));
        QCOMPARE(reader.remaining(), 0);

        EntryReader outOfRange;
        QVERIFY(!outOfRange.open(entry, 8, 5, &error));
        QCOMPARE(error, QString(Error::BadRequest));

        // Truncated in place: same file, fewer bytes
        QVERIFY(truncate(QFile::encodeName(path).constData(), 4) == 0);
        EntryReader truncated;
        error.clear();
        QVERIFY(truncated.open(entry, 0, 10, &error));
        QVERIFY(truncated.read(10, &error).isEmpty());
        QCOMPARE(error, QString(Error::IoError));

        // Replaced after enumeration: a different file at the same path
        QFile::remove(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("0123456789");
        file.close();
        EntryReader replaced;
        error.clear();
        QVERIFY(!replaced.open(entry, 0, 10, &error));
        QCOMPARE(error, QString(Error::IoError));
    }

    void senderCountersStayWithinTheSegmentLimit()
    {
        // Two copied items with the same 255-byte name from different folders
        QTemporaryDir dir;
        QString name = QString(251, 'n') + ".txt";
        for (const char* folder : { "one", "two" }) {
            QDir(dir.path()).mkpath(folder);
            QFile file(dir.filePath(QString(folder) + "/" + name));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }

        LocalManifest manifest;
        QString error;
        QVERIFY(buildManifest({ dir.filePath("one/" + name), dir.filePath("two/" + name) }, 100, &manifest, &error));
        QCOMPARE(manifest.entries.size(), 2);
        QCOMPARE(manifest.entries[0].path, name);
        QVERIFY(manifest.entries[1].path != name);
        QVERIFY(manifest.entries[1].path.endsWith(" (2).txt"));
        QVERIFY(isValidReceivedPath(manifest.entries[1].path));
    }

    void readerRefusesASubstitutedDirectory()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("top/sub");
        QDir(dir.path()).mkpath("elsewhere/sub");
        for (const char* path : { "top/sub/f.txt", "elsewhere/sub/f.txt" }) {
            QFile file(dir.filePath(path));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("0123456789");
        }

        LocalManifest manifest;
        QString error;
        QVERIFY(buildManifest({ dir.filePath("top") }, 1 << 20, &manifest, &error));
        const LocalEntry& entry = manifest.local[2];
        QCOMPARE(manifest.entries[2].path, QString("top/sub/f.txt"));

        // The directory is swapped for a link to another tree after enumeration
        QVERIFY(QDir(dir.filePath("top")).rename("sub", "sub.old"));
        QVERIFY(symlink(QFile::encodeName(dir.filePath("elsewhere/sub")).constData(),
                        QFile::encodeName(dir.filePath("top/sub")).constData()) == 0);
        EntryReader reader;
        QVERIFY(!reader.open(entry, 0, 10, &error));

        // And for a real directory holding a different file of the same name
        QVERIFY(QFile::remove(dir.filePath("top/sub")));
        QVERIFY(QDir(dir.filePath("elsewhere")).rename("sub", "../top/sub"));
        EntryReader moved;
        QVERIFY(!moved.open(entry, 0, 10, &error));
        QCOMPARE(error, QString(Error::IoError));
    }

    void readerNeverBlocksOnAFifo()
    {
        QTemporaryDir dir;
        QString path = dir.filePath("f.bin");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("0123456789");
        file.close();

        LocalManifest manifest;
        QString error;
        QVERIFY(buildManifest({ path }, 100, &manifest, &error));

        // A FIFO with no writer would block a plain open forever
        QVERIFY(QFile::remove(path));
        QVERIFY(mkfifo(QFile::encodeName(path).constData(), 0600) == 0);
        QElapsedTimer timer;
        timer.start();
        EntryReader reader;
        QVERIFY(!reader.open(manifest.local[0], 0, 10, &error));
        QCOMPARE(error, QString(Error::IoError));
        QVERIFY(timer.elapsed() < 1000);
    }

    void stagingRootWritesInsideOnly()
    {
        QTemporaryDir dir;
        StagingRoot root;
        QVERIFY(root.create(dir.filePath("base"), "123"));
        struct stat st;
        QVERIFY(stat(QFile::encodeName(root.path()).constData(), &st) == 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0700));

        QVERIFY(root.makeDirectory("d"));
        QVERIFY(root.beginFile("d/f.txt"));
        QVERIFY(root.writeFile("abc"));
        QVERIFY(root.endFile(1700000000));
        QFile written(root.path() + "/d/f.txt");
        QVERIFY(written.open(QIODevice::ReadOnly));
        QCOMPARE(written.readAll(), QByteArray("abc"));

        // A link planted inside is never followed
        QVERIFY(symlink(QFile::encodeName(dir.path()).constData(), QFile::encodeName(root.path() + "/escape").constData()) == 0);
        QVERIFY(!root.beginFile("escape/x"));
        QVERIFY(!root.beginFile("d/f.txt"));
    }

    void sweepFollowsMarkers()
    {
        QTemporaryDir dir;
        QString base = dir.filePath("roots");
        qint64 now = 1700000000;

        StagingRoot old, fresh, unmarked, live;
        QVERIFY(old.create(base, "1"));
        QVERIFY(fresh.create(base, "1"));
        QVERIFY(unmarked.create(base, "1"));
        QVERIFY(live.create(base, "2"));
        markReleased(old.path(), now - 3601);
        markReleased(fresh.path(), now - 60);

        // Payload named like a marker never counts as one
        QVERIFY(unmarked.beginFile(".released"));
        QVERIFY(unmarked.writeFile("1"));
        QVERIFY(unmarked.endFile(0));

        QFile orphan(base + "/1-gone.released");
        QVERIFY(orphan.open(QIODevice::WriteOnly));
        orphan.write("1");
        orphan.close();

        // Other files in the base (such as Finder's .DS_Store) are not roots
        QFile stray(base + "/.DS_Store");
        QVERIFY(stray.open(QIODevice::WriteOnly));
        stray.close();

        sweepStagingRoots(base, now, [](const QString& name) { return name.startsWith("2-"); });

        QVERIFY(QFileInfo::exists(base + "/.DS_Store"));
        QVERIFY(!QFileInfo::exists(base + "/.DS_Store.released"));

        QVERIFY(!QFileInfo::exists(old.path()));
        QVERIFY(!QFileInfo::exists(old.path() + ".released"));
        QVERIFY(QFileInfo::exists(fresh.path()));
        QVERIFY(QFileInfo::exists(unmarked.path()));
        QVERIFY(QFileInfo::exists(unmarked.path() + ".released"));
        QVERIFY(QFileInfo::exists(live.path()));
        QVERIFY(!QFileInfo::exists(live.path() + ".released"));
        QVERIFY(!QFileInfo::exists(base + "/1-gone.released"));
    }
};

QTEST_GUILESS_MAIN(ClipboardTests)
#include "tst_clipboard.moc"
