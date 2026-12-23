#pragma once

#include "app/GlobalShortcutBackend.h"

#include <QAbstractNativeEventFilter>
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

protected:
    Grab grab(int id, QKeyCombination key) override;
    void ungrab(int id) override;

private:
    void pollHeldKey();

    QHash<int, int> m_virtualKeys;
    QTimer m_poll;
    int m_heldId = 0;
};
