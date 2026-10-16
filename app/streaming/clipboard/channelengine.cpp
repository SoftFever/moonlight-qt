#include "channelengine.h"

#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>

namespace Clipboard
{

static const int k_MaxUpgradeHeaderBytes = 16384;

int ChannelEngine::conflictRetryDelayMs(int attempt)
{
    // The host registers the stream a moment after it starts
    static const int delays[] = { 500, 1000, 2000, 4000, 4000 };
    return attempt >= 0 && attempt < static_cast<int>(sizeof(delays) / sizeof(delays[0])) ? delays[attempt] : -1;
}

ChannelEngine::ChannelEngine(Listener* listener, const QString& hostHeader, const QJsonObject& hello)
    : m_Listener(listener),
      m_HostHeader(hostHeader),
      m_Hello(hello)
{
}

void ChannelEngine::start(qint64 nowMs)
{
    Q_ASSERT(m_State == Idle);

    // No body and nothing else until the 101 arrives: the host does not read bytes sent early
    QByteArray request = "GET /clipboard HTTP/1.1\r\n"
                         "Host: " + m_HostHeader.toUtf8() + "\r\n"
                         "Connection: Upgrade\r\n"
                         "Upgrade: sunshine-clipboard\r\n"
                         "Sunshine-Clipboard-Version: 1\r\n"
                         "\r\n";
    m_ControlQueue.append(request);
    m_State = AwaitingUpgrade;
    m_NowMs = nowMs;
    m_StateSinceMs = nowMs;
    m_LastReceivedMs = nowMs;
}

void ChannelEngine::feed(const QByteArray& data, qint64 nowMs)
{
    m_NowMs = nowMs;
    if (m_State == Closed || m_State == Idle || data.isEmpty()) {
        return;
    }

    m_LastReceivedMs = nowMs;

    QByteArray frames;
    if (m_State == AwaitingUpgrade) {
        m_UpgradeBuffer.append(data);
        if (!parseUpgradeResponse(nowMs)) {
            return;
        }

        // Anything after the response header is already part of the framed stream
        frames = m_UpgradeBuffer;
        m_UpgradeBuffer.clear();
    }
    else {
        frames = data;
    }

    m_Decoder.append(frames);

    Frame frame;
    while (m_State != Closed) {
        FrameDecoder::Result result = m_Decoder.next(&frame);
        if (result == FrameDecoder::NeedMore) {
            break;
        }
        else if (result == FrameDecoder::Invalid) {
            fail(Error::LimitExceeded, "Frame length out of range");
            break;
        }

        handleFrame(frame, nowMs);
    }

    requestMoreData();
}

bool ChannelEngine::parseUpgradeResponse(qint64 nowMs)
{
    int headerEnd = m_UpgradeBuffer.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        if (m_UpgradeBuffer.size() > k_MaxUpgradeHeaderBytes) {
            finishClose("Upgrade response header too large", 0);
        }
        return false;
    }

    QByteArray header = m_UpgradeBuffer.left(headerEnd);

    QList<QByteArray> lines = header.split('\n');
    QList<QByteArray> statusParts = lines.value(0).trimmed().split(' ');
    bool ok = false;
    int status = statusParts.value(1).toInt(&ok);
    if (!statusParts.value(0).startsWith("HTTP/1.") || !ok) {
        finishClose("Malformed upgrade response", 0);
        return false;
    }

