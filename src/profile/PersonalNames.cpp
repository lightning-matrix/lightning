#include "profile/PersonalNames.h"

#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"
#include "models/TextFold.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace {
const QString kType = QStringLiteral("org.lightning_matrix.personal_names");
constexpr qsizetype kMaxBytes = 16 * 1024;

bool validUserId(const QString &id)
{
    return id.size() > 2 && id.size() <= 255 && id.startsWith(QLatin1Char('@'))
        && id.indexOf(QLatin1Char(':')) > 0;
}

bool looksLikeUserId(const QString &name)
{
    const QString folded = name.normalized(QString::NormalizationForm_KC);
    return folded.startsWith(QLatin1Char('@')) && folded.contains(QLatin1Char(':'));
}

QString cleaned(const QString &name)
{
    return matrix::presentable_name::sanitized(name, PersonalNames::kMaxNameLength);
}
}

const QString &PersonalNames::eventType() { return kType; }

PersonalNames::PersonalNames(QObject *parent) : QObject(parent) {}

void PersonalNames::setMirror(MirrorLoad load, MirrorSave save)
{
    m_mirrorLoad = std::move(load);
    m_mirrorSave = std::move(save);
}

void PersonalNames::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    reset();
    if (!m_client)
        return;
    connect(m_client, &MatrixClient::loggedOut, this, &PersonalNames::reset);
    connect(m_client, &MatrixClient::loginSucceeded, this,
            [this](const QString &userId) { startSession(userId); });
    connect(m_client, &MatrixClient::initialSyncDoneChanged, this, [this] {
        if (m_client && m_client->initialSyncDone())
            refresh();
    });
    connect(m_client, &MatrixClient::accountPrefChanged, this,
            [this](const QString &type) {
        if (type == kType)
            refresh();
    });
    connect(m_client, &MatrixClient::accountPrefRead, this,
            [this](const QString &type, bool present, const QVariantMap &content) {
        if (type == kType)
            onRead(present, content);
    });
    connect(m_client, &MatrixClient::accountPrefReadFailed, this,
            [this](const QString &type, const QString &category) {
        if (type == kType)
            onReadFailed(category);
    });
    connect(m_client, &MatrixClient::accountPrefWritten, this,
            [this](const QString &type, bool ok, const QString &category) {
        if (type == kType)
            onWritten(ok, category);
    });
    if (m_client->isLoggedIn() && !m_client->currentUserId().isEmpty())
        startSession(m_client->currentUserId());
}

bool PersonalNames::supported() const
{
    return m_client && !m_userId.isEmpty() && m_client->supportsAccountPrefs();
}

bool PersonalNames::sessionCurrent() const
{
    return supported() && m_client->currentUserId() == m_userId;
}

void PersonalNames::startSession(const QString &userId)
{
    reset();
    m_userId = userId;
    // An offline start has no server copy to read; the mirror is what shows.
    if (m_mirrorLoad && !m_userId.isEmpty()) {
        Names names;
        if (parse({ { QStringLiteral("version"), 1 },
                    { QStringLiteral("names"), m_mirrorLoad(m_userId) } },
                  true, names))
            adopt(names, false);
    }
    Q_EMIT stateChanged();
    refresh();
}

void PersonalNames::reset()
{
    m_userId.clear();
    m_writing.clear();
    m_changeUser.clear();
    m_changeName.clear();
    m_error.clear();
    m_pendingReads = 0;
    m_busy = false;
    m_fetchingForWrite = false;
    m_staleRetried = false;
    m_reloadOwed = false;
    adopt({}, false);
    Q_EMIT stateChanged();
}

