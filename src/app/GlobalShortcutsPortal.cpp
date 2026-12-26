#include "app/GlobalShortcutsPortal.h"

#include <QFile>
#include <QGuiApplication>
#include <QKeySequence>
#include <QLoggingCategory>
#include <QRandomGenerator>
#include <QVersionNumber>

#include <utility>

#ifdef HAVE_QT_DBUS
#include "calls/PortalRequest.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#endif

namespace {
Q_LOGGING_CATEGORY(lcGlobalShortcuts, "lightning.app.globalshortcuts")

#ifdef HAVE_QT_DBUS
constexpr auto kService = "org.freedesktop.portal.Desktop";
constexpr auto kPath = "/org/freedesktop/portal/desktop";
constexpr auto kInterface = "org.freedesktop.portal.GlobalShortcuts";
constexpr auto kRequest = "org.freedesktop.portal.Request";
constexpr auto kSession = "org.freedesktop.portal.Session";
constexpr auto kInhibit = "org.freedesktop.portal.Inhibit";
constexpr auto kHostRegistry = "org.freedesktop.host.portal.Registry";

constexpr int kCallTimeoutMs = 10000;
// Response 2 is both GNOME's Cancel button and any failure. Nobody cancels a
// dialog this fast, and a session that is ending is gone after the delay.
constexpr qint64 kFastestCancelMs = 300;
constexpr int kRefusalDelayMs = 1000;

QString freshToken()
{
    return QStringLiteral("lightning_%1")
        .arg(QRandomGenerator::system()->generate64(), 0, 16);
}

struct PortalShortcut
{
    QString id;
    QVariantMap properties;
};

QDBusArgument &operator<<(QDBusArgument &arg, const PortalShortcut &s)
{
    arg.beginStructure();
    arg << s.id << s.properties;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalShortcut &s)
{
    arg.beginStructure();
    arg >> s.id >> s.properties;
    arg.endStructure();
    return arg;
}
#endif
}

#ifdef HAVE_QT_DBUS
Q_DECLARE_METATYPE(PortalShortcut)
Q_DECLARE_METATYPE(QList<PortalShortcut>)

class GlobalShortcutsStep : public QObject
{
    Q_OBJECT
public:
    GlobalShortcutsStep(QObject *owner, const QString &requestPath)
        : QObject(owner), m_path(requestPath)
    {
        QDBusConnection::sessionBus().connect(
            QString(), m_path, kRequest, QStringLiteral("Response"), this,
            SLOT(onResponse(uint, QVariantMap)));
    }
    ~GlobalShortcutsStep() override
    {
        QDBusConnection::sessionBus().disconnect(
            QString(), m_path, kRequest, QStringLiteral("Response"), this,
            SLOT(onResponse(uint, QVariantMap)));
    }

Q_SIGNALS:
    void answered(uint response, const QVariantMap &results);

private Q_SLOTS:
    void onResponse(uint response, const QVariantMap &results)
    {
        Q_EMIT answered(response, results);
        deleteLater();
    }

private:
    QString m_path;
};
#endif

namespace {
QString xkbKeyName(int key)
{
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        return QString(QChar(key));
    if (key >= Qt::Key_0 && key <= Qt::Key_9)
        return QString(QChar(key));
    if (key >= Qt::Key_F1 && key <= Qt::Key_F35)
        return QStringLiteral("F%1").arg(key - Qt::Key_F1 + 1);
    switch (key) {
    case Qt::Key_Space: return QStringLiteral("space");
    case Qt::Key_Return: return QStringLiteral("Return");
    case Qt::Key_Enter: return QStringLiteral("KP_Enter");
    case Qt::Key_Escape: return QStringLiteral("Escape");
    case Qt::Key_Tab: return QStringLiteral("Tab");
    case Qt::Key_Backspace: return QStringLiteral("BackSpace");
    case Qt::Key_Delete: return QStringLiteral("Delete");
    case Qt::Key_Insert: return QStringLiteral("Insert");
    case Qt::Key_Home: return QStringLiteral("Home");
    case Qt::Key_End: return QStringLiteral("End");
    case Qt::Key_PageUp: return QStringLiteral("Page_Up");
    case Qt::Key_PageDown: return QStringLiteral("Page_Down");
    case Qt::Key_Left: return QStringLiteral("Left");
    case Qt::Key_Right: return QStringLiteral("Right");
    case Qt::Key_Up: return QStringLiteral("Up");
    case Qt::Key_Down: return QStringLiteral("Down");
    case Qt::Key_Print: return QStringLiteral("Print");
    case Qt::Key_Pause: return QStringLiteral("Pause");
    case Qt::Key_Comma: return QStringLiteral("comma");
    case Qt::Key_Period: return QStringLiteral("period");
    case Qt::Key_Minus: return QStringLiteral("minus");
    case Qt::Key_Plus: return QStringLiteral("plus");
    case Qt::Key_Equal: return QStringLiteral("equal");
    case Qt::Key_Slash: return QStringLiteral("slash");
    case Qt::Key_Backslash: return QStringLiteral("backslash");
    case Qt::Key_Semicolon: return QStringLiteral("semicolon");
    case Qt::Key_Apostrophe: return QStringLiteral("apostrophe");
    case Qt::Key_BracketLeft: return QStringLiteral("bracketleft");
    case Qt::Key_BracketRight: return QStringLiteral("bracketright");
    case Qt::Key_QuoteLeft: return QStringLiteral("grave");
    default: return {};
    }
}
}

