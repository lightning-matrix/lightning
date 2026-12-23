#include "app/GlobalShortcutController.h"

#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>

#include <utility>

namespace {
// One physical press can arrive as a key event and from the desktop.
constexpr qint64 kSamePressMs = 400;
// The press that started a hold may still be on its way to the window.
constexpr qint64 kSettleMs = 30;
// A desktop that never reports the release must not leave a microphone open.
constexpr int kLongestHoldMs = 2 * 60 * 1000;

bool isCharacter(int key)
{
    return key > Qt::Key_Space && key < Qt::Key_Escape;
}

QString pushToTalkId()
{
    return QStringLiteral("call.pushToTalk");
}
}

QStringList GlobalShortcutController::eligibleActions()
{
    return { QStringLiteral("app.toggleWindow"),
             pushToTalkId(),
             QStringLiteral("call.toggleMute"),
             QStringLiteral("call.toggleDeafen"),
             QStringLiteral("call.leave"),
             QStringLiteral("call.toggleScreenShare") };
}

bool GlobalShortcutController::allowedWhileLocked(const QString &actionId)
{
    return actionId == QLatin1String("call.toggleMute")
        || actionId == QLatin1String("call.leave")
        || actionId == QLatin1String("app.toggleWindow");
}

GlobalShortcutController::GlobalShortcutController(
    SettingsManager *settings, ShortcutRegistry *registry,
    GlobalShortcutBackend *backend, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
    , m_registry(registry)
    , m_backend(backend)
{
    m_backend->setParent(this);
    m_clock.start();
    m_holdLimit.setSingleShot(true);
    m_holdLimit.setInterval(kLongestHoldMs);
    connect(&m_holdLimit, &QTimer::timeout, this,
            &GlobalShortcutController::endHold);
    connect(m_backend, &GlobalShortcutBackend::stateChanged, this,
            &GlobalShortcutController::onBackendState);
    connect(m_backend, &GlobalShortcutBackend::declined, this,
            &GlobalShortcutController::onBackendDeclined);
    connect(m_backend, &GlobalShortcutBackend::activated, this,
            &GlobalShortcutController::onBackendActivated);
    connect(m_backend, &GlobalShortcutBackend::deactivated, this,
            &GlobalShortcutController::onBackendDeactivated);
    connect(m_registry, &ShortcutRegistry::bindingsChanged, this,
            &GlobalShortcutController::sync);
    connect(m_settings, &SettingsManager::globalShortcutActionsChanged, this,
            &GlobalShortcutController::sync);
    if (auto *gui = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        connect(gui, &QGuiApplication::focusWindowChanged, this,
                [this] { dropHold(InApp); });
        connect(gui, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState state) {
                    if (state != Qt::ApplicationActive)
                        dropHold(InApp);
                    else if (!m_stopped)
                        m_backend->retryRefused();
                });
    }
    sync();
}

void GlobalShortcutController::setMicrophone(Microphone microphone)
{
    endHold();
    m_microphone = std::move(microphone);
}

void GlobalShortcutController::setLocked(bool locked)
{
    m_locked = locked;
    if (locked)
        endHold();
}

void GlobalShortcutController::callChanged()
{
    if (m_holds != 0 && m_microphone.openableCall() != m_heldCall)
        endHold();
}

void GlobalShortcutController::shutdown()
{
    endHold();
    m_stopped = true;
    m_bindings.clear();
    m_backend->setBindings({});
}

bool GlobalShortcutController::available() const
{
    return m_backend->state() != GlobalShortcutBackend::Unavailable;
}

bool GlobalShortcutController::anyGlobal() const
{
    const QStringList actions = m_settings->globalShortcutActions();
    for (const QString &id : actions) {
        if (eligible(id))
            return true;
    }
    return false;
}

bool GlobalShortcutController::isDeclined(const QString &actionId) const
{
    // A profile copied from another platform may carry refusals.
    return m_backend->desktopOwnsKeys()
        && m_settings->declinedGlobalShortcuts().contains(actionId);
}

void GlobalShortcutController::onBackendDeclined(const QStringList &actionIds)
{
    QStringList refused = m_settings->declinedGlobalShortcuts();
    for (const QString &id : actionIds) {
        if (!refused.contains(id))
            refused.append(id);
    }
    m_settings->setDeclinedGlobalShortcuts(refused);
    sync();
}

QString GlobalShortcutController::statusText() const
{
    return m_backend->state() == GlobalShortcutBackend::Off
        ? QString() : m_backend->statusText();
}

bool GlobalShortcutController::eligible(const QString &actionId) const
{
    return eligibleActions().contains(actionId);
}

bool GlobalShortcutController::isGlobal(const QString &actionId) const
{
    return eligible(actionId)
        && m_settings->globalShortcutActions().contains(actionId);
}

