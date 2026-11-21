#include "shortcutmapper.h"

#include <Limelight.h>

#define VK_A 0x41
#define VK_LCONTROL 0xA2
#define VK_LWIN 0x5B
#define VK_RWIN 0x5C
#define VK_FLAG 0x8000

ShortcutMapper::ShortcutMapper(Sink* sink)
    : m_Sink(sink),
      m_Enabled(false),
      m_HostKey(HostKey::Control),
      m_ChordKey(HostKey::Control),
      m_HeldCommand(HeldCommand::None),
      m_HeldCommandScancode(SDL_SCANCODE_UNKNOWN)
{
}

void ShortcutMapper::setEnabled(bool enabled)
{
    m_Enabled = enabled;
}

void ShortcutMapper::setHostKey(HostKey key)
{
    m_HostKey = key;
}

bool ShortcutMapper::isMappedScancode(SDL_Scancode scancode)
{
    switch (scancode) {
    case SDL_SCANCODE_C:
    case SDL_SCANCODE_X:
    case SDL_SCANCODE_V:
    case SDL_SCANCODE_A:
    case SDL_SCANCODE_Z:
        return true;
    default:
        return false;
    }
}

bool ShortcutMapper::isModifierScancode(SDL_Scancode scancode)
{
    switch (scancode) {
    case SDL_SCANCODE_LSHIFT:
    case SDL_SCANCODE_RSHIFT:
    case SDL_SCANCODE_LALT:
    case SDL_SCANCODE_RALT:
    case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_RCTRL:
    case SDL_SCANCODE_CAPSLOCK:
        return true;
    default:
        return false;
    }
}

short ShortcutMapper::commandKeyCode() const
{
    return static_cast<short>((m_HeldCommandScancode == SDL_SCANCODE_RGUI ? VK_RWIN : VK_LWIN) | VK_FLAG);
}

short ShortcutMapper::virtualKeyFor(SDL_Scancode scancode)
{
    // The letter keys' virtual keys follow their scancodes, as in SdlInputHandler::handleKeyEvent()
    return static_cast<short>(((scancode - SDL_SCANCODE_A) + VK_A) | VK_FLAG);
}

short ShortcutMapper::chordKeyCode() const
{
    return static_cast<short>((m_ChordKey == HostKey::Command ? VK_LWIN : VK_LCONTROL) | VK_FLAG);
}

char ShortcutMapper::chordModifier() const
{
    return m_ChordKey == HostKey::Command ? MODIFIER_META : MODIFIER_CTRL;
}

char ShortcutMapper::chordKeyFlags() const
{
    // The Windows keys are extended keys; Left Ctrl is not
    return m_ChordKey == HostKey::Command ? MODIFIER_EXTENDED : 0;
}

char ShortcutMapper::otherModifiers(Uint16 mod)
{
    char modifiers = 0;
    if (mod & KMOD_SHIFT) {
        modifiers |= MODIFIER_SHIFT;
    }
    if (mod & KMOD_ALT) {
        modifiers |= MODIFIER_ALT;
    }
    return modifiers;
}