QString GlobalShortcutsPortal::portalTrigger(const QString &portableText,
                                             bool allowPlainKey)
{
    const QKeySequence sequence(portableText, QKeySequence::PortableText);
    if (sequence.count() != 1)
        return {};
    const int combined = sequence[0].toCombined();
    const Qt::KeyboardModifiers mods(combined & Qt::KeyboardModifierMask);
    const bool plain =
        !(mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier));
    if (plain && (!allowPlainKey || mods.testFlag(Qt::ShiftModifier)))
        return {};
    const int code = combined & ~Qt::KeyboardModifierMask;
    const bool keypadDigit = mods.testFlag(Qt::KeypadModifier)
        && code >= Qt::Key_0 && code <= Qt::Key_9;
    if (plain && mods.testFlag(Qt::KeypadModifier) && !keypadDigit)
        return {};
    const QString key = plain && keypadDigit
        ? QStringLiteral("KP_%1").arg(code - Qt::Key_0) : xkbKeyName(code);
    if (key.isEmpty())
        return {};
    QStringList parts;
    if (mods & Qt::ControlModifier)
        parts << QStringLiteral("CTRL");
    if (mods & Qt::AltModifier)
        parts << QStringLiteral("ALT");
    if (mods & Qt::ShiftModifier)
        parts << QStringLiteral("SHIFT");
    if (mods & Qt::MetaModifier)
        parts << QStringLiteral("LOGO");
    parts << key;
    return parts.join(QLatin1Char('+'));
}

#ifdef HAVE_QT_DBUS
namespace {
bool desktopRepeatsHeldKeys()
{
    return qEnvironmentVariable("XDG_CURRENT_DESKTOP")
        .split(QLatin1Char(':'))
        .contains(QLatin1String("GNOME"), Qt::CaseInsensitive);
}
}
#endif

GlobalShortcutsPortal::GlobalShortcutsPortal(QObject *parent)
    : GlobalShortcutBackend(parent)
#ifdef HAVE_QT_DBUS
    , m_presses([this](const QString &id) { Q_EMIT activated(id); },
                [this](const QString &id) { Q_EMIT deactivated(id); },
                desktopRepeatsHeldKeys())
#endif
{
#ifdef HAVE_QT_DBUS
    m_clock.start();
    m_pressTimer.setSingleShot(true);
    m_pressTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_pressTimer, &QTimer::timeout, this, [this] {
        m_presses.tick(m_clock.elapsed());
        schedulePressTimer();
    });
    qDBusRegisterMetaType<PortalShortcut>();
    qDBusRegisterMetaType<QList<PortalShortcut>>();
#endif
}

GlobalShortcutsPortal::~GlobalShortcutsPortal()
{
    teardown();
}

#ifdef HAVE_QT_DBUS
QString GlobalShortcutsPortal::noBusText()
{
    return tr("There is no desktop session bus, so there is no way "
              "to ask your desktop for global shortcuts.");
}
#else
QString GlobalShortcutsPortal::noDbusText()
{
    return tr("This build has no D-Bus support, so it cannot use your "
              "desktop's global shortcuts.");
}
#endif

