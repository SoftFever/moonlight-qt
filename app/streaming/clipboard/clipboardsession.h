#pragma once

#include "channel.h"
#include "pastebarrier.h"

#include <QSet>

#include <functional>

class QThread;
class ClipboardWorker;
class FileProviderBridge;
class NvComputer;

// Clipboard sync for one stream, owned by Session on the SDL thread for as long as the stream
// window is open. It runs the channel and the worker on their own threads, keeps the paste
// barrier on the SDL thread, and turns the threads' notifications into barrier decisions and
// overlay notices.
//
// The SDL thread only posts to the other threads and reads the shared state under its short
// mutex; it never waits on them except for the bounded join at teardown.
class ClipboardSession : private PasteBarrier::Host
{
public:
    struct Options
    {
        bool hostToClient = true;
        bool clientToHost = true;
        bool files = true;
        bool mapMacShortcuts = true;
    };

    struct Callbacks
    {
        std::function<void(const SDL_Event&)> replayEvent;
        std::function<void()> consumeHeldCommand;

        // Called on the SDL thread each time the channel opens, with whether the host is a Mac
        std::function<void(bool)> hostKnown;
    };

    // Built on the SDL thread before the stream starts, because IdentityManager is not
    // thread-safe
    ClipboardSession(NvComputer* computer, const Options& options, const Callbacks& callbacks);
    ~ClipboardSession();

    // Raw input goes through here first; true means the barrier took the event
    bool filterInput(const SDL_Event& event);

    // Handles an SDL_CODE_CLIPBOARD user event on the SDL thread and takes ownership of its
    // payload. Notices are shown even when no clipboard session exists (session is null).
    static void dispatch(ClipboardSession* session, void* payload);

    void focusChanged(bool focused);
    void bringHostClipboard();

    // Advances the barrier's deadline and returns how long the event loop may wait
    int tick(int maxWaitMs);

private:
    void handleNotification(void* payload);

    bool barrierActive() override;
    qint64 currentRevision() override;
    qint64 syncedRevision() override;
    bool ensureAnnounced(qint64* revision) override;
    void replayEvent(const SDL_Event& event) override;
    void mappedPasteIntercepted() override;
    void pasteDropped(qint64 revision, PasteBarrier::DropReason reason) override;

    std::shared_ptr<Clipboard::SharedState> m_State;
    Callbacks m_Callbacks;
    PasteBarrier m_Barrier;

    QThread* m_ChannelThread;
    QThread* m_WorkerThread;
    QThread* m_BridgeThread = nullptr;
    ClipboardChannel* m_Channel;
    ClipboardWorker* m_Worker;
    FileProviderBridge* m_Bridge = nullptr;

    // Revisions whose paste was dropped while their files were still being copied
    QSet<qint64> m_FileDropRevisions;
};