bool ShortcutMapper::handleKeyEvent(const SDL_KeyboardEvent* event, bool systemKeyCapture)
{
    if (!m_Enabled || event->repeat) {
        return false;
    }

    if (m_HostKey == HostKey::Command && systemKeyCapture &&
            m_HeldCommand == HeldCommand::None && m_MappedKeysDown.isEmpty()) {
        // Cmd reaches a Mac host as its own Command key, so its shortcuts need no mapping
        return false;
    }

    SDL_Scancode scancode = event->keysym.scancode;
    Uint16 mod = event->keysym.mod;
    bool down = event->state == SDL_PRESSED;

    if (scancode == SDL_SCANCODE_LGUI || scancode == SDL_SCANCODE_RGUI) {
        if (!systemKeyCapture) {
            // The input handler drops Cmd entirely without capture
            return false;
        }

        if (down) {
            if (m_HeldCommand != HeldCommand::None) {
                // The other Cmd key is already being tracked; this one takes the normal path
                return false;
            }
            m_HeldCommand = HeldCommand::Held;
            m_HeldCommandScancode = scancode;
            return true;
        }

        if (scancode != m_HeldCommandScancode || m_HeldCommand == HeldCommand::None) {
            return false;
        }

        HeldCommand state = m_HeldCommand;
        m_HeldCommand = HeldCommand::None;
        m_HeldCommandScancode = SDL_SCANCODE_UNKNOWN;

        switch (state) {
        case HeldCommand::Held:
        {
            // Cmd pressed and released alone: send it as a tap
            short keyCode = static_cast<short>((scancode == SDL_SCANCODE_LGUI ? VK_LWIN : VK_RWIN) | VK_FLAG);
            m_Sink->sendMappedKey(keyCode, true, MODIFIER_META | MODIFIER_EXTENDED);
            m_Sink->sendMappedKey(keyCode, false, MODIFIER_EXTENDED);
            return true;
        }
        case HeldCommand::Consumed:
            return true;
        default:
            // Its key-down went out ahead of another key, so the normal path sends the key-up
            return false;
        }
    }

    if (isMappedScancode(scancode)) {
        if (down && (mod & KMOD_GUI) && !(mod & KMOD_CTRL)) {
            if (m_HeldCommand == HeldCommand::Held) {
                m_HeldCommand = HeldCommand::Consumed;
            }
            else if (m_HeldCommand == HeldCommand::Sent) {
                // Cmd went out for an earlier key (Cmd+Tab, then Cmd+V): the host must not see it
                // held during the chord
                m_Sink->sendMappedKey(commandKeyCode(), false, MODIFIER_EXTENDED);
                m_HeldCommand = HeldCommand::Consumed;
            }

            if (m_MappedKeysDown.isEmpty()) {
                m_ChordKey = m_HostKey;
            }
            char modifiers = chordModifier() | otherModifiers(mod);
            if (m_MappedKeysDown.isEmpty()) {
                m_Sink->sendMappedKey(chordKeyCode(), true, modifiers | chordKeyFlags());
            }
            m_MappedKeysDown.insert(scancode);
            m_Sink->sendMappedKey(virtualKeyFor(scancode), true, modifiers);
            return true;
        }

        if (!down && m_MappedKeysDown.contains(scancode)) {
            // Released keys of a chord go up as they went down, whatever happened to Cmd meanwhile
            char modifiers = chordModifier() | otherModifiers(mod);
            m_MappedKeysDown.remove(scancode);
            m_Sink->sendMappedKey(virtualKeyFor(scancode), false, modifiers);
            if (m_MappedKeysDown.isEmpty()) {
                m_Sink->sendMappedKey(chordKeyCode(), false, otherModifiers(mod) | chordKeyFlags());
            }
            return true;
        }
    }

    if (down && (m_HeldCommand == HeldCommand::Held || m_HeldCommand == HeldCommand::Consumed) &&
            !isModifierScancode(scancode)) {
        // Another key while Cmd is held: Cmd is a real modifier for it, so it goes out first,
        // also after a mapped chord (Cmd+C, then Cmd+Tab). Other modifiers pressed meanwhile
        // (Cmd, Shift, V) leave it held, so a mapped chord still never sends Cmd.
        m_Sink->sendMappedKey(commandKeyCode(), true, MODIFIER_META | MODIFIER_EXTENDED);
        m_HeldCommand = HeldCommand::Sent;
    }

    return false;
}

void ShortcutMapper::consumeHeldCommand()
{
    if (m_HeldCommand == HeldCommand::Held) {
        m_HeldCommand = HeldCommand::Consumed;
    }
}

void ShortcutMapper::reset()
{
    m_HeldCommand = HeldCommand::None;
    m_HeldCommandScancode = SDL_SCANCODE_UNKNOWN;
    m_MappedKeysDown.clear();
}