QString GlobalShortcutsPortal::statusText() const
{
    switch (m_state) {
    case Off:
        return tr("Off.");
    case Unavailable:
        return m_detail;
    case Connecting:
        return tr("Waiting for your desktop. It may ask you to allow "
                  "global shortcuts.");
    case Active:
        return tr("Your desktop runs these keys and can change them. If one "
                  "does nothing, another app may already have it.");
    case Failed:
        return m_detail;
    }
    return {};
}

bool GlobalShortcutsPortal::canConfigure() const
{
    return m_state == Active && m_version >= 2;
}

bool GlobalShortcutsPortal::wants(const QString &actionId) const
{
    for (const Binding &binding : m_bindings) {
        if (binding.actionId == actionId)
            return true;
    }
    return false;
}

void GlobalShortcutsPortal::setBindings(const QList<Binding> &bindings)
{
    const bool changed = !sameKeys(m_bindings, bindings);
    const bool wasEnabled = enabled();
    m_bindings = bindings;
    if (!changed)
        return;
    // A session binds once, so another set of keys needs another session.
    if (wasEnabled)
        stop();
    if (enabled())
        start();
}

void GlobalShortcutsPortal::refresh()
{
#ifdef HAVE_QT_DBUS
    if (enabled())
        return;
    if (!QDBusConnection::sessionBus().isConnected()) {
        setState(Unavailable, noBusText());
        return;
    }
    ++m_generation;
    probeVersion(m_generation);
#else
    if (!enabled())
        setState(Unavailable, noDbusText());
#endif
}

QString GlobalShortcutsPortal::problemFor(const QString &actionId) const
{
    if (m_state != Active)
        return {};
    if (!m_bound.contains(actionId))
        return tr("Your desktop did not accept this shortcut.");
    if (needsDesktopKey(actionId))
        return tr("Your desktop has no key for this. Choose one in its "
                  "settings.");
    return {};
}

bool GlobalShortcutsPortal::needsDesktopKey(const QString &actionId) const
{
    const auto bound = m_bound.constFind(actionId);
    return m_state == Active && bound != m_bound.constEnd()
        && bound->isEmpty();
}

QString GlobalShortcutsPortal::readableKey(const QString &desktopText)
{
    const qsizetype first = desktopText.indexOf(QLatin1Char('<'));
    if (first < 0)
        return desktopText;
    QString rest = desktopText.mid(first);
    static const QList<std::pair<QString, QStringList>> modifiers{
        { QStringLiteral("Ctrl"), { QStringLiteral("<control>"),
                                    QStringLiteral("<ctrl>"),
                                    QStringLiteral("<primary>") } },
        { QStringLiteral("Alt"), { QStringLiteral("<alt>") } },
        { QStringLiteral("Shift"), { QStringLiteral("<shift>") } },
        { QStringLiteral("Super"), { QStringLiteral("<super>"),
                                     QStringLiteral("<meta>") } },
    };
    QStringList parts;
    for (const auto &[name, tags] : modifiers) {
        for (const QString &tag : tags) {
            if (!rest.contains(tag, Qt::CaseInsensitive))
                continue;
            rest.remove(tag, Qt::CaseInsensitive);
            parts.append(name);
        }
    }
    rest = rest.trimmed();
    if (rest.isEmpty() || rest.contains(QLatin1Char('<')))
        return desktopText;
    parts.append(rest.size() == 1 ? rest.toUpper() : rest);
    return parts.join(QLatin1Char('+'));
}

QString GlobalShortcutsPortal::desktopKeyFor(const QString &actionId) const
{
    const QString key = m_bound.value(actionId);
    if (m_state != Active || key.isEmpty())
        return {};
    for (const Binding &binding : m_bindings) {
        if (binding.actionId == actionId)
            return sameKey(key, binding.sequence) ? QString()
                                                  : readableKey(key);
    }
    return {};
}

bool GlobalShortcutsPortal::hasModifier(const QString &desktopText)
{
    QString text = desktopText.trimmed();
    text.remove(QLatin1String("Num+"));
    return text.size() > 1
        && (text.contains(QLatin1Char('+')) || text.contains(QLatin1Char('>')));
}