    QHash<QByteArray, QByteArray> headers;
    for (int i = 1; i < lines.size(); i++) {
        QByteArray line = lines[i].trimmed();
        int colon = line.indexOf(':');
        if (colon > 0) {
            headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
    }

    if (status == 200) {
        // The host's TLS client check refuses a client it does not accept (not paired, or
        // disabled) before the upgrade handler, the GameStream way: HTTP 200 with the real
        // status in the XML body's status_code
        qint64 length = headers.value("content-length").toLongLong(&ok);
        if (!ok || length > k_MaxUpgradeHeaderBytes) {
            finishClose("Host refused the clipboard channel", status);
            return false;
        }
        if (m_UpgradeBuffer.size() - (headerEnd + 4) < length) {
            // The rest of the body is still on its way
            return false;
        }

        QRegularExpressionMatch match = QRegularExpression("status_code=\"(\\d+)\"")
                                            .match(QString::fromUtf8(m_UpgradeBuffer.mid(headerEnd + 4, length)));
        int xmlStatus = match.hasMatch() ? match.captured(1).toInt() : status;
        finishClose(QString("Host refused the clipboard channel (status %1)").arg(xmlStatus), xmlStatus);
        return false;
    }

    if (status != 101) {
        finishClose(QString("Host refused the clipboard channel (HTTP %1)").arg(status), status);
        return false;
    }

    m_UpgradeBuffer.remove(0, headerEnd + 4);

    bool upgradeHeader = headers.value("upgrade").toLower() == "sunshine-clipboard";

    if (!upgradeHeader) {
        finishClose("Upgrade response for another protocol", 0);
        return false;
    }

    m_State = AwaitingHelloReply;
    m_StateSinceMs = nowMs;
    m_LastPingMs = nowMs;
    queueControl(MsgHello, 0, m_Hello);
    return true;
}

void ChannelEngine::handleFrame(const Frame& frame, qint64 nowMs)
{
    if (m_State == AwaitingHelloReply && frame.type != MsgHelloReply) {
        fail(Error::BadRequest, "Expected HELLO_REPLY");
        return;
    }

    if (frame.type == MsgData) {
        handleData(frame, nowMs);
        return;
    }

    switch (frame.type) {
    case MsgHello:
    case MsgHelloReply:
    case MsgAnnounce:
    case MsgAnnounceAck:
    case MsgClear:
    case MsgUnlock:
    case MsgPing:
    case MsgPong:
    {
        // Channel messages belong to stream 0; on a request stream they would act on the wrong
        // thing (an ACK releasing a held paste, say)
        if (frame.streamId != 0) {
            fail(Error::BadRequest, "Channel message on a stream");
            return;
        }

        QJsonObject object;
        if (!parseJsonObject(frame.payload, &object)) {
            fail(Error::BadRequest, "Malformed control message");
            return;
        }
        if (frame.type == MsgHelloReply) {
            handleHelloReply(object, nowMs);
        }
        else {
            handleChannelMessage(frame, object);
        }
        break;
    }

    case MsgGet:
    case MsgLock:
    case MsgGetFileList:
    case MsgGetFile:
        handlePeerRequest(frame, nowMs);
        break;

    case MsgLockReply:
    {
        auto it = m_Requests.find(frame.streamId);
        if (it == m_Requests.end()) {
            // Late reply to a cancelled request
            return;
        }
        if (it->type != MsgLock) {
            endRequestWithError(frame.streamId, Error::BadRequest, "LOCK_REPLY on a non-LOCK stream", true);
            return;
        }

        QJsonObject reply;
        qint64 dummy;
        if (!parseJsonObject(frame.payload, &reply) ||
                !readUInt(reply, "lease", &dummy) ||
                !readUInt(reply, "count", &dummy) ||
                !readUInt(reply, "total_bytes", &dummy)) {
            endRequestWithError(frame.streamId, Error::BadRequest, "Malformed LOCK_REPLY", false);
            return;
        }

        m_Requests.erase(it);
        m_Listener->engineLockReply(frame.streamId, reply);
        break;
    }

    case MsgCredit:
    {
        QJsonObject object;
        qint64 bytes;
        if (!parseJsonObject(frame.payload, &object) || !readUInt(object, "bytes", &bytes)) {
            fail(Error::BadRequest, "Malformed CREDIT");
            return;
        }

        auto it = m_Responses.find(frame.streamId);
        if (it != m_Responses.end()) {
            it->credit = std::min(it->credit + bytes, k_MaxJsonInteger);
            it->lastProgressMs = nowMs;
        }
        break;
    }

    case MsgCancel:
        if (m_Responses.contains(frame.streamId)) {
            endResponse(frame.streamId);
            m_Listener->engineRequestCancelled(frame.streamId);
        }
        break;

    case MsgError:
    {
        QJsonObject object;
        QString code, message;
        parseJsonObject(frame.payload, &object);
        readString(object, "code", &code);
        readString(object, "message", &message);

        if (frame.streamId == 0) {
            finishClose(QString("Host closed the clipboard channel: %1 %2").arg(code, message), 0);
        }
        else if (m_Requests.contains(frame.streamId)) {
            m_Requests.remove(frame.streamId);
            m_Listener->engineResponseError(frame.streamId, code, message);
        }
        else if (m_Responses.contains(frame.streamId)) {
            endResponse(frame.streamId);
            m_Listener->engineRequestCancelled(frame.streamId);
        }
        break;
    }

    default:
        // Unknown types are ignored for forward compatibility
        break;
    }
}

void ChannelEngine::handleHelloReply(const QJsonObject& object, qint64 nowMs)
{
    if (m_State != AwaitingHelloReply) {
        fail(Error::BadRequest, "Unexpected HELLO_REPLY");
        return;
    }

    qint64 version;
    if (!readUInt(object, "version", &version) || version != 1) {
        fail(Error::BadRequest, "Unsupported version");
        return;
    }

    // Optional fields may be missing, but a field of the wrong type is a malformed HELLO_REPLY
    QJsonValue formatsValue = object.value("formats");
    QJsonValue policyValue = object.value("policy");
    QJsonValue limitsValue = object.value("limits");
    QJsonValue osValue = object.value("os");
    if ((!formatsValue.isUndefined() && !formatsValue.isArray()) ||
            (!policyValue.isUndefined() && !policyValue.isObject()) ||
            (!limitsValue.isUndefined() && !limitsValue.isObject()) ||
            (!osValue.isUndefined() && !osValue.isString())) {
        fail(Error::BadRequest, "Malformed HELLO_REPLY");
        return;
    }

    HelloReply reply;
    reply.os = osValue.toString();

    const QJsonArray formats = formatsValue.toArray();
    for (const QJsonValue& format : formats) {
        if (!format.isString()) {
            fail(Error::BadRequest, "Malformed HELLO_REPLY formats");
            return;
        }
        reply.formats.append(format.toString());
    }

    QJsonObject policy = policyValue.toObject();
    QJsonObject limits = limitsValue.toObject();
    QJsonObject helloLimits = m_Hello.value("limits").toObject();
    qint64 ourItem = static_cast<qint64>(helloLimits.value("max_item_size").toDouble());
    qint64 ourTransfer = static_cast<qint64>(helloLimits.value("max_transfer_size").toDouble());

    if (!readOptionalBool(policy, "host_to_client", false, &reply.hostToClient) ||
            !readOptionalBool(policy, "client_to_host", false, &reply.clientToHost) ||
            !readOptionalBool(policy, "files", false, &reply.files) ||
            !readOptionalUInt(limits, "max_item_size", ourItem, &reply.maxItemSize) ||
            !readOptionalUInt(limits, "max_transfer_size", ourTransfer, &reply.maxTransferSize) ||
            !readOptionalBool(object, "host_clipboard", false, &reply.hostClipboard)) {
        fail(Error::BadRequest, "Malformed HELLO_REPLY");
        return;
    }

    // The effective values are never above what this client asked for
    reply.hostToClient = reply.hostToClient && m_Hello.value("policy").toObject().value("host_to_client").toBool();
    reply.clientToHost = reply.clientToHost && m_Hello.value("policy").toObject().value("client_to_host").toBool();
    reply.files = reply.files && m_Hello.value("policy").toObject().value("files").toBool();
    reply.maxItemSize = std::min(reply.maxItemSize, ourItem);
    reply.maxTransferSize = std::min(reply.maxTransferSize, ourTransfer);

    m_State = Open;
    m_StateSinceMs = nowMs;
    m_Listener->engineOpened(reply);
}

void ChannelEngine::handleChannelMessage(const Frame& frame, const QJsonObject& object)
{
    switch (frame.type) {
    case MsgHello:
        fail(Error::BadRequest, "HELLO from the host");
        return;

    case MsgAnnounce:
        handleAnnounce(object);
        return;

    case MsgAnnounceAck:
    {
        qint64 generation;
        QString status;
        if (!readUInt(object, "generation", &generation) || !readString(object, "status", &status)) {
            fail(Error::BadRequest, "Malformed ANNOUNCE_ACK");
            return;
        }
        m_Listener->engineAnnounceAck(generation, status);
        return;
    }

    case MsgClear:
    {
        qint64 generation;
        if (!readUInt(object, "generation", &generation)) {
            fail(Error::BadRequest, "Malformed CLEAR");
            return;
        }
        m_Listener->engineClear(generation);
        return;
    }

    case MsgUnlock:
    {
        qint64 lease;
        if (!readUInt(object, "lease", &lease)) {
            fail(Error::BadRequest, "Malformed UNLOCK");
            return;
        }
        m_Listener->engineUnlock(lease);
        return;
    }

    case MsgPing:
    {
        qint64 nonce;
        if (!readUInt(object, "nonce", &nonce)) {
            fail(Error::BadRequest, "Malformed PING");
            return;
        }
        queueControl(MsgPong, 0, QJsonObject { { "nonce", static_cast<double>(nonce) } });
        return;
    }

    default:
        // PONG only proves the host is alive, which receiving it already recorded
        return;
    }
}

void ChannelEngine::handleAnnounce(const QJsonObject& object)
{
    qint64 generation;
    QJsonValue formatsValue = object.value("formats");
    if (!readUInt(object, "generation", &generation) || !formatsValue.isArray()) {
        fail(Error::BadRequest, "Malformed ANNOUNCE");
        return;
    }

    QJsonArray formatsArray = formatsValue.toArray();
    if (formatsArray.size() > k_MaxAnnounceFormats) {
        sendAnnounceAck(generation, Error::BadRequest);
        return;
    }

    QList<AnnouncedFormat> formats;
    for (const QJsonValue& value : std::as_const(formatsArray)) {
        QJsonObject formatObject = value.toObject();
        AnnouncedFormat format;
        if (!value.isObject() ||
                !readString(formatObject, "mime", &format.mime) ||
                !readOptionalUInt(formatObject, "size", -1, &format.size)) {
            fail(Error::BadRequest, "Malformed ANNOUNCE format");
            return;
        }
        if (format.mime.toUtf8().size() > k_MaxMimeLength) {
            sendAnnounceAck(generation, Error::BadRequest);
            return;
        }
        formats.append(format);
    }

    m_Listener->engineAnnounce(generation, formats);
}

void ChannelEngine::handlePeerRequest(const Frame& frame, qint64 nowMs)
{
    // Host streams are even, non-zero and never reused
    if (frame.streamId == 0 || (frame.streamId & 1) != 0 || !claimPeerStream(frame.streamId)) {
        fail(Error::BadRequest, "Invalid stream id for a host request");
        return;
    }

    Response response;
    response.type = frame.type;
    response.lastProgressMs = nowMs;

    if (m_Responses.size() >= k_MaxConcurrentStreams) {
        queueControl(MsgError, frame.streamId,
                     QJsonObject { { "code", Error::Busy }, { "message", "Too many concurrent requests" } },
                     k_FlagEnd);
        return;
    }

    QJsonObject request;
    if (!parseJsonObject(frame.payload, &request)) {
        queueControl(MsgError, frame.streamId,
                     QJsonObject { { "code", Error::BadRequest }, { "message", "Malformed request" } },
                     k_FlagEnd);
        return;
    }

    m_Responses.insert(frame.streamId, response);
    m_ResponseOrder.append(frame.streamId);
    m_Listener->engineRequest(frame.streamId, frame.type, request);
}

bool ChannelEngine::claimPeerStream(quint32 streamId)
{
    if (streamId <= m_PeerStreamFloor || m_SeenPeerStreams.contains(streamId)) {
        return false;
    }

    // Ids below the floor are all used; only ids above a gap are remembered one by one, so a
    // host numbering its streams in order (as Sunshine does) keeps this set empty
    m_SeenPeerStreams.insert(streamId);
    while (m_SeenPeerStreams.remove(m_PeerStreamFloor + 2)) {
        m_PeerStreamFloor += 2;
    }
    return true;
}

void ChannelEngine::handleData(const Frame& frame, qint64 nowMs)
{
    auto it = m_Requests.find(frame.streamId);
    if (it == m_Requests.end()) {
        // Frames still in flight for a request that was cancelled or failed
        return;
    }

    Request& request = *it;
    request.received += frame.payload.size();
    request.lastProgressMs = nowMs;

    if (request.received > request.granted) {
        fail(Error::LimitExceeded, "DATA beyond granted credit");
        return;
    }

    if (request.maxBytes > 0 && request.received > request.maxBytes) {
        endRequestWithError(frame.streamId, Error::TooLarge, "Response exceeds the size limit", true);
        return;
    }

    if (request.exactLength >= 0 &&
            (request.received > request.exactLength || (frame.isEnd() && request.received != request.exactLength))) {
        endRequestWithError(frame.streamId, Error::IoError, "Response length differs from the request", !frame.isEnd());
        return;
    }

    bool end = frame.isEnd();
    if (end) {
        m_Requests.erase(it);
    }

    m_Listener->engineResponseData(frame.streamId, frame.payload, end);
}

void ChannelEngine::endRequestWithError(quint32 streamId, const QString& code, const QString& message, bool sendCancel)
{
    if (!m_Requests.remove(streamId)) {
        return;
    }
    if (sendCancel) {
        queueControl(MsgCancel, streamId, QJsonObject());
    }
    m_Listener->engineResponseError(streamId, code, message);
}

void ChannelEngine::endResponse(quint32 streamId)
{
    m_Responses.remove(streamId);
    m_ResponseOrder.removeOne(streamId);
}

void ChannelEngine::tick(qint64 nowMs)
{
    m_NowMs = nowMs;
    if (m_State == Closed || m_State == Idle) {
        return;
    }

    if (m_State == AwaitingUpgrade || m_State == AwaitingHelloReply) {
        if (nowMs - m_StateSinceMs >= k_HelloTimeoutMs) {
            finishClose("Timed out opening the clipboard channel", 0);
        }
        return;
    }

    if (nowMs - m_LastReceivedMs >= k_IdleTimeoutMs) {
        finishClose("Clipboard channel idle timeout", 0);
        return;
    }

    if (nowMs - m_LastPingMs >= k_PingIntervalMs) {
        m_LastPingMs = nowMs;
        queueControl(MsgPing, 0, QJsonObject { { "nonce", static_cast<double>(m_NextNonce++) } });
    }

    QList<quint32> stalledRequests;
    for (auto it = m_Requests.cbegin(); it != m_Requests.cend(); ++it) {
        if (nowMs - it->lastProgressMs >= k_StreamNoProgressMs) {
            stalledRequests.append(it.key());
        }
    }
    for (quint32 streamId : std::as_const(stalledRequests)) {
        endRequestWithError(streamId, Error::IoError, "No progress", true);
    }

    QList<quint32> stalledResponses;
    for (auto it = m_Responses.cbegin(); it != m_Responses.cend(); ++it) {
        if (nowMs - it->lastProgressMs >= k_StreamNoProgressMs) {
            stalledResponses.append(it.key());
        }
    }
    for (quint32 streamId : std::as_const(stalledResponses)) {
        endResponse(streamId);
        queueControl(MsgError, streamId,
                     QJsonObject { { "code", Error::IoError }, { "message", "No progress" } },
                     k_FlagEnd);
        m_Listener->engineRequestCancelled(streamId);
    }
}

qint64 ChannelEngine::nextDeadline() const
{
    if (m_State == AwaitingUpgrade || m_State == AwaitingHelloReply) {
        return m_StateSinceMs + k_HelloTimeoutMs;
    }
    if (m_State != Open) {
        return std::numeric_limits<qint64>::max();
    }

    qint64 deadline = std::min(m_LastReceivedMs + k_IdleTimeoutMs, m_LastPingMs + k_PingIntervalMs);
    for (const Request& request : m_Requests) {
        deadline = std::min(deadline, request.lastProgressMs + k_StreamNoProgressMs);
    }
    for (const Response& response : m_Responses) {
        deadline = std::min(deadline, response.lastProgressMs + k_StreamNoProgressMs);
    }
    return deadline;
}

QByteArray ChannelEngine::takeOutput(qint64 maxBytes, qint64 nowMs)
{
    m_NowMs = nowMs;
    QByteArray output;

    while (!m_ControlQueue.isEmpty() && (output.isEmpty() || output.size() < maxBytes)) {
        output.append(m_ControlQueue.takeFirst());
    }

    // DATA round-robins over response streams, each within its credit
    bool progress = true;
    while (progress && (output.isEmpty() || output.size() < maxBytes) && m_State == Open) {
        progress = false;
        for (int i = 0; i < m_ResponseOrder.size() && (output.isEmpty() || output.size() < maxBytes); i++) {
            quint32 streamId = m_ResponseOrder[i];
            Response& response = m_Responses[streamId];

            qint64 chunk = std::min<qint64>({ static_cast<qint64>(response.pending.size()),
                                              static_cast<qint64>(k_MaxPayload),
                                              response.credit });
            bool last = response.endQueued && chunk == response.pending.size();
            if (chunk == 0 && !last) {
                continue;
            }

            output.append(encodeFrame(MsgData, last ? k_FlagEnd : 0, streamId, response.pending.left(chunk)));
            response.pending.remove(0, chunk);
            response.credit -= chunk;
            response.lastProgressMs = nowMs;
            progress = true;

            if (last) {
                endResponse(streamId);
                i--;
            }
        }
    }

    requestMoreData();
    return output;
}

bool ChannelEngine::hasOutput() const
{
    if (!m_ControlQueue.isEmpty()) {
        return true;
    }
    if (m_State != Open) {
        return false;
    }
    for (const Response& response : m_Responses) {
        if ((response.credit > 0 && !response.pending.isEmpty()) ||
                (response.endQueued && response.pending.isEmpty())) {
            return true;
        }
    }
    return false;
}

qint64 ChannelEngine::totalBacklog() const
{
    qint64 total = 0;
    for (const Response& response : m_Responses) {
        total += response.pending.size();
    }
    return total;
}

void ChannelEngine::requestMoreData()
{
    if (m_State != Open || totalBacklog() >= k_WriteQueueCap) {
        return;
    }

    QList<quint32> wanting;
    for (auto it = m_Responses.begin(); it != m_Responses.end(); ++it) {
        if (!it->endQueued && !it->wantRequested && it->pending.size() < k_StreamLowWater) {
            it->wantRequested = true;
            wanting.append(it.key());
        }
    }
    for (quint32 streamId : std::as_const(wanting)) {
        if (m_Responses.contains(streamId)) {
            m_Listener->engineWantData(streamId);
        }
    }
}

void ChannelEngine::abort(const QString& reason)
{
    if (m_State != Closed) {
        finishClose(reason, 0);
    }
}

void ChannelEngine::queueControl(quint16 type, quint32 streamId, const QJsonObject& object, quint16 flags)
{
    m_ControlQueue.append(encodeJsonFrame(type, flags, streamId, object));
}

void ChannelEngine::fail(const char* code, const QString& message)
{
    if (m_State == Closed) {
        return;
    }

    // The ERROR goes out ahead of anything still queued; the transport flushes it before closing
    m_ControlQueue.clear();
    queueControl(MsgError, 0, QJsonObject { { "code", code }, { "message", message } });
    finishClose(QString("Clipboard protocol error: %1 (%2)").arg(code, message), 0);
}

void ChannelEngine::finishClose(const QString& reason, int httpStatus)
{
    if (m_State == Closed) {
        return;
    }

    m_State = Closed;
    m_Requests.clear();
    m_Responses.clear();
    m_ResponseOrder.clear();
    m_Listener->engineClosed(reason, httpStatus);
}

void ChannelEngine::sendAnnounce(qint64 generation, const QStringList& mimes)
{
    if (m_State != Open) {
        return;
    }

    QJsonArray formats;
    for (const QString& mime : mimes) {
        formats.append(QJsonObject { { "mime", mime } });
    }
    queueControl(MsgAnnounce, 0, QJsonObject { { "generation", static_cast<double>(generation) }, { "formats", formats } });
}

void ChannelEngine::sendAnnounceAck(qint64 generation, const QString& status)
{
    if (m_State == Open) {
        queueControl(MsgAnnounceAck, 0, QJsonObject { { "generation", static_cast<double>(generation) }, { "status", status } });
    }
}

void ChannelEngine::sendClear(qint64 generation)
{
    if (m_State == Open) {
        queueControl(MsgClear, 0, QJsonObject { { "generation", static_cast<double>(generation) } });
    }
}

void ChannelEngine::sendUnlock(qint64 lease)
{
    if (m_State == Open) {
        queueControl(MsgUnlock, 0, QJsonObject { { "lease", static_cast<double>(lease) } });
    }
}

quint32 ChannelEngine::sendRequest(quint16 type, const QJsonObject& request, qint64 maxBytes, qint64 exactLength)
{
    if (m_State != Open) {
        return 0;
    }

    quint32 streamId = m_NextStreamId;
    m_NextStreamId += 2;

    Request entry;
    entry.type = type;
    entry.maxBytes = maxBytes;
    entry.exactLength = exactLength;
    entry.lastProgressMs = m_NowMs;
    m_Requests.insert(streamId, entry);

    queueControl(type, streamId, request);
    return streamId;
}

void ChannelEngine::cancelRequest(quint32 streamId)
{
    if (m_Requests.remove(streamId) && m_State == Open) {
        queueControl(MsgCancel, streamId, QJsonObject());
    }
}

void ChannelEngine::grantCredit(quint32 streamId, qint64 bytes)
{
    auto it = m_Requests.find(streamId);
    if (it == m_Requests.end() || bytes <= 0 || m_State != Open) {
        return;
    }
    it->granted += bytes;
    queueControl(MsgCredit, streamId, QJsonObject { { "bytes", static_cast<double>(bytes) } });
}

void ChannelEngine::respondData(quint32 streamId, const QByteArray& data, bool end)
{
    auto it = m_Responses.find(streamId);
    if (it == m_Responses.end() || it->endQueued) {
        return;
    }
    it->pending.append(data);
    it->endQueued = end;
    it->wantRequested = false;
    it->lastProgressMs = m_NowMs;
}

void ChannelEngine::respondLockReply(quint32 streamId, const QJsonObject& reply)
{
    if (!m_Responses.contains(streamId)) {
        return;
    }
    endResponse(streamId);
    queueControl(MsgLockReply, streamId, reply, k_FlagEnd);
}

void ChannelEngine::respondError(quint32 streamId, const QString& code, const QString& message)
{
    if (!m_Responses.contains(streamId)) {
        return;
    }
    endResponse(streamId);
    queueControl(MsgError, streamId, QJsonObject { { "code", code }, { "message", message } }, k_FlagEnd);
}

qint64 ChannelEngine::responseBacklog(quint32 streamId) const
{
    auto it = m_Responses.constFind(streamId);
    return it == m_Responses.cend() ? 0 : it->pending.size();
}

}
