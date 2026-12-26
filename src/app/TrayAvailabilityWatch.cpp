#include "app/TrayAvailabilityWatch.h"

#ifdef HAVE_QT_DBUS
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusServiceWatcher>
#include <QGuiApplication>
#endif

TrayAvailabilityWatch::TrayAvailabilityWatch(QObject *parent)
    : QObject(parent)
{
    connect(&m_poll, &QTimer::timeout, this,
            &TrayAvailabilityWatch::checkNeeded);
}

#ifdef HAVE_QT_DBUS
void TrayAvailabilityWatch::start()
{
    start(QDBusConnection::sessionBus(),
          QGuiApplication::platformName() == QLatin1String("xcb"));
}

void TrayAvailabilityWatch::start(const QDBusConnection &session,
                                  bool legacyTrayPossible)
{
    const QString service = QStringLiteral("org.kde.StatusNotifierWatcher");
    const QString path = QStringLiteral("/StatusNotifierWatcher");
    const int interval = m_pollMs > 0 ? m_pollMs : kLegacyPollMs;
    const auto setPresent = [this, legacyTrayPossible, interval](bool present) {
        if (!present && legacyTrayPossible)
            m_poll.start(interval);
        else
            m_poll.stop();
    };

    QDBusConnection bus = session;
    if (!bus.isConnected()) {
        setPresent(false);
        return;
    }
    auto *watcher = new QDBusServiceWatcher(
        service, bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this, setPresent](const QString &, const QString &,
                               const QString &newOwner) {
                setPresent(!newOwner.isEmpty());
                Q_EMIT checkNeeded();
            });
    // A host (the panel) can register long after the watcher got its name.
    for (const char *signal : { "StatusNotifierHostRegistered",
                                "StatusNotifierHostUnregistered" }) {
        bus.connect(service, path, service, QString::fromLatin1(signal), this,
                    SLOT(onHostChanged()));
    }
    setPresent(bus.interface()->isServiceRegistered(service).value());
}
#else
void TrayAvailabilityWatch::start()
{
    m_poll.start(m_pollMs > 0 ? m_pollMs : 4000);
}
#endif