bool GlobalShortcutsPortal::sameKey(const QString &desktopText,
                                    const QString &portableText)
{
    const auto parts = [](QString text) {
        text.replace(QLatin1Char('<'), QString());
        text.replace(QLatin1Char('>'), QLatin1Char('+'));
        QStringList out = text.toLower().split(QLatin1Char('+'));
        for (QString &part : out) {
            part = part.trimmed();
            if (part.startsWith(QLatin1String("press ")))
                part = part.mid(6).trimmed();
            if (part == QLatin1String("control")
                || part == QLatin1String("primary"))
                part = QStringLiteral("ctrl");
            else if (part == QLatin1String("super")
                     || part == QLatin1String("logo"))
                part = QStringLiteral("meta");
        }
        out.sort();
        return out;
    };
    if (portableText.isEmpty())
        return false;
    return parts(desktopText) == parts(portableText)
        || parts(desktopText) == parts(portalTrigger(portableText, true));
}

void GlobalShortcutsPortal::setState(State state, const QString &detail)
{
    if (m_state == state && m_detail == detail)
        return;
    m_state = state;
    m_detail = detail;
    Q_EMIT stateChanged();
}

void GlobalShortcutsPortal::start()
{
#ifdef HAVE_QT_DBUS
    if (!QDBusConnection::sessionBus().isConnected()) {
        ++m_generation;
        setState(Unavailable, noBusText());
        return;
    }
    if (!m_watcher) {
        m_watcher = new QDBusServiceWatcher(
            QLatin1String(kService), QDBusConnection::sessionBus(),
            QDBusServiceWatcher::WatchForOwnerChange, this);
        connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
                &GlobalShortcutsPortal::onPortalOwnerChanged);
    }
    beginSession();
#else
    qCInfo(lcGlobalShortcuts) << "built without QtDBus";
    setState(Unavailable, noDbusText());
#endif
}

#ifdef HAVE_QT_DBUS
void GlobalShortcutsPortal::beginSession()
{
    ++m_generation;
    setState(Connecting);
    probeVersion(m_generation);
}
#endif

void GlobalShortcutsPortal::teardown()
{
    ++m_generation;
#ifdef HAVE_QT_DBUS
    delete m_watcher;
    m_watcher = nullptr;
    unsubscribeSession();
    if (!m_sessionHandle.isEmpty())
        closeSession(m_sessionHandle);
    dropMonitor(true);
    m_presses.clear();
    m_pressTimer.stop();
#endif
    m_sessionHandle.clear();
    m_bound.clear();
    m_version = 0;
}

void GlobalShortcutsPortal::stop()
{
    teardown();
    setState(Off);
}

#ifdef HAVE_QT_DBUS
void GlobalShortcutsPortal::probeVersion(int generation)
{
    QDBusMessage probe = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    probe << QString::fromLatin1(kInterface) << QStringLiteral("version");
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(probe, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, generation](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                if (generation != m_generation)
                    return;
                const QDBusMessage reply = w->reply();
                if (reply.type() != QDBusMessage::ReplyMessage
                    || reply.arguments().isEmpty()) {
                    const QDBusError error = w->error();
                    qCInfo(lcGlobalShortcuts)
                        << "portal probe failed:" << error.name();
                    const bool noPortal =
                        error.type() == QDBusError::ServiceUnknown
                        || error.type() == QDBusError::NoReply
                        || error.type() == QDBusError::Timeout;
                    setState(Unavailable,
                             noPortal
                                 ? tr("xdg-desktop-portal is not running, so "
                                       "there is nobody to ask for global "
                                       "shortcuts.")
                                 : tr("Your desktop does not offer global "
                                       "shortcuts. It needs KDE Plasma 6, "
                                       "GNOME 48 or newer, or Hyprland."));
                    return;
                }
                const QVariant value = reply.arguments().first();
                if (!enabled()) {
                    setState(Off);
                    return;
                }
                m_version = qvariant_cast<QDBusVariant>(value)
                                .variant().toUInt();
                qCInfo(lcGlobalShortcuts)
                    << "portal GlobalShortcuts version" << m_version;
                registerApp(generation);
            });
}