void PersonalNames::adopt(const Names &names, bool saveMirror)
{
    QHash<QString, QString> next;
    for (auto it = names.cbegin(); it != names.cend(); ++it) {
        const QString name = cleaned(it.value());
        if (!name.isEmpty() && it.key() != m_userId)
            next.insert(it.key(), name);
    }
    QStringList moved;
    for (auto it = next.cbegin(); it != next.cend(); ++it)
        if (m_shown.value(it.key()) != it.value())
            moved.append(it.key());
    for (auto it = m_shown.cbegin(); it != m_shown.cend(); ++it)
        if (!next.contains(it.key()))
            moved.append(it.key());
    if (saveMirror && m_mirrorSave && !m_userId.isEmpty() && names != m_names)
        m_mirrorSave(m_userId, content(names).value(QStringLiteral("names")).toMap());
    m_names = names;
    if (moved.isEmpty())
        return;
    m_shown = std::move(next);
    ++m_revision;
    Q_EMIT revisionChanged();
    Q_EMIT changed(moved.size() == 1 ? moved.constFirst() : QString());
}

QString PersonalNames::nameFor(const QString &userId) const
{
    return m_shown.value(userId);
}

QString PersonalNames::shown(const QString &userId, const QString &fallback) const
{
    const QString own = m_shown.value(userId);
    return own.isEmpty() ? fallback : own;
}

bool PersonalNames::has(const QString &userId) const
{
    return m_shown.contains(userId);
}

bool PersonalNames::canName(const QString &userId) const
{
    return sessionCurrent() && validUserId(userId) && userId != m_userId;
}

QString PersonalNames::roomTitle(const QString &roomId, const QString &title) const
{
    if (m_shown.isEmpty() || !m_client || roomId.isEmpty())
        return title;
    return shown(m_client->roomInfo(roomId).namePeerId, title);
}

QList<PersonalNameMatch> PersonalNames::matching(const QString &query) const
{
    QString typed = query.trimmed();
    if (typed.startsWith(QLatin1Char('@')))
        typed = typed.mid(1);
    const QString needle = textfold::fold(typed);
    QList<PersonalNameMatch> found;
    if (needle.isEmpty())
        return found;
    for (auto it = m_shown.cbegin(); it != m_shown.cend(); ++it) {
        const QString name = textfold::fold(it.value());
        if (name.startsWith(needle) || name.contains(QLatin1Char(' ') + needle))
            found.append({ it.key(), it.value() });
    }
    std::sort(found.begin(), found.end(),
              [](const PersonalNameMatch &a, const PersonalNameMatch &b) {
        const int order = a.name.compare(b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.userId < b.userId;
    });
    return found;
}

bool PersonalNames::matches(const QString &query) const
{
    return !matching(query).isEmpty();
}

bool PersonalNames::parse(const QVariantMap &content, bool present, Names &out)
{
    out.clear();
    if (!present)
        return true;
    const QVariant version = content.value(QStringLiteral("version"));
    bool number = false;
    const double value = version.toDouble(&number);
    const QVariant names = content.value(QStringLiteral("names"));
    if (content.size() != 2 || !number || version.typeId() == QMetaType::QString
        || value != 1.0 || names.typeId() != QMetaType::QVariantMap)
        return false;
    const QVariantMap map = names.toMap();
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        if (!validUserId(it.key()) || it.value().typeId() != QMetaType::QString
            || it.value().toString().trimmed().isEmpty())
            return false;
        out.insert(it.key(), it.value().toString());
    }
    return fits(out);
}

QVariantMap PersonalNames::content(const Names &names)
{
    QVariantMap map;
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        map.insert(it.key(), it.value());
    return { { QStringLiteral("version"), 1 }, { QStringLiteral("names"), map } };
}

bool PersonalNames::fits(const Names &names)
{
    return QJsonDocument(QJsonObject::fromVariantMap(content(names)))
               .toJson(QJsonDocument::Compact).size() <= kMaxBytes;
}

void PersonalNames::refresh()
{
    if (m_busy) {
        m_reloadOwed = true;
        return;
    }
    if (!sessionCurrent())
        return;
    ++m_pendingReads;
    m_client->readAccountPref(kType);
}

