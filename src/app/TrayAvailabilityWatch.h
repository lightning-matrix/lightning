#pragma once

#include <QObject>
#include <QTimer>

#ifdef HAVE_QT_DBUS
class QDBusConnection;
#endif

// Says when tray availability is worth asking again. With Qt's D-Bus tray each
// query opens a bus connection, so it must not be polled where events exist.
class TrayAvailabilityWatch : public QObject
{
    Q_OBJECT

public:
    explicit TrayAvailabilityWatch(QObject *parent = nullptr);

#ifdef HAVE_QT_DBUS
    // legacyTrayPossible: an XEmbed tray (xcb) announces nothing on the bus.
    void start(const QDBusConnection &bus, bool legacyTrayPossible);
    static constexpr int kLegacyPollMs = 30000;
#endif
    // The session bus and the running platform; without QtDBus, a plain poll.
    void start();

    void setPollIntervalMs(int ms) { m_pollMs = ms; }
    bool polling() const { return m_poll.isActive(); }

Q_SIGNALS:
    void checkNeeded();

private Q_SLOTS:
    void onHostChanged() { Q_EMIT checkNeeded(); }

private:
    QTimer m_poll;
    int m_pollMs = 0;
};