void GlobalShortcutController::setGlobal(const QString &actionId, bool global)
{
    if (!eligible(actionId) || isGlobal(actionId) == global)
        return;
    if (isDeclined(actionId)) {
        QStringList refused = m_settings->declinedGlobalShortcuts();
        refused.removeAll(actionId);
        m_settings->setDeclinedGlobalShortcuts(refused);
    }
    QStringList actions = m_settings->globalShortcutActions();
    if (global)
        actions.append(actionId);
    else
        actions.removeAll(actionId);
    m_settings->setGlobalShortcutActions(actions);
}

QString GlobalShortcutController::noteFor(const QString &actionId) const
{
    if (!isGlobal(actionId))
        return {};
    if (isDeclined(actionId))
        return tr("Your desktop was not allowed to set up this key. Turn "
                  "Global off and on to try again.");
    if (m_backend->state() == GlobalShortcutBackend::Failed)
        return m_backend->statusText();
    if (!m_backend->desktopOwnsKeys()
        && m_registry->sequenceFor(actionId).isEmpty())
        return tr("This needs a key. Choose one with Change.");
    return m_backend->problemFor(actionId);
}

QString GlobalShortcutController::hintFor(const QString &actionId) const
{
    if (!isGlobal(actionId) || !noteFor(actionId).isEmpty())
        return {};
    const QKeySequence keys = QKeySequence::fromString(
        m_registry->sequenceFor(actionId), QKeySequence::PortableText);
    if (keys.count() != 1)
        return {};
    const Qt::KeyboardModifiers mods = keys[0].keyboardModifiers();
    if (m_backend->elevatedWindowsHidePlainKeys()
        && !(mods & (Qt::ControlModifier | Qt::AltModifier)))
        return tr("This does not work while a program running as administrator "
                  "is in front. Add Ctrl or Alt if you need it there.");
    if (!isCharacter(keys[0].key()) || !mods.testFlag(Qt::ControlModifier) || !mods.testFlag(Qt::AltModifier)
        || mods.testFlag(Qt::MetaModifier) || !m_backend->altGrIsCtrlAlt())
        return {};
    return tr("AltGr counts as Ctrl+Alt, so typing with it can press this too.");
}

void GlobalShortcutController::setCapturing(QObject *owner, bool capturing)
{
    if (!owner || (!capturing && owner != m_capturer))
        return;
    if (!capturing) {
        capturerGone(owner);
        return;
    }
    if (owner == m_capturer)
        return;
    m_capturer = owner;
    connect(owner, &QObject::destroyed, this,
            &GlobalShortcutController::capturerGone, Qt::UniqueConnection);
    dropHold(Global);
    m_backend->setSuspended(true);
}

void GlobalShortcutController::capturerGone(QObject *owner)
{
    if (owner != m_capturer)
        return;
    m_capturer = nullptr;
    m_backend->setSuspended(false);
}

QStringList GlobalShortcutController::variantsOf(const QString &sequence) const
{
    const QKeySequence keys =
        QKeySequence::fromString(sequence, QKeySequence::PortableText);
    if (keys.count() != 1)
        return {};
    const Qt::KeyboardModifiers base = keys[0].keyboardModifiers();
    const Qt::KeyboardModifiers altGr = Qt::ControlModifier | Qt::AltModifier;
    QStringList out;
    for (int bits = 1; bits < 8; ++bits) {
        Qt::KeyboardModifiers mods = base;
        mods.setFlag(Qt::ShiftModifier,
                     base.testFlag(Qt::ShiftModifier) || (bits & 1));
        mods.setFlag(Qt::ControlModifier,
                     base.testFlag(Qt::ControlModifier) || (bits & 2));
        mods.setFlag(Qt::AltModifier,
                     base.testFlag(Qt::AltModifier) || (bits & 4));
        // AltGr with a character key is typing.
        if (isCharacter(keys[0].key()) && (mods & altGr) == altGr
            && (base & altGr) != altGr)
            continue;
        const QString text =
            QKeySequence(QKeyCombination(mods, keys[0].key()))
                .toString(QKeySequence::PortableText);
        if (mods == base || out.contains(text)
            || text == QLatin1String("Alt+F4")
            || !m_registry->actionForSequence(text).isEmpty())
            continue;
        out.append(text);
    }
    return out;
}

QString GlobalShortcutController::desktopKeyFor(const QString &actionId) const
{
    return isGlobal(actionId) ? m_backend->desktopKeyFor(actionId) : QString();
}

bool GlobalShortcutController::needsDesktopKey(const QString &actionId) const
{
    return isGlobal(actionId) && m_backend->needsDesktopKey(actionId);
}

void GlobalShortcutController::sync()
{
    if (m_stopped)
        return;
    QList<GlobalShortcutBackend::Binding> bindings;
    const QStringList actions = eligibleActions();
    for (const QString &id : actions) {
        if (!isGlobal(id) || isDeclined(id))
            continue;
        bindings.append(GlobalShortcutBackend::Binding{
            id, m_registry->descriptionFor(id), m_registry->sequenceFor(id),
            id == pushToTalkId(), {} });
        // Someone who is sprinting with Shift held must still be heard.
        if (id == pushToTalkId() && m_backend->matchesModifiersExactly())
            bindings.last().variants = variantsOf(bindings.last().sequence);
    }
    // The backend gives the old keys back, and with them any release event.
    if (!GlobalShortcutBackend::sameKeys(m_bindings, bindings))
        dropHold(Global);
    m_bindings = bindings;
    m_backend->setBindings(bindings);
    ++m_revision;
    Q_EMIT changed();
}