void GlobalShortcutsPortal::registerApp(int generation)
{
    QString appId = QGuiApplication::desktopFileName();
    if (appId.endsWith(QLatin1String(".desktop")))
        appId.chop(8);
    if (appId.isEmpty() || QFile::exists(QStringLiteral("/.flatpak-info"))) {
        createSession(generation);
        return;
    }
    // Qt 6.10.1+ registered this connection itself during construction; a second Register is refused.
    if (QVersionNumber::fromString(QLatin1String(qVersion())) >= QVersionNumber(6, 10, 1)
        && qEnvironmentVariableIntValue("QT_NO_XDG_DESKTOP_PORTAL") == 0) {
        createSession(generation);
        return;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QLatin1String(kHostRegistry), QStringLiteral("Register"));
    call << appId << QVariantMap{};
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, generation](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                if (w->isError())
                    qCInfo(lcGlobalShortcuts)
                        << "app id registration skipped:" << w->error().name();
                if (generation == m_generation)
                    createSession(generation);
            });
}

void GlobalShortcutsPortal::createSession(int generation)
{
    const QString token = freshToken();
    auto onAnswer = [this, generation](uint response,
                                       const QVariantMap &results) {
        const QString handle = results.value(QStringLiteral("session_handle"))
                                   .toString();
        if (generation != m_generation) {
            if (response == 0 && !handle.isEmpty())
                closeSession(handle);
            return;
        }
        if (response != 0 || handle.isEmpty()) {
            setState(Failed,
                     tr("Your desktop refused to start a global shortcuts "
                        "session."));
            return;
        }
        m_sessionHandle = handle;
        subscribeSession();
        bindShortcuts(generation);
    };

    auto sub = portal::subscribeBeforeCall<GlobalShortcutsStep>(
        this, QDBusConnection::sessionBus().baseService(), token, onAnswer);

    QDBusMessage call = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QLatin1String(kInterface), QStringLiteral("CreateSession"));
    call << QVariantMap{
        { QStringLiteral("handle_token"), token },
        { QStringLiteral("session_handle_token"), freshToken() },
    };
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, generation, sub, onAnswer](QDBusPendingCallWatcher *w) mutable {
                w->deleteLater();
                QDBusPendingReply<QDBusObjectPath> reply = *w;
                if (reply.isError()) {
                    portal::dropSubscription(sub);
                    const QDBusError error = reply.error();
                    qCInfo(lcGlobalShortcuts)
                        << "session refused:" << error.name() << error.message();
                    // xdg-desktop-portal 1.22 answers this to an unknown app.
                    const bool unknownApp = error.name()
                        == QLatin1String("org.freedesktop.portal.Error.NotAllowed");
                    if (generation == m_generation)
                        setState(Failed, unknownApp
                                 ? tr("Your desktop doesn't recognise Lightning, "
                                      "because there is no working launcher for "
                                      "it. Add Lightning to your app menu and "
                                      "start it again.")
                                 : tr("Your desktop refused to start a global "
                                      "shortcuts session."));
                    return;
                }
                portal::reconcileRequestPath(this, sub, reply.value().path(),
                                             onAnswer);
            });
}