bool PersonalNames::set(const QString &userId, const QString &name)
{
    if (m_busy)
        return false;
    const QString own = cleaned(name);
    if (own.isEmpty())
        return remove(userId);
    if (looksLikeUserId(own) && own != userId) {
        finish(tr("A Matrix ID cannot be used as a name."));
        return false;
    }
    return change(userId, own);
}

bool PersonalNames::remove(const QString &userId)
{
    return change(userId, QString());
}

void PersonalNames::clearError()
{
    if (m_error.isEmpty())
        return;
    m_error.clear();
    Q_EMIT stateChanged();
}

bool PersonalNames::change(const QString &userId, const QString &name)
{
    if (m_busy || !canName(userId))
        return false;
    m_busy = true;
    m_staleRetried = false;
    m_changeUser = userId;
    m_changeName = name;
    m_error.clear();
    Q_EMIT stateChanged();
    if (m_pendingReads == 0)
        readForWrite();
    return true;
}

void PersonalNames::readForWrite()
{
    m_fetchingForWrite = true;
    ++m_pendingReads;
    m_client->readAccountPref(kType);
}

void PersonalNames::onRead(bool present, const QVariantMap &content)
{
    if (m_pendingReads == 0 || !sessionCurrent())
        return;
    --m_pendingReads;
    if (m_busy && !m_fetchingForWrite) {
        // This read was sent before the change; the change needs a newer one.
        if (m_pendingReads == 0)
            readForWrite();
        return;
    }
    Names names;
    const bool readable = parse(content, present, names);
    if (!m_fetchingForWrite) {
        if (readable)
            adopt(names, true);
        return;
    }
    m_fetchingForWrite = false;
    if (!readable) {
        finish(tr("Your saved names could not be read, so nothing was changed."));
        return;
    }
    mergeAndWrite(std::move(names));
}

void PersonalNames::onReadFailed(const QString &category)
{
    if (m_pendingReads == 0 || !sessionCurrent())
        return;
    --m_pendingReads;
    if (m_busy && !m_fetchingForWrite) {
        if (m_pendingReads == 0)
            readForWrite();
        return;
    }
    if (!m_fetchingForWrite)
        return;
    m_fetchingForWrite = false;
    finish(category == QLatin1String("invalid_content")
               ? tr("Your saved names could not be read, so nothing was changed.")
               : tr("The name could not be saved. Try again."));
}

void PersonalNames::mergeAndWrite(Names names)
{
    // One entry only: writing the whole local copy would undo what another
    // device changed since the last read.
    const Names before = names;
    if (m_changeName.isEmpty())
        names.remove(m_changeUser);
    else
        names.insert(m_changeUser, m_changeName);
    if (names == before) {
        adopt(names, true);
        finish({});
        return;
    }
    if (!m_changeName.isEmpty() && !fits(names)) {
        adopt(before, true);
        finish(tr("There is no room for another name. Remove one first."));
        return;
    }
    m_writing = names;
    m_client->writeAccountPref(kType, content(names));
}

void PersonalNames::onWritten(bool ok, const QString &category)
{
    if (!m_busy || m_fetchingForWrite || m_pendingReads > 0 || !sessionCurrent())
        return;
    if (!ok && category == QLatin1String("stale_absence") && !m_staleRetried) {
        m_staleRetried = true;
        readForWrite();
        return;
    }
    if (ok) {
        adopt(m_writing, true);
        m_reloadOwed = true;
    }
    finish(ok ? QString() : tr("The name could not be saved. Try again."));
}

void PersonalNames::finish(const QString &error)
{
    const bool worked = m_busy && error.isEmpty();
    const QString userId = m_changeUser;
    m_busy = false;
    m_writing.clear();
    m_changeUser.clear();
    m_changeName.clear();
    m_error = error;
    const bool reload = std::exchange(m_reloadOwed, false);
    Q_EMIT stateChanged();
    if (worked)
        Q_EMIT saved(userId);
    if (reload)
        refresh();
}
