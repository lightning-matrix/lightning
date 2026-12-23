#pragma once

#include "app/GlobalShortcutBackend.h"

#include <memory>

/// RegisterEventHotKey, which needs no accessibility permission. Compiled on
/// macOS only.
class MacHotkeys : public HotkeyBackend
{
public:
    explicit MacHotkeys(QObject *parent = nullptr);
    ~MacHotkeys() override;

    void hotkeyEvent(int id, bool down);

protected:
    Grab grab(int id, QKeyCombination key, bool hold) override;
    void ungrab(int id) override;

private:
    struct Private;
    std::unique_ptr<Private> d;
};
