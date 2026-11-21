#include "pastebarrier.h"

PasteBarrier::PasteBarrier(Host* host)
    : m_Host(host),
      m_MapperEnabled(false),
      m_MacHost(false),
      m_Holding(false),
      m_TargetRevision(-1),
      m_DeadlineMs(0)
{
}

bool PasteBarrier::isPasteKeyDown(const SDL_Event& event, bool mapperEnabled, bool* mapped, bool macHost)
{
    if (event.type != SDL_KEYDOWN || event.key.repeat || event.key.keysym.scancode != SDL_SCANCODE_V) {
        return false;
    }

    Uint16 mod = event.key.keysym.mod;
    if (macHost) {
        *mapped = mapperEnabled;
        return (mod & KMOD_GUI) && !(mod & (KMOD_CTRL | KMOD_ALT));
    }
    if (mapperEnabled && (mod & KMOD_GUI) && !(mod & (KMOD_CTRL | KMOD_ALT))) {
        *mapped = true;
        return true;
    }
    if ((mod & KMOD_CTRL) && !(mod & (KMOD_GUI | KMOD_ALT))) {
        *mapped = false;
        return true;
    }
    return false;
}

bool PasteBarrier::isHeldType(const SDL_Event& event)
{
    switch (event.type) {
    case SDL_KEYDOWN:
    case SDL_KEYUP:
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
    case SDL_MOUSEWHEEL:
        return true;
    default:
        return false;
    }
}

bool PasteBarrier::filter(const SDL_Event& event, qint64 nowMs)
{
    if (event.type == SDL_KEYUP && m_DroppedKeys.contains(event.key.keysym.scancode)) {
        m_DroppedKeys.remove(event.key.keysym.scancode);
        return true;
    }

    bool mapped = false;
    bool paste = isPasteKeyDown(event, m_MapperEnabled, &mapped, m_MacHost);

    if (m_Holding) {
        if (!isHeldType(event)) {
            return false;
        }
        if (paste && mapped) {
            m_Host->mappedPasteIntercepted();
        }
        // Later pastes join the queue and share the first paste's deadline
        m_Held.append(event);
        return true;
    }

    if (!paste || !m_Host->barrierActive()) {
        return false;
    }

    qint64 revision = m_Host->currentRevision();
    if (revision == m_Host->syncedRevision() || !m_Host->ensureAnnounced(&revision) ||
            revision == m_Host->syncedRevision()) {
        return false;
    }

    if (mapped) {
        m_Host->mappedPasteIntercepted();
    }

    m_Holding = true;
    m_TargetRevision = revision;
    m_DeadlineMs = nowMs + k_AckDeadlineMs;
    m_Held.append(event);
    return true;
}

void PasteBarrier::ackResolved(qint64 revision, bool installed)
{
    if (!m_Holding || revision != m_TargetRevision) {
        return;
    }

    if (installed) {
        release();
    }
    else {
        drop(DropReason::Error);
    }
}

void PasteBarrier::focusLost()
{
    if (m_Holding) {
        drop(DropReason::FocusLost);
    }
}

void PasteBarrier::channelClosed()
{
    if (m_Holding) {
        drop(DropReason::ChannelClosed);
    }
}

void PasteBarrier::tick(qint64 nowMs)
{
    if (m_Holding && nowMs >= m_DeadlineMs) {
        drop(DropReason::Timeout);
    }
}

qint64 PasteBarrier::msUntilDeadline(qint64 nowMs) const
{
    if (!m_Holding) {
        return -1;
    }
    return m_DeadlineMs > nowMs ? m_DeadlineMs - nowMs : 0;
}

void PasteBarrier::release()
{
    QList<SDL_Event> held;
    held.swap(m_Held);
    m_Holding = false;
    m_TargetRevision = -1;

    for (const SDL_Event& event : std::as_const(held)) {
        m_Host->replayEvent(event);
    }
}

void PasteBarrier::drop(DropReason reason)
{
    QList<SDL_Event> held;
    held.swap(m_Held);
    qint64 revision = m_TargetRevision;
    m_Holding = false;
    m_TargetRevision = -1;

    QSet<int> droppedDown;
    for (const SDL_Event& event : std::as_const(held)) {
        bool mapped;
        if (isPasteKeyDown(event, m_MapperEnabled, &mapped)) {
            droppedDown.insert(event.key.keysym.scancode);
            continue;
        }
        if (event.type == SDL_KEYUP && droppedDown.contains(event.key.keysym.scancode)) {
            droppedDown.remove(event.key.keysym.scancode);
            continue;
        }
        m_Host->replayEvent(event);
    }

    // Paste keys still physically down lose their key-up when it arrives
    m_DroppedKeys.unite(droppedDown);

    m_Host->pasteDropped(revision, reason);
}
