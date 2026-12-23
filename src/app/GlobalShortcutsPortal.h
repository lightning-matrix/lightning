#pragma once

#include "app/GlobalShortcutBackend.h"

#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#ifdef HAVE_QT_DBUS
#include "app/PortalKeyPresses.h"

#include <QDBusMessage>
#include <QDBusObjectPath>
#endif

#ifdef HAVE_QT_DBUS
class QDBusServiceWatcher;
#endif

class GlobalShortcutsPortal : public GlobalShortcutBackend
{
    Q_OBJECT

public:
    static QString portalTrigger(const QString &portableText);
    /// Whether a desktop's trigger_description names this key. Desktops write
    /// it as they like ("Ctrl+Shift+M", "<Control><Shift>m").
    static bool sameKey(const QString &desktopText, const QString &portableText);

    explicit GlobalShortcutsPortal(QObject *parent = nullptr);
    ~GlobalShortcutsPortal() override;

    State state() const override { return m_state; }
    QString statusText() const override;
    void setBindings(const QList<Binding> &bindings) override;
    void refresh() override;
    QString problemFor(const QString &actionId) const override;
    QString desktopKeyFor(const QString &actionId) const override;
    bool needsDesktopKey(const QString &actionId) const override;
    bool desktopOwnsKeys() const override { return true; }
    bool canConfigure() const override;
    void configure() override;
    QString takeActivationToken() override;

#ifdef HAVE_QT_DBUS
private Q_SLOTS:
    void onPortalActivated(const QDBusObjectPath &session,
                           const QString &shortcutId, qulonglong timestamp,
                           const QVariantMap &options);
    void onPortalDeactivated(const QDBusObjectPath &session,
                             const QString &shortcutId, qulonglong timestamp,
                             const QVariantMap &options);
    void onShortcutsChanged(const QDBusMessage &message);
    void onSessionClosed(const QVariantMap &details);
    void onPortalOwnerChanged(const QString &service, const QString &oldOwner,
                              const QString &newOwner);
#endif

private:
#ifdef HAVE_QT_DBUS
    static QString noBusText();
#else
    static QString noDbusText();
#endif
    bool enabled() const { return !m_bindings.isEmpty(); }
    bool wants(const QString &actionId) const;
    void start();
    void stop();
    void teardown();
    void beginSession();
    void setState(State state, const QString &detail = QString());
    void probeVersion(int generation);
    void registerApp(int generation);
    void createSession(int generation);
    void bindShortcuts(int generation);
    void closeSession(const QString &handle);
    void subscribeSession();
    void unsubscribeSession();
    void refused();

    QList<Binding> m_bindings;
    /// What the desktop bound: action id to its own name for the key.
    QHash<QString, QString> m_bound;
    /// Bound at some point in this run, so a later refusal is not about them.
    QSet<QString> m_accepted;
    State m_state = Off;
    QString m_detail;
    int m_version = 0;
    QString m_sessionHandle;
    QString m_activationToken;
    int m_generation = 0;
    bool m_subscribed = false;
#ifdef HAVE_QT_DBUS
    void schedulePressTimer();
    PortalKeyPresses m_presses;
    QTimer m_pressTimer;
    QElapsedTimer m_clock;
    /// Owner changes of the portal's bus name: a restarted portal sends no
    /// Session.Closed, so this is the only way to learn the session is gone.
    QDBusServiceWatcher *m_watcher = nullptr;
#endif
};
