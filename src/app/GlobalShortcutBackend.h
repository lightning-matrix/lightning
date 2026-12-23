#pragma once

#include <QHash>
#include <QKeyCombination>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <optional>

/// Keys that reach Lightning while another application has the focus.
class GlobalShortcutBackend : public QObject
{
    Q_OBJECT

public:
    enum State {
        Off = 0,
        Unavailable = 1,
        Connecting = 2,
        Active = 3,
        Failed = 4,
    };
    Q_ENUM(State)

    struct Binding {
        QString actionId;
        QString description;
        /// QKeySequence::PortableText; may be empty.
        QString sequence;
        /// The action also needs deactivated().
        bool hold = false;
        /// The same key with more modifiers held. Taken where they are free, and
        /// never reported on their own.
        QStringList variants = {};
    };

    explicit GlobalShortcutBackend(QObject *parent = nullptr);

    virtual State state() const = 0;
    virtual QString statusText() const { return {}; }
    /// Replaces the whole set. An empty list gives every key back.
    virtual void setBindings(const QList<Binding> &bindings) = 0;
    /// Asked when the settings page opens: find out whether keys can work here
    /// at all, and try again for keys another application had.
    virtual void refresh() {}
    /// Tries again for keys another application had.
    virtual void retryRefused() {}
    /// Gives the keys back for a while without forgetting them, so that they
    /// can be pressed as ordinary keys.
    virtual void setSuspended(bool) {}
    /// True when a key pressed with one modifier too many is not delivered.
    virtual bool matchesModifiersExactly() const { return false; }
    /// True when the keyboard layout types characters with AltGr and the system
    /// cannot tell AltGr from Ctrl+Alt.
    virtual bool altGrIsCtrlAlt() const { return false; }
    /// True when the system withholds a key without Ctrl or Alt while a program
    /// with more rights is in front.
    virtual bool elevatedWindowsHidePlainKeys() const { return false; }
    virtual QString problemFor(const QString &actionId) const;
    /// The desktop's own name for the key, when it is not the one we asked for.
    virtual QString desktopKeyFor(const QString &) const { return {}; }
    /// True when only the desktop's settings can give this action a key.
    virtual bool needsDesktopKey(const QString &) const { return false; }
    /// True when the desktop, not Lightning, decides which key runs an action.
    virtual bool desktopOwnsKeys() const { return false; }
    virtual bool canConfigure() const { return false; }
    virtual void configure() {}
    /// What the last press gave us to raise a window with. Taken once.
    virtual QString takeActivationToken() { return {}; }

    /// Whether two sets ask for the same keys; descriptions do not count.
    static bool sameKeys(const QList<Binding> &a, const QList<Binding> &b);

Q_SIGNALS:
    void stateChanged();
    /// The user refused these on the desktop. Do not ask for them again
    /// unprompted.
    void declined(const QStringList &actionIds);
    void activated(const QString &actionId);
    void deactivated(const QString &actionId);
};

/// The part Windows and macOS share: Lightning registers each key itself.
class HotkeyBackend : public GlobalShortcutBackend
{
    Q_OBJECT

public:
    enum class Grab { Ok, Taken, Unsupported, Reserved };

    explicit HotkeyBackend(QObject *parent = nullptr);

    State state() const override;
    void setBindings(const QList<Binding> &bindings) override;
    void refresh() override { retryRefused(); }
    void retryRefused() override;
    void setSuspended(bool suspended) override;
    QString problemFor(const QString &actionId) const override;

    /// Nullopt for a key that may not be taken from every other application:
    /// it must carry Ctrl, Alt or Meta, or be a function key.
    static std::optional<QKeyCombination> hotkeyFor(const QString &sequence);

protected:
    /// `hold`: the action needs released() as well as pressed().
    virtual Grab grab(int id, QKeyCombination key, bool hold) = 0;
    virtual void ungrab(int id) = 0;

    /// A subclass calls this in its destructor, while ungrab() still exists.
    void ungrabAll();
    bool isHold(int id) const;
    void pressed(int id);
    void released(int id);

private:
    void grabAll();
    Grab grabOne(const QString &sequence, const Binding &binding);
    void tryGrab(const Binding &binding);
    void grabVariants(const Binding &binding);

    QList<Binding> m_bindings;
    QHash<int, Binding> m_grabbed;
    QHash<QString, Grab> m_failed;
    int m_nextId = 0;
    bool m_suspended = false;
};

/// The backend for this platform. Defined in GlobalShortcutBackendFactory.cpp.
GlobalShortcutBackend *createGlobalShortcutBackend(QObject *parent);
