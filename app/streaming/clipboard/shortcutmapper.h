#pragma once

#include "SDL_compat.h"

#include <QSet>

// Sends the macOS clipboard and editing shortcuts (Cmd+C/X/V/A/Z) to the host as their Ctrl
// equivalents, with real Ctrl key-down and key-up events around the key, keeping any Shift or
// Alt the user holds (Cmd+Shift+V becomes Ctrl+Shift+V, a Linux terminal's paste).
//
// With system key capture off, the input handler never sends Cmd, so a mapped chord is simply
// substituted. With capture on, Cmd is sent as the Windows/Meta key, so its key-down is held
// back until the next key: a mapped key turns it into the Ctrl chord and Cmd is never sent; any
// other key first sends the held Cmd key-down; releasing Cmd alone sends a Cmd tap.
//
// A Mac host gets the shortcuts as Cmd shortcuts instead. With capture on, Cmd already reaches
// it as its Command key, so the mapper stands aside; with capture off, a mapped chord goes out
// with a Cmd key-down and key-up around the key in place of Ctrl.
//
// The mapper works inline on the SDL thread and only ever calls its sink; it never synthesizes
// SDL events, so the paste barrier in front of it never sees its output.
class ShortcutMapper
{
public:
    class Sink
    {
    public:
        virtual ~Sink() = default;

        // keyCode is a Windows virtual key with the 0x8000 flag the input handler uses
        virtual void sendMappedKey(short keyCode, bool down, char modifiers) = 0;
    };

    // The key the mapped shortcuts use on the host
    enum class HostKey
    {
        Control,
        Command,  // a Mac host
    };

    explicit ShortcutMapper(Sink* sink);

    void setEnabled(bool enabled);
    bool isEnabled() const { return m_Enabled; }

    // A chord already down finishes with the key it started with
    void setHostKey(HostKey key);

    // Returns true when the mapper handled the event and the input handler must not send it.
    // When it returns false the event takes the normal path (possibly after the mapper sent a
    // held Cmd key-down ahead of it).
    bool handleKeyEvent(const SDL_KeyboardEvent* event, bool systemKeyCapture);

    // The paste barrier intercepted a mapped paste key-down before it reached the mapper: a held
    // Cmd key-down belongs to that chord even if the paste is later dropped, so releasing Cmd
    // must not send a Cmd tap.
    void consumeHeldCommand();

    // Forgets every key state, after the input handler raised all keys
    void reset();

    static bool isMappedScancode(SDL_Scancode scancode);
    static bool isModifierScancode(SDL_Scancode scancode);

private:
    enum class HeldCommand
    {
        None,
        Held,      // key-down not sent yet
        Sent,      // key-down sent ahead of another key; the host holds Cmd
        Consumed,  // used by a Ctrl chord; the host does not hold Cmd
    };

    static short virtualKeyFor(SDL_Scancode scancode);
    short commandKeyCode() const;
    static char otherModifiers(Uint16 mod);
    short chordKeyCode() const;
    char chordModifier() const;
    char chordKeyFlags() const;

    Sink* m_Sink;
    bool m_Enabled;
    HostKey m_HostKey;
    HostKey m_ChordKey;
    HeldCommand m_HeldCommand;
    SDL_Scancode m_HeldCommandScancode;
    QSet<int> m_MappedKeysDown;
};