void GlobalShortcutController::onBackendState()
{
    if (m_backend->state() != GlobalShortcutBackend::Active)
        dropHold(Global);
    ++m_revision;
    Q_EMIT changed();
}

void GlobalShortcutController::onBackendActivated(const QString &actionId)
{
    if (m_stopped || m_capturer || !isGlobal(actionId)
        || (m_locked && !allowedWhileLocked(actionId))) {
        m_backend->takeActivationToken();
        return;
    }
    if (actionId == pushToTalkId())
        beginHold(Global);
    else if (claim(actionId, Global))
        Q_EMIT activated(actionId);
    // Qt reads the token while the window is raised. One left over, or never
    // used, must not reach a later raise or a child process.
    m_backend->takeActivationToken();
    if (std::exchange(m_tokenInEnvironment, false))
        qunsetenv("XDG_ACTIVATION_TOKEN");
}

bool GlobalShortcutController::useActivationToken()
{
    const QString token = m_backend->takeActivationToken();
    if (token.isEmpty())
        return false;
    m_tokenInEnvironment = true;
    qputenv("XDG_ACTIVATION_TOKEN", token.toLatin1());
    return true;
}

void GlobalShortcutController::onBackendDeactivated(const QString &actionId)
{
    if (actionId == pushToTalkId())
        endHold();
}

bool GlobalShortcutController::claimInApp(const QString &actionId)
{
    return claim(actionId, InApp);
}

bool GlobalShortcutController::claim(const QString &actionId, Source source)
{
    const qint64 now = m_clock.elapsed();
    const auto last = m_lastPress.constFind(actionId);
    if (last != m_lastPress.constEnd() && last->source != source
        && now - last->atMs < kSamePressMs)
        return false;
    m_lastPress.insert(actionId, Press{ source, now });
    return true;
}

void GlobalShortcutController::pushToTalkPressed()
{
    if (!m_stopped)
        beginHold(InApp);
}

void GlobalShortcutController::beginHold(Source source)
{
    if (m_locked || !m_microphone.openableCall || !m_microphone.setMuted)
        return;
    const bool starting = m_holds == 0;
    if (starting) {
        const QString call = m_microphone.openableCall();
        if (call.isEmpty())
            return;
        m_heldCall = call;
    }
    if (source == InApp && !(m_holds & InApp)) {
        m_otherKeys.clear();
        m_inAppSinceMs = m_clock.elapsed();
        const QKeySequence keys = QKeySequence::fromString(
            m_registry->sequenceFor(pushToTalkId()),
            QKeySequence::PortableText);
        m_pushToTalkKey = keys.isEmpty() ? 0 : int(keys[0].key());
        QCoreApplication::instance()->installEventFilter(this);
    }
    m_holds |= source;
    if (!starting)
        return;
    m_holdLimit.start();
    m_microphone.setMuted(m_heldCall, false);
    Q_EMIT pushToTalkHeldChanged();
}

void GlobalShortcutController::dropHold(Source source)
{
    if (!(m_holds & source))
        return;
    if (m_holds == source) {
        endHold();
        return;
    }
    m_holds &= ~source;
    if (source == InApp)
        QCoreApplication::instance()->removeEventFilter(this);
}

void GlobalShortcutController::endHold()
{
    if (m_holds == 0)
        return;
    m_holds = 0;
    m_holdLimit.stop();
    m_otherKeys.clear();
    QCoreApplication::instance()->removeEventFilter(this);
    const QString call = std::exchange(m_heldCall, QString());
    m_microphone.setMuted(call, true);
    Q_EMIT pushToTalkHeldChanged();
}

quint64 GlobalShortcutController::physicalKey(const QKeyEvent &event)
{
    if (event.nativeScanCode() != 0)
        return event.nativeScanCode();
    if (event.nativeVirtualKey() != 0)
        return (quint64(1) << 32) | event.nativeVirtualKey();
    return (quint64(2) << 32) | quint64(event.key());
}

// An in-app hold ends on the release of any key that was not itself pressed
// during the hold. The release of the push-to-talk key cannot be recognised by
// name: it reports another key() once a modifier is up or the layout differs.
bool GlobalShortcutController::eventFilter(QObject *watched, QEvent *event)
{
    const QEvent::Type type = event->type();
    if ((type == QEvent::KeyPress || type == QEvent::KeyRelease)
        && (m_holds & InApp) && watched->isWindowType()) {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (!key->isAutoRepeat()) {
            if (type == QEvent::KeyRelease) {
                if (!m_otherKeys.remove(physicalKey(*key)))
                    endHold();
            } else if (key->key() != m_pushToTalkKey
                       && m_clock.elapsed() - m_inAppSinceMs > kSettleMs) {
                m_otherKeys.insert(physicalKey(*key));
            }
        }
    }
    return QObject::eventFilter(watched, event);
}
