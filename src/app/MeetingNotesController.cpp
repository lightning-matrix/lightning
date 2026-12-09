#include "app/MeetingNotesController.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QVariantMap>

#include <algorithm>

namespace {
constexpr int kMaxIdLength = 128;

bool validKind(const QString &kind)
{
    return kind == QLatin1String("agenda")
        || kind == QLatin1String("followup");
}

QString trimmedBounded(const QString &text, int maxLength, bool *ok)
{
    *ok = false;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > maxLength)
        return {};
    *ok = true;
    return trimmed;
}
}

MeetingNotesController::MeetingNotesController(QObject *parent)
    : QObject(parent)
{
}

bool MeetingNotesController::validRoomId(const QString &roomId)
{
    // A composite timeline id (room + 0x1f + ...) must never be stored (§8).
    return roomId.size() > 1 && roomId.at(0) == QLatin1Char('!')
        && !roomId.contains(QChar(0x1f));
}

qint64 MeetingNotesController::nowMs() const
{
    return m_now ? m_now() : QDateTime::currentMSecsSinceEpoch();
}

void MeetingNotesController::openFor(const QString &filePath)
{
    close();
    m_path = filePath;
    load();
    bump();
}

void MeetingNotesController::close()
{
    const bool had = !m_path.isEmpty() || !m_items.isEmpty();
    m_path.clear();
    m_items.clear();
    m_nextId = 1;
    if (had)
        bump();
}

void MeetingNotesController::bump()
{
    ++m_revision;
    Q_EMIT changed();
}

void MeetingNotesController::setCurrentRoomId(const QString &roomId)
{
    if (m_currentRoomId == roomId)
        return;
    m_currentRoomId = roomId;
    Q_EMIT currentRoomIdChanged();
    Q_EMIT changed();
}

void MeetingNotesController::load()
{
    m_items.clear();
    QFile file(m_path);
    if (m_path.isEmpty() || !file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &v : root.value(QStringLiteral("items")).toArray()) {
        const QJsonObject o = v.toObject();
        Item item{ o.value(QStringLiteral("room")).toString(),
                   o.value(QStringLiteral("id")).toString(),
                   o.value(QStringLiteral("kind")).toString(),
                   o.value(QStringLiteral("text")).toString(),
                   o.value(QStringLiteral("author")).toString(),
                   o.value(QStringLiteral("done")).toBool(),
                   qint64(o.value(QStringLiteral("at")).toDouble()) };
        if (!validRoomId(item.roomId) || item.id.isEmpty()
            || item.id.size() > kMaxIdLength || !validKind(item.kind)
            || item.text.isEmpty() || item.text.size() > kMaxTextLength
            || item.author.size() > kMaxAuthorLength
            || m_items.size() >= kMaxEntries)
            continue;
        const bool duplicate = std::any_of(m_items.cbegin(), m_items.cend(),
                                           [&](const Item &seen) {
            return seen.roomId == item.roomId && seen.id == item.id;
        });
        if (duplicate)
            continue;
        m_items.append(item);
        bool numeric = false;
        const int numericId = item.id.toInt(&numeric);
        if (numeric && numericId >= m_nextId)
            m_nextId = numericId + 1;
    }
}

void MeetingNotesController::write()
{
    if (m_path.isEmpty())
        return;
    if (m_items.isEmpty()) {
        QFile::remove(m_path);
        return;
    }
    QJsonArray items;
    for (const Item &item : std::as_const(m_items)) {
        items.append(QJsonObject{
            { QStringLiteral("room"), item.roomId },
            { QStringLiteral("id"), item.id },
            { QStringLiteral("kind"), item.kind },
            { QStringLiteral("text"), item.text },
            { QStringLiteral("author"), item.author },
            { QStringLiteral("done"), item.done },
            { QStringLiteral("at"), double(item.atMs) } });
    }
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject{ { QStringLiteral("version"), 1 },
                                          { QStringLiteral("items"), items } })
                   .toJson(QJsonDocument::Compact));
    file.commit();
}

QVariantList MeetingNotesController::items() const
{
    QVariantList out;
    for (const Item &item : m_items)
        if (item.roomId == m_currentRoomId)
            out.append(QVariantMap{
                { QStringLiteral("id"), item.id },
                { QStringLiteral("kind"), item.kind },
                { QStringLiteral("text"), item.text },
                { QStringLiteral("author"), item.author },
                { QStringLiteral("done"), item.done },
                { QStringLiteral("atMs"), item.atMs } });
    return out;
}

