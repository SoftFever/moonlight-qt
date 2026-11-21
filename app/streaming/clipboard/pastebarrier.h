#pragma once

#include "SDL_compat.h"

#include <QList>
#include <QSet>

// Holds a paste shortcut in the stream window until the host confirms it holds the Mac
// clipboard's current contents, so the paste never runs against stale host data.
//
// It sits in front of the input handler on the SDL thread: every raw input event goes through
// filter() first. While a paste waits, the paste key-down and every later key, mouse-button and
// wheel event are held in order (mouse motion, touch and controller input pass, so the pointer
// and controllers never freeze). An installed ACK for the revision the paste was made against
// replays them; an error ACK, the 2 s deadline, focus loss or the channel closing drops the held
// paste keystrokes (and their key-ups) and replays the rest. Replayed events go straight to the
// input handler and are never filtered again.
class PasteBarrier
{
public:
    static const int k_AckDeadlineMs = 2000;

    enum class DropReason
    {
        Error,
        Timeout,
        FocusLost,
        ChannelClosed,
    };

    class Host
    {
    public:
        virtual ~Host() = default;

        // The channel is open and the effective policy allows client to host
        virtual bool barrierActive() = 0;

        // The Mac clipboard revision now, and the latest one the host is known to hold
        virtual qint64 currentRevision() = 0;
        virtual qint64 syncedRevision() = 0;

        // Makes sure an ANNOUNCE covering the clipboard's current revision is pending, and sets
        // *revision to the revision it covers (the clipboard may have moved on since it was read).
        // Returns false when that revision holds nothing that may be announced (concealed or
        // transient content); the paste then passes unchanged.
        virtual bool ensureAnnounced(qint64* revision) = 0;

        // Hands a held event to the input handler
        virtual void replayEvent(const SDL_Event& event) = 0;

        // A mapped paste key-down was intercepted before the shortcut mapper saw it
        virtual void mappedPasteIntercepted() = 0;

        virtual void pasteDropped(qint64 revision, DropReason reason) = 0;
    };

    explicit PasteBarrier(Host* host);

    void setMapperEnabled(bool enabled) { m_MapperEnabled = enabled; }

    // A Mac host pastes on Cmd+V, never on Ctrl+V
    void setMacHost(bool macHost) { m_MacHost = macHost; }

    // Returns true when the barrier took the event (held or dropped)
    bool filter(const SDL_Event& event, qint64 nowMs);

    // An ANNOUNCE_ACK for a generation that announced revision
    void ackResolved(qint64 revision, bool installed);

    void focusLost();
    void channelClosed();
    void tick(qint64 nowMs);

    bool isHolding() const { return m_Holding; }

    // Milliseconds until the deadline while holding, otherwise -1
    qint64 msUntilDeadline(qint64 nowMs) const;

    // A paste shortcut key-down: V with Cmd (mapper on) or physical Ctrl, Shift either way; for a
    // Mac host, V with Cmd alone
    static bool isPasteKeyDown(const SDL_Event& event, bool mapperEnabled, bool* mapped, bool macHost = false);

private:
    static bool isHeldType(const SDL_Event& event);
    void release();
    void drop(DropReason reason);

    Host* m_Host;
    bool m_MapperEnabled;
    bool m_MacHost;
    bool m_Holding;
    qint64 m_TargetRevision;
    qint64 m_DeadlineMs;
    QList<SDL_Event> m_Held;

    // Paste keys dropped while still physically down; their key-ups are swallowed too
    QSet<int> m_DroppedKeys;
};
