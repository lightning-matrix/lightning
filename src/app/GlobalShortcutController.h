#pragma once

#include "app/GlobalShortcutBackend.h"

#include <QElapsedTimer>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>

class QKeyEvent;
class SettingsManager;
class ShortcutRegistry;

/// Which shortcuts also work while another application has the focus, and the
/// push-to-talk hold for both kinds of press.
class GlobalShortcutController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(bool anyGlobal READ anyGlobal NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(bool canConfigure READ canConfigure NOTIFY changed)
    Q_PROPERTY(bool desktopOwnsKeys READ desktopOwnsKeys CONSTANT)
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(bool pushToTalkHeld READ pushToTalkHeld
                   NOTIFY pushToTalkHeldChanged)

public:
    /// The microphone push-to-talk opens.
    struct Microphone {
        /// Names the call it may open now; empty when there is none, it is
        /// deafened, or the call is being moved.
        std::function<QString()> openableCall;
        std::function<void(const QString &call, bool muted)> setMuted;
    };

    static QStringList eligibleActions();
    static bool allowedWhileLocked(const QString &actionId);

    /// Takes ownership of `backend`.
    GlobalShortcutController(SettingsManager *settings,
                             ShortcutRegistry *registry,
                             GlobalShortcutBackend *backend,
                             QObject *parent = nullptr);

    void setMicrophone(Microphone microphone);
    void setLocked(bool locked);
    /// Call state, deafen or a handoff moved: ends a hold whose call can no
    /// longer be spoken into.
    void callChanged();
    /// Mutes a held microphone and gives every key back, for good.
    void shutdown();

    bool available() const;
    bool anyGlobal() const;
    QString statusText() const;
    bool canConfigure() const { return m_backend->canConfigure(); }
    bool desktopOwnsKeys() const { return m_backend->desktopOwnsKeys(); }
    int revision() const { return m_revision; }
    bool pushToTalkHeld() const { return m_holds != 0; }

    Q_INVOKABLE bool eligible(const QString &actionId) const;
    Q_INVOKABLE bool isGlobal(const QString &actionId) const;
    Q_INVOKABLE void setGlobal(const QString &actionId, bool global);
    /// Why a global key is not doing its job, or empty.
    Q_INVOKABLE QString noteFor(const QString &actionId) const;
    /// Something worth knowing about a global key that does work, or empty.
    Q_INVOKABLE QString hintFor(const QString &actionId) const;
    /// While `owner` records or practises a key, no global key runs its action.
    /// Ends with the owner, or when another one starts.
    Q_INVOKABLE void setCapturing(QObject *owner, bool capturing);
    /// The key the desktop really uses, when it is not the row's own.
    Q_INVOKABLE QString desktopKeyFor(const QString &actionId) const;
    /// Whether the desktop's settings are where this action gets a key.
    Q_INVOKABLE bool needsDesktopKey(const QString &actionId) const;
    Q_INVOKABLE void refresh() { m_backend->refresh(); }
    Q_INVOKABLE void configure() { m_backend->configure(); }

    /// An in-app shortcut asks before it runs. False when the global grab
    /// already delivered the same press.
    Q_INVOKABLE bool claimInApp(const QString &actionId);
    Q_INVOKABLE void pushToTalkPressed();
    /// Called by an activated() handler that is about to raise the window:
    /// Wayland raises only a client that holds a token. False without one.
    Q_INVOKABLE bool useActivationToken();

    bool eventFilter(QObject *watched, QEvent *event) override;

    void setHoldLimitForTesting(int ms) { m_holdLimit.setInterval(ms); }

Q_SIGNALS:
    void changed();
    void pushToTalkHeldChanged();
    /// A global key ran this action.
    void activated(const QString &actionId);

private:
    enum Source { InApp = 1, Global = 2 };
    struct Press {
        Source source = InApp;
        qint64 atMs = 0;
    };

    void sync();
    void onBackendState();
    void onBackendDeclined(const QStringList &actionIds);
    bool isDeclined(const QString &actionId) const;
    QStringList variantsOf(const QString &sequence) const;
    void capturerGone(QObject *owner);
    void onBackendActivated(const QString &actionId);
    void onBackendDeactivated(const QString &actionId);
    bool claim(const QString &actionId, Source source);
    void beginHold(Source source);
    void dropHold(Source source);
    void endHold();
    static quint64 physicalKey(const QKeyEvent &event);

    SettingsManager *m_settings = nullptr;
    ShortcutRegistry *m_registry = nullptr;
    GlobalShortcutBackend *m_backend = nullptr;
    Microphone m_microphone;
    QList<GlobalShortcutBackend::Binding> m_bindings;
    QHash<QString, Press> m_lastPress;
    QElapsedTimer m_clock;
    /// Compared, never dereferenced.
    QObject *m_capturer = nullptr;
    bool m_locked = false;
    bool m_stopped = false;
    bool m_tokenInEnvironment = false;
    int m_revision = 0;

    int m_holds = 0;
    QString m_heldCall;
    qint64 m_inAppSinceMs = 0;
    int m_pushToTalkKey = 0;
    QSet<quint64> m_otherKeys;
    QTimer m_holdLimit;
};