QString MeetingNotesController::add(const QString &roomId, const QString &kind,
                                    const QString &text)
{
    if (m_path.isEmpty() || !validRoomId(roomId) || !validKind(kind)
        || m_items.size() >= kMaxEntries)
        return {};
    bool ok = false;
    const QString clean = trimmedBounded(text, kMaxTextLength, &ok);
    if (!ok)
        return {};
    Item item;
    item.roomId = roomId;
    item.id = QString::number(m_nextId++);
    item.kind = kind;
    item.text = clean;
    item.author = m_author ? m_author() : QString();
    if (item.author.size() > kMaxAuthorLength)
        item.author.truncate(kMaxAuthorLength);
    item.atMs = nowMs();
    m_items.append(item);
    write();
    bump();
    return item.id;
}

void MeetingNotesController::setText(const QString &roomId, const QString &id,
                                     const QString &text)
{
    bool ok = false;
    const QString clean = trimmedBounded(text, kMaxTextLength, &ok);
    if (!ok)
        return;
    for (Item &item : m_items) {
        if (item.roomId != roomId || item.id != id)
            continue;
        if (item.text == clean)
            return;
        item.text = clean;
        write();
        bump();
        return;
    }
}

void MeetingNotesController::setDone(const QString &roomId, const QString &id,
                                     bool done)
{
    for (Item &item : m_items) {
        if (item.roomId != roomId || item.id != id || item.done == done)
            continue;
        item.done = done;
        write();
        bump();
        return;
    }
}

void MeetingNotesController::remove(const QString &roomId, const QString &id)
{
    if (m_items.removeIf([&](const Item &item) {
            return item.roomId == roomId && item.id == id;
        }) == 0)
        return;
    write();
    bump();
}

void MeetingNotesController::clearDone(const QString &roomId)
{
    if (m_items.removeIf([&](const Item &item) {
            return item.roomId == roomId && item.done;
        }) == 0)
        return;
    write();
    bump();
}

QString MeetingNotesController::exportFileName(const QString &roomId) const
{
    Q_UNUSED(roomId);
    return QStringLiteral("lightning-meeting-notes-%1.txt")
        .arg(QDateTime::currentDateTime().toString(
            QStringLiteral("yyyyMMdd-HHmm")));
}

QString MeetingNotesController::exportText(const QString &roomId) const
{
    if (!validRoomId(roomId))
        return {};
    QStringList agenda;
    QStringList followUps;
    for (const Item &item : m_items) {
        if (item.roomId != roomId)
            continue;
        const QString author = item.author.isEmpty()
            ? tr("Unknown author")
            : item.author;
        if (item.kind == QLatin1String("agenda"))
            agenda.append(QStringLiteral("- %1 (%2)").arg(item.text, author));
        else
            followUps.append(QStringLiteral("[%1] %2 (%3)")
                                 .arg(item.done ? QStringLiteral("x")
                                                : QStringLiteral(" "),
                                      item.text, author));
    }
    const QString name = m_nameOf ? m_nameOf(roomId) : QString();
    QStringList out;
    out.append(tr("Meeting notes"));
    out.append(tr("Room: %1").arg(name.isEmpty() ? roomId : name));
    out.append(tr("Exported: %1")
                   .arg(QDateTime::currentDateTime().toString(
                       QStringLiteral("yyyy-MM-dd HH:mm"))));
    out.append(QString());
    out.append(tr("Agenda"));
    if (agenda.isEmpty())
        out.append(tr("(none)"));
    else
        out.append(agenda);
    out.append(QString());
    out.append(tr("Follow-ups"));
    if (followUps.isEmpty())
        out.append(tr("(none)"));
    else
        out.append(followUps);
    return out.join(QChar('\n')) + QChar('\n');
}

void MeetingNotesController::exportTo(const QUrl &file, const QString &roomId)
{
    const QString path = file.isLocalFile() ? file.toLocalFile()
                                            : file.toString();
    if (path.isEmpty()) {
        Q_EMIT exportFinished(false, tr("No file was chosen."));
        return;
    }
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) {
        Q_EMIT exportFinished(false, out.errorString());
        return;
    }
    out.write(exportText(roomId).toUtf8());
    if (!out.commit()) {
        Q_EMIT exportFinished(false, out.errorString());
        return;
    }
    Q_EMIT exportFinished(true, QString());
}