void GlobalShortcutsPortal::bindShortcuts(int generation)
{
    QList<PortalShortcut> shortcuts;
    for (const Binding &binding : std::as_const(m_bindings)) {
        PortalShortcut shortcut;
        shortcut.id = binding.actionId;
        shortcut.properties.insert(QStringLiteral("description"),
                                   binding.description);
        const QString trigger = portalTrigger(binding.sequence, binding.hold);
        if (!trigger.isEmpty())
            shortcut.properties.insert(QStringLiteral("preferred_trigger"),
                                       trigger);
        shortcuts.append(shortcut);
    }

    const QString token = freshToken();
    const qint64 askedAt = m_clock.elapsed();
    auto onAnswer = [this, generation, askedAt](uint response,
                                                const QVariantMap &results) {
        if (generation != m_generation)
            return;
        if (response == 0) {
            const QVariant bound = results.value(QStringLiteral("shortcuts"));
            const QList<PortalShortcut> list =
                bound.canConvert<QDBusArgument>()
                    ? qdbus_cast<QList<PortalShortcut>>(
                          bound.value<QDBusArgument>())
                    : QList<PortalShortcut>();
            m_bound.clear();
            for (const PortalShortcut &shortcut : list) {
                m_bound.insert(shortcut.id,
                               shortcut.properties
                                   .value(QStringLiteral("trigger_description"))
                                   .toString());
                m_accepted.insert(shortcut.id);
            }
            if (list.isEmpty())
                setState(Failed,
                         tr("Your desktop did not bind any of the "
                            "shortcuts."));
            else {
                setState(Active);
                if (generation == m_generation)
                    createMonitor(generation);
            }
        } else if (response == 1) {
            refused();
        } else if (m_clock.elapsed() - askedAt < kFastestCancelMs) {
            setState(Failed,
                     tr("Your desktop could not bind the shortcuts."));
        } else {
            setState(Failed,
                     tr("Your desktop was not allowed to set up these keys."));
            QTimer::singleShot(kRefusalDelayMs, this, [this, generation] {
                if (generation == m_generation)
                    refused();
            });
        }
    };
    auto sub = portal::subscribeBeforeCall<GlobalShortcutsStep>(
        this, QDBusConnection::sessionBus().baseService(), token, onAnswer);

    QDBusMessage call = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QLatin1String(kInterface), QStringLiteral("BindShortcuts"));
    call << QVariant::fromValue(QDBusObjectPath(m_sessionHandle))
         << QVariant::fromValue(shortcuts)
         << QString()
         << QVariantMap{ { QStringLiteral("handle_token"), token } };
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, generation, sub, onAnswer](QDBusPendingCallWatcher *w) mutable {
                w->deleteLater();
                QDBusPendingReply<QDBusObjectPath> reply = *w;
                if (reply.isError()) {
                    portal::dropSubscription(sub);
                    if (generation == m_generation)
                        setState(Failed,
                                 tr("Your desktop could not bind the "
                                    "shortcuts."));
                    return;
                }
                portal::reconcileRequestPath(this, sub, reply.value().path(),
                                             onAnswer);
            });
}

void GlobalShortcutsPortal::refused()
{
    QStringList ids;
    for (const Binding &binding : std::as_const(m_bindings)) {
        if (!m_accepted.contains(binding.actionId))
            ids.append(binding.actionId);
    }
    if (ids.isEmpty()) {
        for (const Binding &binding : std::as_const(m_bindings))
            ids.append(binding.actionId);
    }
    setState(Failed, tr("Your desktop was not allowed to set up these keys."));
    // Last: the receiver may bind the remaining shortcuts at once.
    Q_EMIT declined(ids);
}

void GlobalShortcutsPortal::createMonitor(int generation)
{
    bool wanted = false;
    for (const Binding &binding : std::as_const(m_bindings))
        wanted = wanted || binding.hold;
    if (!wanted)
        return;
    const QString token = freshToken();
    auto onAnswer = [this, generation](uint response,
                                       const QVariantMap &results) {
        const QString handle = results.value(QStringLiteral("session_handle"))
                                   .toString();
        if (response != 0 || handle.isEmpty())
            return;
        if (generation != m_generation) {
            closeSession(handle);
            return;
        }
        m_monitorHandle = handle;
        QDBusConnection::sessionBus().connect(
            QString(), QLatin1String(kPath), QLatin1String(kInhibit),
            QStringLiteral("StateChanged"), this,
            SLOT(onSessionState(QDBusObjectPath, QVariantMap)));
    };
    auto sub = portal::subscribeBeforeCall<GlobalShortcutsStep>(
        this, QDBusConnection::sessionBus().baseService(), token, onAnswer);
    QDBusMessage call = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QLatin1String(kInhibit), QStringLiteral("CreateMonitor"));
    call << QString()
         << QVariantMap{ { QStringLiteral("handle_token"), token },
                         { QStringLiteral("session_handle_token"),
                           freshToken() } };
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(call, kCallTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, sub, onAnswer](QDBusPendingCallWatcher *w) mutable {
                w->deleteLater();
                QDBusPendingReply<QDBusObjectPath> reply = *w;
                if (reply.isError()) {
                    portal::dropSubscription(sub);
                    qCInfo(lcGlobalShortcuts)
                        << "no session monitor:" << reply.error().name();
                    return;
                }
                portal::reconcileRequestPath(this, sub, reply.value().path(),
                                             onAnswer);
            });
}

void GlobalShortcutsPortal::dropMonitor(bool close)
{
    m_sessionLocked = false;
    if (m_monitorHandle.isEmpty())
        return;
    QDBusConnection::sessionBus().disconnect(
        QString(), QLatin1String(kPath), QLatin1String(kInhibit),
        QStringLiteral("StateChanged"), this,
        SLOT(onSessionState(QDBusObjectPath, QVariantMap)));
    if (close)
        closeSession(m_monitorHandle);
    m_monitorHandle.clear();
}

