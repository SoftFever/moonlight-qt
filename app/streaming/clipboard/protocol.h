#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

// Wire format of Sunshine's clipboard channel, version 1 (docs/clipboard_protocol.md in the
// Sunshine repository). Frames are a 12-byte little-endian header followed by a payload:
// u32 length (8 + payload size), u16 type, u16 flags, u32 stream id. Control messages carry
// UTF-8 JSON; DATA carries raw bytes.
namespace Clipboard
{
    enum MessageType : quint16
    {
        MsgHello = 1,
        MsgHelloReply = 2,
        MsgAnnounce = 3,
        MsgAnnounceAck = 4,
        MsgClear = 5,
        MsgGet = 6,
        MsgLock = 7,
        MsgLockReply = 8,
        MsgUnlock = 9,
        MsgGetFileList = 10,
        MsgGetFile = 11,
        MsgData = 12,
        MsgCredit = 13,
        MsgCancel = 14,
        MsgError = 15,
        MsgPing = 16,
        MsgPong = 17,
    };

    const quint16 k_FlagEnd = 0x0001;

    const int k_HeaderSize = 12;
    const int k_MaxPayload = 65536;

    // Each stream starts with this much DATA payload credit
    const qint64 k_InitialCredit = 1048576;

    // Hard caps every endpoint enforces whatever the peer asks for
    const int k_MaxConcurrentStreams = 8;
    const int k_MaxLeases = 4;
    const int k_MaxAnnounceFormats = 32;
    const int k_MaxMimeLength = 128;
    const qint64 k_MaxManifestEntries = 100000;
    const int k_MaxPathDepth = 64;
    const int k_MaxPathSegment = 255;
    const int k_MaxPathLength = 4096;
    const qint64 k_MaxManifestBytes = 32LL * 1024 * 1024;
    const qint64 k_MaxTransferHardCap = 1024LL * 1024 * 1024 * 1024;

    // Largest integer a JSON number carries exactly
    const qint64 k_MaxJsonInteger = 9007199254740991LL;

    const int k_PingIntervalMs = 10000;
    const int k_IdleTimeoutMs = 30000;
    const int k_StreamNoProgressMs = 30000;
    const int k_HelloTimeoutMs = 10000;

    // Feature bit in x-ss-general.featureFlags (LiGetHostFeatureFlags()) for hosts with the channel
    const quint32 k_HostFeatureClipboard = 0x40000000;

    namespace Mime
    {
        const char* const Text = "text/plain;charset=utf-8";
        const char* const Html = "text/html";
        const char* const Rtf = "text/rtf";
        const char* const Png = "image/png";
        const char* const Files = "files";
    }

    namespace Error
    {
        const char* const StaleGeneration = "stale_generation";
        const char* const UnknownLease = "unknown_lease";
        const char* const NotPermitted = "not_permitted";
        const char* const TooLarge = "too_large";
        const char* const UnsupportedFormat = "unsupported_format";
        const char* const IoError = "io_error";
        const char* const Busy = "busy";
        const char* const BadRequest = "bad_request";
        const char* const LimitExceeded = "limit_exceeded";
    }

    // ANNOUNCE_ACK status for a successful installation
    const char* const k_AckInstalled = "installed";

    // Formats this client can both send and receive, in the order it prefers them
    QStringList supportedFormats();

    // The client's HELLO. When the OS denies this app reads of its own clipboard, the host
    // could never get the client's data, so client_to_host is left out.
    QJsonObject buildHello(bool hostToClient, bool clientToHost, bool files, bool clipboardReadsDenied,
                           qint64 maxItemSize, qint64 maxTransferSize);

    // What a stream does with the clipboard when its window gains focus. The Mac clipboard
    // changed while the window was in the background means it is the newest copy and goes to
    // the host; otherwise a host announcement that arrived meanwhile is pulled and installed.
    enum class FocusAction
    {
        None,
        AnnounceClient,
        InstallHost,
    };

    FocusAction focusGainAction(qint64 changeCount, qint64 syncedRevision, bool clientToHost,
                                bool hostToClient, bool hostUnpulled);

    struct Frame
    {
        quint16 type = 0;
        quint16 flags = 0;
        quint32 streamId = 0;
        QByteArray payload;

        bool isEnd() const { return (flags & k_FlagEnd) != 0; }
    };

    QByteArray encodeFrame(quint16 type, quint16 flags, quint32 streamId, const QByteArray& payload);
    QByteArray encodeJsonFrame(quint16 type, quint16 flags, quint32 streamId, const QJsonObject& object);

    // Splits a byte stream into frames. A frame whose length field is below the header
    // remainder or whose payload exceeds k_MaxPayload is a fatal error.
    class FrameDecoder
    {
    public:
        enum Result
        {
            NeedMore,
            FrameReady,
            Invalid,
        };

        void append(const QByteArray& data);
        Result next(Frame* frame);
        qsizetype buffered() const { return m_Buffer.size() - m_Offset; }

    private:
        QByteArray m_Buffer;
        qsizetype m_Offset = 0;
    };

    // Parses a JSON object payload. Returns false for anything that is not a JSON object.
    bool parseJsonObject(const QByteArray& payload, QJsonObject* object);

    // Reads a required non-negative JSON integer (no fraction, at most 2^53 - 1).
    // Returns false when the field is missing or of the wrong type.
    bool readUInt(const QJsonObject& object, const char* key, qint64* value);

    // As readUInt(), but a missing field yields defaultValue
    bool readOptionalUInt(const QJsonObject& object, const char* key, qint64 defaultValue, qint64* value);

    // A JSON integer that may be negative (such as an mtime before 1970); a missing field yields
    // defaultValue
    bool readOptionalInt(const QJsonObject& object, const char* key, qint64 defaultValue, qint64* value);

    bool readString(const QJsonObject& object, const char* key, QString* value);

    // A missing field yields defaultValue; a present field of another type is an error
    bool readOptionalBool(const QJsonObject& object, const char* key, bool defaultValue, bool* value);

    // One entry of a GET_FILE_LIST manifest
    struct ManifestEntry
    {
        qint64 index = 0;
        QString path;
        qint64 size = 0;
        qint64 mtime = 0;
        bool dir = false;
    };

    QByteArray encodeManifestEntry(const ManifestEntry& entry);
    bool parseManifestEntry(const QByteArray& line, ManifestEntry* entry);
}
