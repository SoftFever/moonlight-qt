#pragma once

#include "clipboardstate.h"

// The clipboard sync rules that move SharedState on channel events, apart from any thread or
// socket so they can be tested with the channel engine and the paste barrier. Each function takes
// the state's mutex itself and does no I/O.
namespace Clipboard
{
    // Records a client announcement of a Mac revision. Returns the generation to send, with the
    // formats the effective policy lets it carry in *announced, or 0 when nothing is to be sent:
    // the channel is not open, client to host is off, the stream window does not have focus (a
    // background stream never offers the Mac clipboard), or the host already holds the revision
    // or a pending announcement covers it.
    qint64 recordAnnouncement(SharedState& state, qint64 revision, const QStringList& formats, QStringList* announced);

    struct AckResult
    {
        bool known = false;     // false for a generation never announced or already resolved
        qint64 revision = -1;
        bool installed = false;
        bool hasFiles = false;
    };

    // Resolves an ANNOUNCE_ACK. An installed generation becomes the synced revision and, since the
    // host now holds this client's content, supersedes the host's own last announcement: it is
    // forgotten and any pull of it is invalidated (the host sends no CLEAR to the channel it took
    // the clipboard from).
    AckResult resolveAck(SharedState& state, qint64 generation, const QString& status);

    // Records the host's announcement. Returns false for a generation not newer than the last.
    bool recordHostAnnouncement(SharedState& state, qint64 generation, const QList<AnnouncedFormat>& formats);

    // Applies a host CLEAR. Returns false for a generation older than the host's latest.
    bool recordHostClear(SharedState& state, qint64 generation);
}