void GlobalShortcutsPortal::onSessionState(const QDBusObjectPath &session,
                                           const QVariantMap &state)
{
    if (m_monitorHandle.isEmpty() || session.path() != m_monitorHandle)
        return;
    constexpr uint kQueryEnd = 2;
    const uint phase = state.value(QStringLiteral("session-state")).toUInt();
    if (phase == kQueryEnd) {
        // Every monitor has to answer, or the logout waits for it.
        QDBusMessage answer = QDBusMessage::createMethodCall(
            QLatin1String(kService), QLatin1String(kPath),
            QLatin1String(kInhibit), QStringLiteral("QueryEndResponse"));
        answer << QVariant::fromValue(QDBusObjectPath(m_monitorHandle));
        QDBusConnection::sessionBus().asyncCall(answer, kCallTimeoutMs);
    }
    // KDE never sends the release of a key held while the session locks.
    const QVariant locked = state.value(QStringLiteral("screensaver-active"));
    if (locked.isValid())
        m_sessionLocked = locked.toBool();
    if (locked.toBool()) {
        m_presses.releaseAll();
        schedulePressTimer();
    }
}

PortalKeyPresses::Kind
GlobalShortcutsPortal::kindOf(const QString &actionId) const
{
    using Kind = PortalKeyPresses::Kind;
    for (const Binding &binding : m_bindings) {
        if (binding.actionId != actionId || !binding.hold)
            continue;
        const QString key = m_bound.value(actionId);
        return key.isEmpty() || hasModifier(key) ? Kind::Hold
                                                 : Kind::PlainHold;
    }
    return Kind::Toggle;
}

void GlobalShortcutsPortal::schedulePressTimer()
{
    if (const auto next = m_presses.nextDeadline())
        m_pressTimer.start(int(qMax<qint64>(0, *next - m_clock.elapsed())));
    else
        m_pressTimer.stop();
}

void GlobalShortcutsPortal::closeSession(const QString &handle)
{
    QDBusMessage close = QDBusMessage::createMethodCall(
        QLatin1String(kService), handle, QLatin1String(kSession),
        QStringLiteral("Close"));
    QDBusConnection::sessionBus().asyncCall(close, kCallTimeoutMs);
}

void GlobalShortcutsPortal::subscribeSession()
{
    if (m_subscribed)
        return;
    auto bus = QDBusConnection::sessionBus();
    bus.connect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                QStringLiteral("Activated"), this,
                SLOT(onPortalActivated(QDBusObjectPath, QString, qulonglong,
                                       QVariantMap)));
    bus.connect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                QStringLiteral("Deactivated"), this,
                SLOT(onPortalDeactivated(QDBusObjectPath, QString, qulonglong,
                                         QVariantMap)));
    bus.connect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                QStringLiteral("ShortcutsChanged"), this,
                SLOT(onShortcutsChanged(QDBusMessage)));
    bus.connect(QString(), m_sessionHandle, QLatin1String(kSession),
                QStringLiteral("Closed"), this,
                SLOT(onSessionClosed(QVariantMap)));
    m_subscribed = true;
}

void GlobalShortcutsPortal::unsubscribeSession()
{
    if (!m_subscribed)
        return;
    auto bus = QDBusConnection::sessionBus();
    bus.disconnect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                   QStringLiteral("Activated"), this,
                   SLOT(onPortalActivated(QDBusObjectPath, QString, qulonglong,
                                          QVariantMap)));
    bus.disconnect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                   QStringLiteral("Deactivated"), this,
                   SLOT(onPortalDeactivated(QDBusObjectPath, QString,
                                            qulonglong, QVariantMap)));
    bus.disconnect(QString(), QLatin1String(kPath), QLatin1String(kInterface),
                   QStringLiteral("ShortcutsChanged"), this,
                   SLOT(onShortcutsChanged(QDBusMessage)));
    bus.disconnect(QString(), m_sessionHandle, QLatin1String(kSession),
                   QStringLiteral("Closed"), this,
                   SLOT(onSessionClosed(QVariantMap)));
    m_subscribed = false;
}

