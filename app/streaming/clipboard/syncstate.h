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

    // A host files generation as this stream handled it, by channel epoch and generation (host
    // generations restart on every channel): being published, or installed at a Mac revision
    struct HostFilesMark
    {
        qint64 channelEpoch = -1;
        qint64 generation = -1;
        qint64 revision = -1;
    };

    enum class BringFilesAction
    {
        InProgress,  // still being published
        OnClipboard, // the host's current files are what the pasteboard holds
        Download,
    };

    // What Ctrl+Alt+Shift+H does about the host's current files generation. Only that
    // generation's own publication, still on the pasteboard, makes it a no-op: an older one that
    // is still installed does not stand in for a newer copy that could not be published.
    BringFilesAction bringFilesAction(const HostFilesMark& publishing, const HostFilesMark& installed,
                                      qint64 channelEpoch, qint64 generation, qint64 changeCount);

    // What the worker does with the outcome of publishing a host files generation
    struct FilesOutcomeAction
    {
        QString ack;              // ANNOUNCE_ACK status to send now, if any
        bool install = false;     // try to install it (the installation guards still apply)
        bool notInstalled = false; // tell the bridge its publication was not put on the pasteboard
        bool doneWaiting = false; // it was the generation being waited for
        bool clearUnpulled = false;
    };

    // An attempt is answered on the channel it was made on, whether or not the worker still waits
    // for it: one that failed with its status, and a publication of a generation the worker has
    // moved past with stale_generation. Nothing goes to a newer channel, where the same generation
    // number names something else.
    FilesOutcomeAction filesOutcomeAction(bool published, const QString& ackStatus, qint64 outcomeChannelEpoch,
                                          qint64 outcomeGeneration, qint64 outcomeHostEpoch,
                                          const HostFilesMark& waitingFor, qint64 waitingHostEpoch,
                                          qint64 channelEpoch, qint64 hostGeneration);
}
