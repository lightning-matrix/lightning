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

int virtualKeyFor(int key, Qt::KeyboardModifiers mods)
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
    // High byte: 1 Shift, 2 Ctrl, 4 Alt. Ctrl and Alt together are AltGr: the
    // key typed as Ctrl+Alt+Q on a German keyboard is named after its "@".
    const int needed = (scan >> 8) & 0xff;
    int held = mods.testFlag(Qt::ShiftModifier) ? 1 : 0;
    if (mods.testFlag(Qt::ControlModifier) && mods.testFlag(Qt::AltModifier))
        held |= 6;
    if ((needed & ~held) != 0)
        return 0;
    return scan & 0xff;
}

DWORD integrityOf(HANDLE process, bool *known)
{
    *known = false;
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token))
        return 0;
    alignas(TOKEN_MANDATORY_LABEL) char
        buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    DWORD level = 0;
    if (GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer),
                            &size)) {
        const auto *label = reinterpret_cast<const TOKEN_MANDATORY_LABEL *>(buffer);
        const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
        if (count > 0) {
            level = *GetSidSubAuthority(label->Label.Sid, DWORD(count - 1));
            *known = true;
        }
    }
    CloseHandle(token);
    return level;
}

// GetAsyncKeyState reports every key as up while a window of a higher
// integrity level is in front.
bool keyStateReadable()
{
    const HWND window = GetForegroundWindow();
    if (!window)
        return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0 || pid == GetCurrentProcessId())
        return true;
    const HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;
    bool theirsKnown = false;
    bool oursKnown = false;
    const DWORD theirs = integrityOf(process, &theirsKnown);
    CloseHandle(process);
    const DWORD ours = integrityOf(GetCurrentProcess(), &oursKnown);
    return theirsKnown && oursKnown && theirs <= ours;
}

HotkeyHold::Timing repeatTiming()
{
    int delay = 1;
    if (!SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &delay, 0))
        delay = 3;
    DWORD speed = 31;
    if (!SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &speed, 0))
        speed = 0;
    // Documented as 250 to 1000 ms, and as 2.5 to 30 repeats a second.
    const double perSecond = 2.5 + qMin<DWORD>(speed, 31) * 27.5 / 31;
    const auto interval = qint64(1000 / perSecond);
    HotkeyHold::Timing timing;
    timing.firstRepeatMs = (qBound(0, delay, 3) + 1) * 250 + 250;
    timing.silenceMs = qMax<qint64>(150, interval * 2 + 50);
    return timing;
}
}

WindowsHotkeys::WindowsHotkeys(QObject *parent)
    : HotkeyBackend(parent)
{
    m_clock.start();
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

bool WindowsHotkeys::altGrIsCtrlAlt() const
{
    for (WCHAR c = 0x21; c < 0x250; ++c) {
        const SHORT scan = VkKeyScanW(c);
        if (scan != -1 && ((scan >> 8) & 6) == 6)
            return true;
    }
    return false;
}

HotkeyBackend::Grab WindowsHotkeys::grab(int id, QKeyCombination key, bool hold)
{
    const Qt::KeyboardModifiers mods = key.keyboardModifiers();
    const int vk = virtualKeyFor(key.key(), mods);
    if (vk == 0)
        return Grab::Unsupported;
    // The repeats of a held key are the only sign of it in front of an elevated
    // window.
    UINT nativeMods = hold ? 0 : MOD_NOREPEAT;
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
        // Windows refuses its own keys (F12, Win+L) with the code it uses for a
        // key another program holds.
        return vk == VK_F12 && (nativeMods & ~UINT(MOD_NOREPEAT)) == 0
            ? Grab::Reserved : Grab::Taken;
    }
    m_virtualKeys.insert(id, vk);
    if (hold && !m_hold.busy()) {
        m_heldKey = vk;
        m_readableWindow = nullptr;
        const bool down = heldKeyDown();
        if (m_hold.registered(m_clock.elapsed(), down, heldKeyReadable(down),
                              repeatTiming()))
            m_poll.start();
    }
    return Grab::Ok;
}

void WindowsHotkeys::ungrab(int id)
{
    UnregisterHotKey(nullptr, id);
    // Every id of the held key goes at once.
    if (m_virtualKeys.take(id) == m_heldKey) {
        m_heldId = 0;
        m_heldKey = 0;
        m_hold.reset();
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
        // A repeat that was queued when the release was seen.
        if (m_clock.elapsed() - m_releasedMs < kStaleMs
            && qint32(quint32(msg->time) - m_releasedTick) < 0)
            return true;
        if (!m_hold.signal(m_clock.elapsed(), m_hold.busy()
                               ? HotkeyHold::Timing{} : repeatTiming()))
            return true;
        m_heldId = id;
        m_heldKey = m_virtualKeys.value(id);
        m_readableWindow = nullptr;
        heldKeyDown();
        m_poll.start();
    }
    pressed(id);
    return true;
}

bool WindowsHotkeys::heldKeyDown()
{
    const HWND window = GetForegroundWindow();
    const bool down = (GetAsyncKeyState(m_heldKey) & 0x8000) != 0;
    if (down && window == GetForegroundWindow())
        m_readableWindow = window;
    return down;
}

// Some processes cannot be opened although the key state is not hidden, so a
// window it was already read in front of is trusted.
bool WindowsHotkeys::heldKeyReadable(bool down) const
{
    return down
        || (m_readableWindow && m_readableWindow == GetForegroundWindow())
        || keyStateReadable();
}

// WM_HOTKEY has no release event.
void WindowsHotkeys::pollHeldKey()
{
    const bool down = heldKeyDown();
    const bool up =
        m_hold.poll(m_clock.elapsed(), down, heldKeyReadable(down));
    if (m_hold.busy())
        return;
    const int id = m_heldId;
    m_poll.stop();
    m_heldId = 0;
    m_releasedTick = GetTickCount();
    m_releasedMs = m_clock.elapsed();
    if (up && id != 0)
        released(id);
}
