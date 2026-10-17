#include "syncstate.h"

namespace Clipboard
{

qint64 recordAnnouncement(SharedState& state, qint64 revision, const QStringList& formats, QStringList* announced)
{
    QMutexLocker lock(&state.mutex);
    if (!state.open || !state.clientToHost || !state.focused ||
            state.syncedRevision == revision || state.pendingCovers(revision)) {
        return 0;
    }

    announced->clear();
    bool hasFiles = false;
    for (const QString& format : formats) {
        if (!state.formats.contains(format)) {
            continue;
        }
        if (format == Mime::Files) {
            if (!state.files) {
                continue;
            }
            hasFiles = true;
        }
        announced->append(format);
    }

    qint64 generation = state.nextGeneration++;
    state.pending.insert(generation, { revision, hasFiles });
    state.currentGeneration = generation;
    state.currentRevision = revision;
    state.currentFormats = *announced;
    return generation;
}

AckResult resolveAck(SharedState& state, qint64 generation, const QString& status)
{
    QMutexLocker lock(&state.mutex);
    AckResult result;
    auto it = state.pending.find(generation);
    if (it == state.pending.end()) {
        return result;
    }

    result.known = true;
    result.revision = it->revision;
    result.hasFiles = it->hasFiles;
    result.installed = status == k_AckInstalled;
    state.pending.erase(it);

    if (result.installed) {
        if (state.syncedRevision == k_NothingSynced || result.revision > state.syncedRevision) {
            state.syncedRevision = result.revision;
        }
        state.hostUnpulled = false;
        state.hostFormats.clear();
        state.hostEpoch++;
    }
    return result;
}

bool recordHostAnnouncement(SharedState& state, qint64 generation, const QList<AnnouncedFormat>& formats)
{
    QMutexLocker lock(&state.mutex);
    if (generation <= state.hostGeneration) {
        return false;
    }
    state.hostGeneration = generation;
    state.hostFormats = formats;
    state.hostUnpulled = true;
    state.hostEpoch++;
    return true;
}

bool recordHostClear(SharedState& state, qint64 generation)
{
    QMutexLocker lock(&state.mutex);
    if (generation < state.hostGeneration) {
        return false;
    }

    // The host no longer holds what this client gave it (emptied, or another client owns it)
    state.syncedRevision = k_NothingSynced;
    state.hostUnpulled = false;
    state.hostFormats.clear();
    state.hostEpoch++;
    return true;
}

BringFilesAction bringFilesAction(const HostFilesMark& publishing, const HostFilesMark& installed,
                                  qint64 channelEpoch, qint64 generation, qint64 changeCount)
{
    if (publishing.channelEpoch == channelEpoch && publishing.generation == generation) {
        return BringFilesAction::InProgress;
    }
    if (installed.channelEpoch == channelEpoch && installed.generation == generation &&
            installed.revision == changeCount) {
        return BringFilesAction::OnClipboard;
    }
    return BringFilesAction::Download;
}

FilesOutcomeAction filesOutcomeAction(bool published, const QString& ackStatus, qint64 outcomeChannelEpoch,
                                      qint64 outcomeGeneration, qint64 outcomeHostEpoch,
                                      const HostFilesMark& waitingFor, qint64 waitingHostEpoch,
                                      qint64 channelEpoch, qint64 hostGeneration)
{
    FilesOutcomeAction action;
    bool current = waitingFor.channelEpoch == outcomeChannelEpoch && waitingFor.generation == outcomeGeneration &&
                   waitingHostEpoch == outcomeHostEpoch;
    action.doneWaiting = current;
    bool sameChannel = outcomeChannelEpoch >= 0 && outcomeChannelEpoch == channelEpoch;

    if (!published) {
        if (sameChannel) {
            action.ack = ackStatus;
            action.clearUnpulled = hostGeneration == outcomeGeneration;
        }
        return action;
    }
    if (current && sameChannel) {
        action.install = true;
        return action;
    }
    action.notInstalled = true;
    if (sameChannel) {
        action.ack = Error::StaleGeneration;
    }
    return action;
}

}
