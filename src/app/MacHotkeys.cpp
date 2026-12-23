#include "app/MacHotkeys.h"

#include <QChar>
#include <QHash>
#include <QLoggingCategory>

#include <Carbon/Carbon.h>

namespace {
Q_LOGGING_CATEGORY(lcMacHotkeys, "lightning.app.globalshortcuts")

constexpr OSType kSignature = 0x4C544E47; // LTNG
constexpr int kNoKey = -1;

int specialKeyCode(int key)
{
    switch (key) {
    case Qt::Key_F1: return kVK_F1;
    case Qt::Key_F2: return kVK_F2;
    case Qt::Key_F3: return kVK_F3;
    case Qt::Key_F4: return kVK_F4;
    case Qt::Key_F5: return kVK_F5;
    case Qt::Key_F6: return kVK_F6;
    case Qt::Key_F7: return kVK_F7;
    case Qt::Key_F8: return kVK_F8;
    case Qt::Key_F9: return kVK_F9;
    case Qt::Key_F10: return kVK_F10;
    case Qt::Key_F11: return kVK_F11;
    case Qt::Key_F12: return kVK_F12;
    case Qt::Key_F13: return kVK_F13;
    case Qt::Key_F14: return kVK_F14;
    case Qt::Key_F15: return kVK_F15;
    case Qt::Key_F16: return kVK_F16;
    case Qt::Key_F17: return kVK_F17;
    case Qt::Key_F18: return kVK_F18;
    case Qt::Key_F19: return kVK_F19;
    case Qt::Key_F20: return kVK_F20;
    case Qt::Key_Space: return kVK_Space;
    case Qt::Key_Return: return kVK_Return;
    case Qt::Key_Enter: return kVK_ANSI_KeypadEnter;
    case Qt::Key_Escape: return kVK_Escape;
    case Qt::Key_Tab: return kVK_Tab;
    case Qt::Key_Backspace: return kVK_Delete;
    case Qt::Key_Delete: return kVK_ForwardDelete;
    case Qt::Key_Home: return kVK_Home;
    case Qt::Key_End: return kVK_End;
    case Qt::Key_PageUp: return kVK_PageUp;
    case Qt::Key_PageDown: return kVK_PageDown;
    case Qt::Key_Left: return kVK_LeftArrow;
    case Qt::Key_Right: return kVK_RightArrow;
    case Qt::Key_Up: return kVK_UpArrow;
    case Qt::Key_Down: return kVK_DownArrow;
    default: return kNoKey;
    }
}

int digitKeyCode(int key)
{
    switch (key) {
    case Qt::Key_0: return kVK_ANSI_0;
    case Qt::Key_1: return kVK_ANSI_1;
    case Qt::Key_2: return kVK_ANSI_2;
    case Qt::Key_3: return kVK_ANSI_3;
    case Qt::Key_4: return kVK_ANSI_4;
    case Qt::Key_5: return kVK_ANSI_5;
    case Qt::Key_6: return kVK_ANSI_6;
    case Qt::Key_7: return kVK_ANSI_7;
    case Qt::Key_8: return kVK_ANSI_8;
    case Qt::Key_9: return kVK_ANSI_9;
    default: return kNoKey;
    }
}

// Virtual key codes are positions, so a character has to be looked up in the
// layout: Cmd+A is a different key on AZERTY.
int characterKeyCode(int key)
{
    if (key <= 0x20 || key > 0xffff)
        return kNoKey;
    TISInputSourceRef source = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
    if (!source)
        return kNoKey;
    int found = kNoKey;
    const auto data = static_cast<CFDataRef>(
        TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData));
    if (data) {
        const auto *layout =
            reinterpret_cast<const UCKeyboardLayout *>(CFDataGetBytePtr(data));
        const char16_t wanted = QChar(char16_t(key)).toLower().unicode();
        for (UInt16 code = 0; code < 0x40 && found == kNoKey; ++code) {
            UInt32 deadKeys = 0;
            UniChar text[4] = {};
            UniCharCount length = 0;
            const OSStatus status = UCKeyTranslate(
                layout, code, kUCKeyActionDown, 0, LMGetKbdType(),
                kUCKeyTranslateNoDeadKeysMask, &deadKeys, 4, &length, text);
            if (status == noErr && length == 1
                && QChar(char16_t(text[0])).toLower().unicode() == wanted)
                found = code;
        }
    }
    CFRelease(source);
    return found;
}

int keyCodeFor(int key)
{
    const int special = specialKeyCode(key);
    if (special != kNoKey)
        return special;
    const int character = characterKeyCode(key);
    return character != kNoKey ? character : digitKeyCode(key);
}

