#pragma once

#include "app/GlobalShortcutBackend.h"

#include "app/HotkeyHold.h"

#include <QAbstractNativeEventFilter>
#include <QElapsedTimer>
#include <QHash>
#include <QTimer>

/// RegisterHotKey. Compiled on Windows only.
class WindowsHotkeys : public HotkeyBackend, public QAbstractNativeEventFilter
{
public:
    explicit WindowsHotkeys(QObject *parent = nullptr);
    ~WindowsHotkeys() override;

    bool nativeEventFilter(const QByteArray &eventType, void *message,
                           qintptr *result) override;
    bool matchesModifiersExactly() const override { return true; }
    bool altGrIsCtrlAlt() const override;
    bool elevatedWindowsHidePlainKeys() const override { return true; }

protected:
    Grab grab(int id, QKeyCombination key, bool hold) override;
    void ungrab(int id) override;

private:
    /// How long after a release a repeat of it may still be queued.
    static constexpr qint64 kStaleMs = 1000;

    void pollHeldKey();
    bool heldKeyDown();
    bool heldKeyReadable(bool down) const;

    QHash<int, int> m_virtualKeys;
    QTimer m_poll;
    QElapsedTimer m_clock;
    HotkeyHold m_hold;
    int m_heldId = 0;
    int m_heldKey = 0;
    /// The foreground window in front of which the held key was read as down.
    void *m_readableWindow = nullptr;
    quint32 m_releasedTick = 0;
    qint64 m_releasedMs = -kStaleMs;
};
