#include "protocol.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QtEndian>

#include <cmath>

namespace Clipboard
{

QStringList supportedFormats()
{
    return { Mime::Text, Mime::Html, Mime::Rtf, Mime::Png, Mime::Files };
}

QJsonObject buildHello(bool hostToClient, bool clientToHost, bool files, bool clipboardReadsDenied,
                       qint64 maxItemSize, qint64 maxTransferSize)
{
    QJsonArray formats;
    for (const QString& format : supportedFormats()) {
        formats.append(format);
    }

    return QJsonObject {
        { "version", 1 },
        { "os", "macos" },
        { "formats", formats },
        { "policy", QJsonObject {
              { "host_to_client", hostToClient },
              { "client_to_host", clientToHost && !clipboardReadsDenied },
              { "files", files },
          } },
        { "limits", QJsonObject {
              { "max_item_size", static_cast<double>(maxItemSize) },
              { "max_transfer_size", static_cast<double>(maxTransferSize) },
          } },
    };
}

FocusAction focusGainAction(qint64 changeCount, qint64 syncedRevision, bool clientToHost,
                            bool hostToClient, bool hostUnpulled)
{
    if (clientToHost && changeCount != syncedRevision) {
        return FocusAction::AnnounceClient;
    }
    if (hostToClient && hostUnpulled) {
        return FocusAction::InstallHost;
    }
    return FocusAction::None;
}

QByteArray encodeFrame(quint16 type, quint16 flags, quint32 streamId, const QByteArray& payload)
{
    Q_ASSERT(payload.size() <= k_MaxPayload);

    QByteArray frame(k_HeaderSize + payload.size(), Qt::Uninitialized);
    uchar* p = reinterpret_cast<uchar*>(frame.data());
    qToLittleEndian<quint32>(static_cast<quint32>(8 + payload.size()), p);
    qToLittleEndian<quint16>(type, p + 4);
    qToLittleEndian<quint16>(flags, p + 6);
    qToLittleEndian<quint32>(streamId, p + 8);
    if (!payload.isEmpty()) {
        memcpy(p + k_HeaderSize, payload.constData(), payload.size());
    }
    return frame;
}

QByteArray encodeJsonFrame(quint16 type, quint16 flags, quint32 streamId, const QJsonObject& object)
{
    return encodeFrame(type, flags, streamId, QJsonDocument(object).toJson(QJsonDocument::Compact));
}

void FrameDecoder::append(const QByteArray& data)
{
    // Drop consumed bytes before growing, so the buffer stays bounded by one frame plus a read
    if (m_Offset > 0 && m_Offset >= m_Buffer.size() / 2) {
        m_Buffer.remove(0, m_Offset);
        m_Offset = 0;
    }
    m_Buffer.append(data);
}

FrameDecoder::Result FrameDecoder::next(Frame* frame)
{
    if (buffered() < k_HeaderSize) {
        return NeedMore;
    }

    const uchar* p = reinterpret_cast<const uchar*>(m_Buffer.constData() + m_Offset);
    quint32 length = qFromLittleEndian<quint32>(p);
    if (length < 8 || length - 8 > static_cast<quint32>(k_MaxPayload)) {
        return Invalid;
    }

    qsizetype total = 4 + static_cast<qsizetype>(length);
    if (buffered() < total) {
        return NeedMore;
    }

    frame->type = qFromLittleEndian<quint16>(p + 4);
    frame->flags = qFromLittleEndian<quint16>(p + 6);
    frame->streamId = qFromLittleEndian<quint32>(p + 8);
    frame->payload = m_Buffer.mid(m_Offset + k_HeaderSize, length - 8);
    m_Offset += total;

    if (m_Offset == m_Buffer.size()) {
        m_Buffer.clear();
        m_Offset = 0;
    }
    return FrameReady;
}

bool parseJsonObject(const QByteArray& payload, QJsonObject* object)
{
    QJsonParseError error;
    QJsonDocument doc = QJsonDocument::fromJson(payload, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }
    *object = doc.object();
    return true;
}

static bool toUInt(const QJsonValue& value, qint64* out)
{
    if (!value.isDouble()) {
        return false;
    }

    double d = value.toDouble();
    if (!(d >= 0) || d > static_cast<double>(k_MaxJsonInteger) || std::floor(d) != d) {
        return false;
    }

    *out = static_cast<qint64>(d);
    return true;
}

bool readUInt(const QJsonObject& object, const char* key, qint64* value)
{
    return toUInt(object.value(QLatin1String(key)), value);
}

bool readOptionalUInt(const QJsonObject& object, const char* key, qint64 defaultValue, qint64* value)
{
    QJsonValue v = object.value(QLatin1String(key));
    if (v.isUndefined()) {
        *value = defaultValue;
        return true;
    }
    return toUInt(v, value);
}

bool readOptionalInt(const QJsonObject& object, const char* key, qint64 defaultValue, qint64* value)
{
    QJsonValue v = object.value(QLatin1String(key));
    if (v.isUndefined()) {
        *value = defaultValue;
        return true;
    }
    if (!v.isDouble()) {
        return false;
    }

    double d = v.toDouble();
    if (!(std::fabs(d) <= static_cast<double>(k_MaxJsonInteger)) || std::floor(d) != d) {
        return false;
    }
    *value = static_cast<qint64>(d);
    return true;
}

bool readString(const QJsonObject& object, const char* key, QString* value)
{
    QJsonValue v = object.value(QLatin1String(key));
    if (!v.isString()) {
        return false;
    }
    *value = v.toString();
    return true;
}

bool readOptionalBool(const QJsonObject& object, const char* key, bool defaultValue, bool* value)
{
    QJsonValue v = object.value(QLatin1String(key));
    if (v.isUndefined()) {
        *value = defaultValue;
        return true;
    }
    if (!v.isBool()) {
        return false;
    }
    *value = v.toBool();
    return true;
}

QByteArray encodeManifestEntry(const ManifestEntry& entry)
{
    QJsonObject object {
        { "index", static_cast<double>(entry.index) },
        { "path", entry.path },
        { "size", static_cast<double>(entry.size) },
        { "mtime", static_cast<double>(entry.mtime) },
        { "dir", entry.dir },
    };
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}

bool parseManifestEntry(const QByteArray& line, ManifestEntry* entry)
{
    QJsonObject object;
    if (!parseJsonObject(line, &object)) {
        return false;
    }

    return readUInt(object, "index", &entry->index) &&
           readString(object, "path", &entry->path) &&
           readUInt(object, "size", &entry->size) &&
           readOptionalInt(object, "mtime", 0, &entry->mtime) &&
           readOptionalBool(object, "dir", false, &entry->dir);
}

}