// RegisterEventHotKey succeeds for a key macOS itself uses, and the press then
// never arrives.
bool usedByTheSystem(UInt32 keyCode, UInt32 modifiers)
{
    CFArrayRef hotKeys = nullptr;
    if (CopySymbolicHotKeys(&hotKeys) != noErr || !hotKeys)
        return false;
    bool used = false;
    const CFIndex count = CFArrayGetCount(hotKeys);
    for (CFIndex i = 0; i < count && !used; ++i) {
        const auto entry =
            static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(hotKeys, i));
        if (!entry)
            continue;
        if (CFDictionaryGetValue(entry, kHISymbolicHotKeyEnabled)
            != kCFBooleanTrue)
            continue;
        const auto number = [entry](CFStringRef name) -> SInt64 {
            const auto value = static_cast<CFNumberRef>(
                CFDictionaryGetValue(entry, name));
            SInt64 out = -1;
            if (value)
                CFNumberGetValue(value, kCFNumberSInt64Type, &out);
            return out;
        };
        used = number(kHISymbolicHotKeyCode) == SInt64(keyCode)
            && number(kHISymbolicHotKeyModifiers) == SInt64(modifiers);
    }
    CFRelease(hotKeys);
    return used;
}

OSStatus onHotKeyEvent(EventHandlerCallRef, EventRef event, void *userData)
{
    EventHotKeyID hotKey = {};
    const OSStatus status = GetEventParameter(
        event, kEventParamDirectObject, typeEventHotKeyID, nullptr,
        sizeof(hotKey), nullptr, &hotKey);
    if (status != noErr || hotKey.signature != kSignature)
        return eventNotHandledErr;
    static_cast<MacHotkeys *>(userData)->hotkeyEvent(
        int(hotKey.id), GetEventKind(event) == kEventHotKeyPressed);
    return noErr;
}
}

struct MacHotkeys::Private
{
    EventHandlerRef handler = nullptr;
    QHash<int, EventHotKeyRef> keys;
};

MacHotkeys::MacHotkeys(QObject *parent)
    : HotkeyBackend(parent), d(std::make_unique<Private>())
{
}

MacHotkeys::~MacHotkeys()
{
    ungrabAll();
    if (d->handler)
        RemoveEventHandler(d->handler);
}

void MacHotkeys::hotkeyEvent(int id, bool down)
{
    if (down)
        pressed(id);
    else
        released(id);
}

HotkeyBackend::Grab MacHotkeys::grab(int id, QKeyCombination key, bool)
{
    if (!d->handler) {
        const EventTypeSpec types[] = {
            { kEventClassKeyboard, kEventHotKeyPressed },
            { kEventClassKeyboard, kEventHotKeyReleased },
        };
        const OSStatus status =
            InstallEventHandler(GetApplicationEventTarget(), onHotKeyEvent, 2,
                                types, this, &d->handler);
        if (status != noErr) {
            qCWarning(lcMacHotkeys) << "no hot key handler status=" << status;
            d->handler = nullptr;
            return Grab::Unsupported;
        }
    }
    const int code = keyCodeFor(key.key());
    if (code == kNoKey)
        return Grab::Unsupported;
    const Qt::KeyboardModifiers mods = key.keyboardModifiers();
    UInt32 nativeMods = 0;
    // Qt swaps the two on macOS: Control is Command, Meta is Control.
    if (mods.testFlag(Qt::ControlModifier))
        nativeMods |= cmdKey;
    if (mods.testFlag(Qt::MetaModifier))
        nativeMods |= controlKey;
    if (mods.testFlag(Qt::AltModifier))
        nativeMods |= optionKey;
    if (mods.testFlag(Qt::ShiftModifier))
        nativeMods |= shiftKey;
    if (usedByTheSystem(UInt32(code), nativeMods))
        return Grab::Taken;
    const EventHotKeyID hotKey = { kSignature, UInt32(id) };
    EventHotKeyRef ref = nullptr;
    // Without the exclusive option a key another application holds registers
    // anyway, and one press runs both.
    const OSStatus status = RegisterEventHotKey(
        UInt32(code), nativeMods, hotKey, GetApplicationEventTarget(),
        kEventHotKeyExclusive, &ref);
    if (status != noErr || !ref) {
        qCInfo(lcMacHotkeys) << "RegisterEventHotKey failed status=" << status;
        return Grab::Taken;
    }
    d->keys.insert(id, ref);
    return Grab::Ok;
}

void MacHotkeys::ungrab(int id)
{
    if (const EventHotKeyRef ref = d->keys.take(id))
        UnregisterEventHotKey(ref);
}
