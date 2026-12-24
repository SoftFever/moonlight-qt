#pragma once

#include "channelengine.h"

#include <QMap>
#include <QMutex>

#include <atomic>

// SDL user event code the clipboard threads use to wake the stream's event loop
#define SDL_CODE_CLIPBOARD 300

namespace Clipboard
{
    // No revision of the Mac clipboard is known to be on the host
    const qint64 k_NothingSynced = -1;

    // Posted to the SDL thread with SDL_CODE_CLIPBOARD; data1 points to it and the receiver
    // deletes it
    struct SdlNotification
    {
        enum Kind
        {
            AckResolved,   // an ANNOUNCE_ACK for one of this client's pending generations
            ChannelOpened,
            ChannelClosed,
            Notice,        // show text on the status overlay for durationMs
            HideNotice,    // hide the notice with this serial, unless a newer one replaced it
        };

        explicit SdlNotification(Kind kind)
            : kind(kind) {}

        Kind kind;
        qint64 revision = -1;
        bool installed = false;
        bool hadFiles = false;
        QString text;
        int durationMs = 0;
        quint32 serial = 0;
    };

    // Posts to the SDL thread while its event loop runs; afterwards the notification is dropped
    void postToSdl(SdlNotification* notification);

    // The stream's SDL loop starts or stops taking SDL_CODE_CLIPBOARD events. Stopping drops
    // the ones still queued, and a new start makes hide timers of earlier notices harmless.
    void setSdlLoopRunning(bool running);

    // State the SDL, network and worker threads share. The mutex is only ever held for plain
    // reads and writes of these fields, never across I/O or a call into another component.
    struct SharedState
    {
        struct PendingAnnounce
        {
            qint64 revision;
            bool hasFiles;
        };

        QMutex mutex;

        // Channel, from HELLO_REPLY
        bool open = false;
        QString hostOs;
        bool hostToClient = false;
        bool clientToHost = false;
        bool files = false;
        qint64 maxItemSize = 0;
        qint64 maxTransferSize = 0;
        QStringList formats;

        // Client to host: the latest Mac revision the host holds or has superseded, the
        // announcements still waiting for their ACK, and the generation GET/LOCK serve
        qint64 syncedRevision = k_NothingSynced;
        qint64 nextGeneration = 1;
        QMap<qint64, PendingAnnounce> pending;
        qint64 currentGeneration = 0;
        qint64 currentRevision = -1;
        QStringList currentFormats;

        // Host to client: the host's latest announcement and whether it still has to be pulled
        qint64 hostGeneration = 0;
        QList<AnnouncedFormat> hostFormats;
        bool hostUnpulled = false;

        bool focused = false;

        // Bumped by every host ANNOUNCE or CLEAR and by every channel open or close; a pull or
        // installation started under an older value is abandoned
        std::atomic<qint64> hostEpoch { 0 };

        // Bumped when the channel opens or closes; worker operations started under an older
        // value are abandoned
        std::atomic<qint64> channelEpoch { 0 };

        std::atomic<bool> stopping { false };

        bool pendingCovers(qint64 revision) const
        {
            for (const PendingAnnounce& announce : pending) {
                if (announce.revision == revision) {
                    return true;
                }
            }
            return false;
        }
    };

    // Shows a short notice on the stream's status overlay. Callable from any thread: the notice
    // is posted to the SDL thread, the only one that touches the overlay.
    void showNotice(const QString& text, int durationMs = 4000);
}
