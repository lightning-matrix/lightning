#include "app/WindowsHotkeys.h"

#include <QChar>
#include <QCoreApplication>
#include <QLoggingCategory>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace {
Q_LOGGING_CATEGORY(lcWindowsHotkeys, "lightning.app.globalshortcuts")

constexpr int kPollMs = 20;

int virtualKeyFor(int key, bool shift)
{
    if ((key >= Qt::Key_A && key <= Qt::Key_Z)
        || (key >= Qt::Key_0 && key <= Qt::Key_9))
        return key;
    if (key >= Qt::Key_F1 && key <= Qt::Key_F24)
        return VK_F1 + (key - Qt::Key_F1);
    switch (key) {
    case Qt::Key_Space: return VK_SPACE;
    case Qt::Key_Return:
    case Qt::Key_Enter: return VK_RETURN;
    case Qt::Key_Escape: return VK_ESCAPE;
    case Qt::Key_Tab: return VK_TAB;
    case Qt::Key_Backspace: return VK_BACK;
    case Qt::Key_Delete: return VK_DELETE;
    case Qt::Key_Insert: return VK_INSERT;
    case Qt::Key_Home: return VK_HOME;
    case Qt::Key_End: return VK_END;
    case Qt::Key_PageUp: return VK_PRIOR;
    case Qt::Key_PageDown: return VK_NEXT;
    case Qt::Key_Left: return VK_LEFT;
    case Qt::Key_Right: return VK_RIGHT;
    case Qt::Key_Up: return VK_UP;
    case Qt::Key_Down: return VK_DOWN;
    case Qt::Key_Print: return VK_SNAPSHOT;
    case Qt::Key_Pause: return VK_PAUSE;
    default: break;
    }
    if (key <= 0x20 || key > 0xffff)
        return 0;
    // Punctuation sits on different keys in different layouts.
    // Lower case: Qt names the key by its capital, which would need Shift.
    const SHORT scan =
        VkKeyScanW(static_cast<WCHAR>(QChar(char16_t(key)).toLower().unicode()));
    if (scan == -1)
        return 0;
    const int needed = (scan >> 8) & 0xff;
    if (needed != 0 && !(needed == 1 && shift))
        return 0;
    return scan & 0xff;
}
}

WindowsHotkeys::WindowsHotkeys(QObject *parent)
    : HotkeyBackend(parent)
{
    m_poll.setInterval(kPollMs);
    QObject::connect(&m_poll, &QTimer::timeout, this,
                     [this] { pollHeldKey(); });
    if (QCoreApplication *app = QCoreApplication::instance())
        app->installNativeEventFilter(this);
}

WindowsHotkeys::~WindowsHotkeys()
{
    if (QCoreApplication *app = QCoreApplication::instance())
        app->removeNativeEventFilter(this);
    ungrabAll();
}

HotkeyBackend::Grab WindowsHotkeys::grab(int id, QKeyCombination key)
{
    const Qt::KeyboardModifiers mods = key.keyboardModifiers();
    const int vk =
        virtualKeyFor(key.key(), mods.testFlag(Qt::ShiftModifier));
    if (vk == 0)
        return Grab::Unsupported;
    UINT nativeMods = MOD_NOREPEAT;
    if (mods.testFlag(Qt::ControlModifier))
        nativeMods |= MOD_CONTROL;
    if (mods.testFlag(Qt::AltModifier))
        nativeMods |= MOD_ALT;
    if (mods.testFlag(Qt::ShiftModifier))
        nativeMods |= MOD_SHIFT;
    if (mods.testFlag(Qt::MetaModifier))
        nativeMods |= MOD_WIN;
    if (!RegisterHotKey(nullptr, id, nativeMods, UINT(vk))) {
        const DWORD error = GetLastError();
        qCInfo(lcWindowsHotkeys) << "RegisterHotKey failed error=" << error;
        // Windows refuses its own keys (Win+L, F12) with other codes.
        return Grab::Taken;
    }
    m_virtualKeys.insert(id, vk);
    return Grab::Ok;
}

void WindowsHotkeys::ungrab(int id)
{
    UnregisterHotKey(nullptr, id);
    m_virtualKeys.remove(id);
    if (m_heldId == id) {
        m_heldId = 0;
        m_poll.stop();
    }
}

bool WindowsHotkeys::nativeEventFilter(const QByteArray &, void *message,
                                       qintptr *)
{
    const MSG *msg = static_cast<const MSG *>(message);
    if (!msg || msg->message != WM_HOTKEY || msg->hwnd)
        return false;
    const int id = int(msg->wParam);
    if (!m_virtualKeys.contains(id))
        return false;
    if (isHold(id)) {
        m_heldId = id;
        m_poll.start();
    }
    pressed(id);
    return true;
}

// WM_HOTKEY has no release event.
void WindowsHotkeys::pollHeldKey()
{
    const int id = m_heldId;
    if (id != 0 && (GetAsyncKeyState(m_virtualKeys.value(id)) & 0x8000))
        return;
    m_poll.stop();
    m_heldId = 0;
    if (id != 0)
        released(id);
}
