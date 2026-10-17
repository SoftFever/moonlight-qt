#include <QtTest>

#include <QJsonArray>
#include <QTemporaryDir>

#include <Limelight.h>

#include "channelengine.h"
#include "filetransfer.h"
#include "pastebarrier.h"
#include "protocol.h"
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

class ClipboardTests : public QObject
{
    Q_OBJECT

private slots:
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