void GlobalShortcutsPortal::onPortalActivated(const QDBusObjectPath &session,
                                              const QString &shortcutId,
                                              qulonglong timestamp,
                                              const QVariantMap &options)
{
    if (m_state != Active || session.path() != m_sessionHandle
        || !wants(shortcutId))
        return;
    const PortalKeyPresses::Kind kind = kindOf(shortcutId);
    // A repeat queued before the lock must not start a hold again.
    if (m_sessionLocked && kind != PortalKeyPresses::Kind::Toggle)
        return;
    m_activationToken =
        options.value(QStringLiteral("activation_token")).toString();
    m_presses.activated(shortcutId, kind,
                        { m_clock.elapsed(), timestamp });
    // A reported press has used it by now, and a repeat must not leave one.
    if (!m_presses.undecided(shortcutId))
        m_activationToken.clear();
    schedulePressTimer();
}

void GlobalShortcutsPortal::onPortalDeactivated(const QDBusObjectPath &session,
                                                const QString &shortcutId,
                                                qulonglong timestamp,
                                                const QVariantMap &)
{
    if (m_state != Active || session.path() != m_sessionHandle
        || !wants(shortcutId))
        return;
    m_presses.deactivated(shortcutId, { m_clock.elapsed(), timestamp });
    m_activationToken.clear();
    schedulePressTimer();
}

void GlobalShortcutsPortal::onShortcutsChanged(const QDBusMessage &message)
{
    const QList<QVariant> arguments = message.arguments();
    if (m_state != Active || arguments.size() < 2
        || arguments.at(0).value<QDBusObjectPath>().path() != m_sessionHandle)
        return;
    const auto list = qdbus_cast<QList<PortalShortcut>>(
        arguments.at(1).value<QDBusArgument>());
    const QHash<QString, QString> before = m_bound;
    const QString key = QStringLiteral("trigger_description");
    for (const PortalShortcut &shortcut : list) {
        if (wants(shortcut.id) && shortcut.properties.contains(key))
            m_bound.insert(shortcut.id,
                           shortcut.properties.value(key).toString());
    }
    if (m_bound != before)
        Q_EMIT stateChanged();
}

void GlobalShortcutsPortal::onPortalOwnerChanged(const QString &,
                                                 const QString &,
                                                 const QString &newOwner)
{
    if (!enabled())
        return;
    // A restarted portal keeps no sessions and sends no Session.Closed, so
    // without this the state would stay Active for ever with no key arriving.
    unsubscribeSession();
    m_sessionHandle.clear();
    m_bound.clear();
    dropMonitor(false);
    m_presses.clear();
    m_pressTimer.stop();
    m_version = 0;
    if (newOwner.isEmpty()) {
        qCInfo(lcGlobalShortcuts) << "portal went away";
        ++m_generation;
        setState(Unavailable,
                 tr("xdg-desktop-portal is not running, so there is nobody "
                    "to ask for global shortcuts."));
        return;
    }
    qCInfo(lcGlobalShortcuts) << "portal has a new owner, starting again";
    beginSession();
}

void GlobalShortcutsPortal::onSessionClosed(const QVariantMap &)
{
    qCInfo(lcGlobalShortcuts) << "portal closed the session";
    unsubscribeSession();
    m_sessionHandle.clear();
    dropMonitor(true);
    m_presses.clear();
    m_pressTimer.stop();
    ++m_generation;
    setState(Failed,
             tr("Your desktop ended the global shortcuts session. Turn this "
                "off and on again to start it again."));
}
#endif

QString GlobalShortcutsPortal::takeActivationToken()
{
    return std::exchange(m_activationToken, QString());
}

void GlobalShortcutsPortal::configure()
{
#ifdef HAVE_QT_DBUS
    if (!canConfigure())
        return;
    QDBusMessage call = QDBusMessage::createMethodCall(
        QLatin1String(kService), QLatin1String(kPath),
        QLatin1String(kInterface), QStringLiteral("ConfigureShortcuts"));
    call << QVariant::fromValue(QDBusObjectPath(m_sessionHandle))
         << QString() << QVariantMap{};
    QDBusConnection::sessionBus().asyncCall(call, kCallTimeoutMs);
#endif
}

#ifdef HAVE_QT_DBUS
#include "GlobalShortcutsPortal.moc"
#endif
