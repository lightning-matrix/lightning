#include "app/RoomKnowledgeController.h"

#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUrl>
#include <QUuid>

#include <utility>

#include <algorithm>

namespace {
constexpr int kMaxFileBytes = 256 * 1024;
constexpr int kMaxTitleChars = 200;
constexpr int kMaxOwnerChars = 100;
constexpr int kMaxNoteChars = 500;
constexpr int kMaxIdChars = 64;

bool parseRevision(const QJsonObject &o,
                   QString *title, QString *owner, qint64 *decidedAtMs,
                   QString *supersedes, QString *visibility, QString *note)
{
    if (title)
        *title = o.value(QStringLiteral("title")).toString();
    if (owner)
        *owner = o.value(QStringLiteral("owner")).toString();
    if (decidedAtMs)
        *decidedAtMs = qint64(o.value(QStringLiteral("decided")).toDouble());
    if (supersedes)
        *supersedes = o.value(QStringLiteral("supersedes")).toString();
    if (visibility)
        *visibility = o.value(QStringLiteral("visibility")).toString();
    if (note)
        *note = o.value(QStringLiteral("note")).toString();
    return true;
}
}

RoomKnowledgeController::RoomKnowledgeController(QObject *parent)
    : QObject(parent)
{
}

void RoomKnowledgeController::setClient(MatrixClient *client)
{
    m_client = client;
}

QString RoomKnowledgeController::cleanText(const QString &text, int limit)
{
    QString out = text;
    out.remove(QChar(0x1f));
    out = out.trimmed();
    if (out.size() > limit)
        out = out.left(limit);
    return out;
}

bool RoomKnowledgeController::validRoomId(const QString &roomId)
{
    return roomId.startsWith(QLatin1Char('!')) && roomId.size() <= 255
        && !roomId.contains(QChar(0x1f))
        && !MatrixClient::isThreadTimelineId(roomId);
}

bool RoomKnowledgeController::validEventId(const QString &eventId)
{
    return eventId.startsWith(QLatin1Char('$')) && eventId.size() <= 255
        && !eventId.contains(QChar(0x1f));
}

QString RoomKnowledgeController::permalink(const QString &roomId,
                                           const QString &eventId)
{
    const auto encodeId = [](const QString &id) {
        return QString::fromLatin1(QUrl::toPercentEncoding(
            id, QByteArrayLiteral("!$:@")));
    };
    return QStringLiteral("https://matrix.to/#/%1/%2")
        .arg(encodeId(roomId), encodeId(eventId));
}

QString RoomKnowledgeController::newId(const QString &prefix)
{
    const QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return prefix + uuid.left(kMaxIdChars - prefix.size());
}

QString RoomKnowledgeController::isoDate(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms).toUTC()
        .date().toString(Qt::ISODate);
}

QString RoomKnowledgeController::visibilityName(const QString &visibility)
{
    return visibility == QLatin1String("shared") ? QStringLiteral("shared")
                                                 : QStringLiteral("local");
}

void RoomKnowledgeController::bump()
{
    ++m_revision;
    Q_EMIT changed();
}

void RoomKnowledgeController::fail(const QString &message)
{
    m_error = message;
    Q_EMIT actionFailed(message);
    Q_EMIT changed();
}

void RoomKnowledgeController::openFor(const QString &path)
{
    close();
    m_path = path;
    load();
    m_loaded = true;
    bump();
}

void RoomKnowledgeController::close()
{
    const bool had = !m_path.isEmpty() || !m_decisions.isEmpty()
        || !m_pages.isEmpty() || m_loaded;
    m_path.clear();
    m_loaded = false;
    m_error.clear();
    m_decisions.clear();
    m_pages.clear();
    if (had)
        bump();
}

void RoomKnowledgeController::load()
{
    m_decisions.clear();
    m_pages.clear();
    if (m_path.isEmpty())
        return;
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly))
        return;
    if (file.size() > kMaxFileBytes) {
        m_error = tr("The knowledge file is too large.");
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();

    for (const QJsonValue &value :
         root.value(QStringLiteral("decisions")).toArray()) {
        if (m_decisions.size() >= kMaxDecisions)
            break;
        const QJsonObject o = value.toObject();
        Decision decision;
        decision.id = o.value(QStringLiteral("id")).toString();
        decision.roomId = o.value(QStringLiteral("room")).toString();
        decision.sourceEventId = o.value(QStringLiteral("source")).toString();
        decision.title = o.value(QStringLiteral("title")).toString()
                             .left(kMaxTitleChars);
        decision.owner = o.value(QStringLiteral("owner")).toString()
                             .left(kMaxOwnerChars);
        decision.decidedAtMs =
            qint64(o.value(QStringLiteral("decided")).toDouble());
        decision.supersedesEventId =
            o.value(QStringLiteral("supersedes")).toString();
        decision.published = o.value(QStringLiteral("published")).toBool();
        decision.publishedAtMs =
            qint64(o.value(QStringLiteral("publishedAt")).toDouble());
        decision.createdAtMs =
            qint64(o.value(QStringLiteral("created")).toDouble());
        decision.updatedAtMs =
            qint64(o.value(QStringLiteral("updated")).toDouble());
        if (decision.id.isEmpty() || decision.id.size() > kMaxIdChars
            || !validRoomId(decision.roomId)
            || !validEventId(decision.sourceEventId)
            || decision.title.isEmpty() || decision.owner.isEmpty()
            || decision.decidedAtMs <= 0 || decision.createdAtMs <= 0)
            continue;
        if (!decision.supersedesEventId.isEmpty()
            && !validEventId(decision.supersedesEventId))
            decision.supersedesEventId.clear();
        for (const QJsonValue &rv :
             o.value(QStringLiteral("revisions")).toArray()) {
            if (decision.revisions.size() >= kMaxRevisions)
                break;
            Revision revision;
            const QJsonObject ro = rv.toObject();
            parseRevision(ro, &revision.title, &revision.owner,
                          &revision.decidedAtMs, &revision.supersedesEventId,
                          nullptr, nullptr);
            revision.atMs = qint64(ro.value(QStringLiteral("at")).toDouble());
            if (revision.atMs > 0)
                decision.revisions.append(revision);
        }
        if (decision.revisions.isEmpty()) {
            Revision initial;
            initial.atMs = decision.createdAtMs;
            initial.title = decision.title;
            initial.owner = decision.owner;
            initial.decidedAtMs = decision.decidedAtMs;
            initial.supersedesEventId = decision.supersedesEventId;
            decision.revisions.append(initial);
        }
        m_decisions.append(decision);
    }

    for (const QJsonValue &value : root.value(QStringLiteral("pages")).toArray()) {
        if (m_pages.size() >= kMaxPages)
            break;
        const QJsonObject o = value.toObject();
        Page page;
        page.id = o.value(QStringLiteral("id")).toString();
        page.roomId = o.value(QStringLiteral("room")).toString();
        page.title = o.value(QStringLiteral("title")).toString()
                         .left(kMaxTitleChars);
        page.visibility = visibilityName(
            o.value(QStringLiteral("visibility")).toString());
        page.createdAtMs = qint64(o.value(QStringLiteral("created")).toDouble());
        page.updatedAtMs = qint64(o.value(QStringLiteral("updated")).toDouble());
        if (page.id.isEmpty() || page.id.size() > kMaxIdChars
            || !validRoomId(page.roomId) || page.title.isEmpty()
            || page.createdAtMs <= 0)
            continue;
        for (const QJsonValue &rv :
             o.value(QStringLiteral("revisions")).toArray()) {
            if (page.revisions.size() >= kMaxRevisions)
                break;
            Revision revision;
            const QJsonObject ro = rv.toObject();
            parseRevision(ro, &revision.title, nullptr, nullptr, nullptr,
                          &revision.visibility, nullptr);
            revision.atMs = qint64(ro.value(QStringLiteral("at")).toDouble());
            if (revision.atMs > 0)
                page.revisions.append(revision);
        }
        for (const QJsonValue &ev :
             o.value(QStringLiteral("entries")).toArray()) {
            if (page.entries.size() >= kMaxEntriesPerPage)
                break;
            const QJsonObject eo = ev.toObject();
            PageEntry entry;
            entry.id = eo.value(QStringLiteral("id")).toString();
            entry.sourceEventId = eo.value(QStringLiteral("source")).toString();
            entry.note = eo.value(QStringLiteral("note")).toString()
                             .left(kMaxNoteChars);
            entry.createdAtMs =
                qint64(eo.value(QStringLiteral("created")).toDouble());
            if (entry.id.isEmpty() || entry.id.size() > kMaxIdChars
                || !validEventId(entry.sourceEventId)
                || entry.createdAtMs <= 0)
                continue;
            for (const QJsonValue &rv :
                 eo.value(QStringLiteral("revisions")).toArray()) {
                if (entry.revisions.size() >= kMaxRevisions)
                    break;
                Revision revision;
                const QJsonObject ro = rv.toObject();
                parseRevision(ro, nullptr, nullptr, nullptr, nullptr, nullptr,
                              &revision.note);
                revision.atMs =
                    qint64(ro.value(QStringLiteral("at")).toDouble());
                if (revision.atMs > 0)
                    entry.revisions.append(revision);
            }
            if (entry.revisions.isEmpty()) {
                Revision initial;
                initial.atMs = entry.createdAtMs;
                initial.note = entry.note;
                entry.revisions.append(initial);
            }
            page.entries.append(entry);
        }
        if (page.revisions.isEmpty()) {
            Revision initial;
            initial.atMs = page.createdAtMs;
            initial.title = page.title;
            initial.visibility = page.visibility;
            page.revisions.append(initial);
        }
        m_pages.append(page);
    }
}

void RoomKnowledgeController::write()
{
    if (m_path.isEmpty())
        return;
    QJsonArray decisions;
    for (const Decision &decision : std::as_const(m_decisions)) {
        QJsonArray revisions;
        const qsizetype first =
            std::max<qsizetype>(0, decision.revisions.size() - kMaxRevisions);
        for (qsizetype i = first; i < decision.revisions.size(); ++i) {
            const Revision &revision = decision.revisions.at(i);
            QJsonObject ro{ { QStringLiteral("at"), double(revision.atMs) },
                            { QStringLiteral("title"), revision.title },
                            { QStringLiteral("owner"), revision.owner },
                            { QStringLiteral("decided"),
                              double(revision.decidedAtMs) } };
            if (!revision.supersedesEventId.isEmpty())
                ro.insert(QStringLiteral("supersedes"),
                          revision.supersedesEventId);
            revisions.append(ro);
        }
        QJsonObject o{ { QStringLiteral("id"), decision.id },
                       { QStringLiteral("room"), decision.roomId },
                       { QStringLiteral("source"), decision.sourceEventId },
                       { QStringLiteral("title"), decision.title },
                       { QStringLiteral("owner"), decision.owner },
                       { QStringLiteral("decided"), double(decision.decidedAtMs) },
                       { QStringLiteral("created"), double(decision.createdAtMs) },
                       { QStringLiteral("updated"), double(decision.updatedAtMs) },
                       { QStringLiteral("published"), decision.published },
                       { QStringLiteral("revisions"), revisions } };
        if (!decision.supersedesEventId.isEmpty())
            o.insert(QStringLiteral("supersedes"), decision.supersedesEventId);
        if (decision.publishedAtMs > 0)
            o.insert(QStringLiteral("publishedAt"),
                     double(decision.publishedAtMs));
        decisions.append(o);
    }
    QJsonArray pages;
    for (const Page &page : std::as_const(m_pages)) {
        QJsonArray revisions;
        const qsizetype first =
            std::max<qsizetype>(0, page.revisions.size() - kMaxRevisions);
        for (qsizetype i = first; i < page.revisions.size(); ++i) {
            const Revision &revision = page.revisions.at(i);
            revisions.append(QJsonObject{
                { QStringLiteral("at"), double(revision.atMs) },
                { QStringLiteral("title"), revision.title },
                { QStringLiteral("visibility"), revision.visibility } });
        }
        QJsonArray entries;
        for (const PageEntry &entry : page.entries) {
            QJsonArray entryRevisions;
            const qsizetype entryFirst =
                std::max<qsizetype>(0, entry.revisions.size() - kMaxRevisions);
            for (qsizetype i = entryFirst; i < entry.revisions.size(); ++i) {
                entryRevisions.append(QJsonObject{
                    { QStringLiteral("at"),
                      double(entry.revisions.at(i).atMs) },
                    { QStringLiteral("note"), entry.revisions.at(i).note } });
            }
            entries.append(QJsonObject{
                { QStringLiteral("id"), entry.id },
                { QStringLiteral("source"), entry.sourceEventId },
                { QStringLiteral("note"), entry.note },
                { QStringLiteral("created"), double(entry.createdAtMs) },
                { QStringLiteral("revisions"), entryRevisions } });
        }
        pages.append(QJsonObject{
            { QStringLiteral("id"), page.id },
            { QStringLiteral("room"), page.roomId },
            { QStringLiteral("title"), page.title },
            { QStringLiteral("visibility"), page.visibility },
            { QStringLiteral("created"), double(page.createdAtMs) },
            { QStringLiteral("updated"), double(page.updatedAtMs) },
            { QStringLiteral("revisions"), revisions },
            { QStringLiteral("entries"), entries } });
    }
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        m_error = tr("The knowledge file could not be written.");
        return;
    }
    file.write(QJsonDocument(QJsonObject{
        { QStringLiteral("version"), 1 },
        { QStringLiteral("decisions"), decisions },
        { QStringLiteral("pages"), pages } }).toJson(QJsonDocument::Compact));
    if (!file.commit())
        m_error = tr("The knowledge file could not be written.");
}

RoomKnowledgeController::Decision *RoomKnowledgeController::findDecision(
    const QString &id)
{
    for (Decision &decision : m_decisions)
        if (decision.id == id)
            return &decision;
    return nullptr;
}

const RoomKnowledgeController::Decision *RoomKnowledgeController::findDecision(
    const QString &id) const
{
    for (const Decision &decision : m_decisions)
        if (decision.id == id)
            return &decision;
    return nullptr;
}

RoomKnowledgeController::Page *RoomKnowledgeController::findPage(
    const QString &id)
{
    for (Page &page : m_pages)
        if (page.id == id)
            return &page;
    return nullptr;
}

const RoomKnowledgeController::Page *RoomKnowledgeController::findPage(
    const QString &id) const
{
    for (const Page &page : m_pages)
        if (page.id == id)
            return &page;
    return nullptr;
}

RoomKnowledgeController::PageEntry *RoomKnowledgeController::findEntry(
    Page &page, const QString &entryId)
{
    for (PageEntry &entry : page.entries)
        if (entry.id == entryId)
            return &entry;
    return nullptr;
}

void RoomKnowledgeController::appendRevision(Decision &decision)
{
    Revision revision;
    revision.atMs = QDateTime::currentMSecsSinceEpoch();
    revision.title = decision.title;
    revision.owner = decision.owner;
    revision.decidedAtMs = decision.decidedAtMs;
    revision.supersedesEventId = decision.supersedesEventId;
    decision.revisions.append(revision);
    while (decision.revisions.size() > kMaxRevisions)
        decision.revisions.removeFirst();
}

void RoomKnowledgeController::appendRevision(Page &page)
{
    Revision revision;
    revision.atMs = QDateTime::currentMSecsSinceEpoch();
    revision.title = page.title;
    revision.visibility = page.visibility;
    page.revisions.append(revision);
    while (page.revisions.size() > kMaxRevisions)
        page.revisions.removeFirst();
}

void RoomKnowledgeController::appendRevision(PageEntry &entry)
{
    Revision revision;
    revision.atMs = QDateTime::currentMSecsSinceEpoch();
    revision.note = entry.note;
    entry.revisions.append(revision);
    while (entry.revisions.size() > kMaxRevisions)
        entry.revisions.removeFirst();
}

QVariantMap RoomKnowledgeController::decisionMap(
    const Decision &decision) const
{
    return {
        { QStringLiteral("id"), decision.id },
        { QStringLiteral("roomId"), decision.roomId },
        { QStringLiteral("sourceEventId"), decision.sourceEventId },
        { QStringLiteral("sourceUrl"),
          permalink(decision.roomId, decision.sourceEventId) },
        { QStringLiteral("supersedesEventId"), decision.supersedesEventId },
        { QStringLiteral("supersedesUrl"),
          decision.supersedesEventId.isEmpty()
              ? QString()
              : permalink(decision.roomId, decision.supersedesEventId) },
        { QStringLiteral("title"), decision.title },
        { QStringLiteral("owner"), decision.owner },
        { QStringLiteral("decidedAtMs"), decision.decidedAtMs },
        { QStringLiteral("decidedDate"), isoDate(decision.decidedAtMs) },
        { QStringLiteral("published"), decision.published },
        { QStringLiteral("publishedAtMs"), decision.publishedAtMs },
        { QStringLiteral("createdAtMs"), decision.createdAtMs },
        { QStringLiteral("updatedAtMs"), decision.updatedAtMs },
        { QStringLiteral("revisionCount"), decision.revisions.size() },
        { QStringLiteral("message"), decisionText(decision) },
    };
}

QVariantMap RoomKnowledgeController::pageMap(const Page &page) const
{
    QVariantList entries;
    for (const PageEntry &entry : page.entries) {
        entries.append(QVariantMap{
            { QStringLiteral("id"), entry.id },
            { QStringLiteral("sourceEventId"), entry.sourceEventId },
            { QStringLiteral("sourceUrl"),
              permalink(page.roomId, entry.sourceEventId) },
            { QStringLiteral("note"), entry.note },
            { QStringLiteral("createdAtMs"), entry.createdAtMs },
            { QStringLiteral("revisionCount"), entry.revisions.size() },
        });
    }
    return {
        { QStringLiteral("id"), page.id },
        { QStringLiteral("roomId"), page.roomId },
        { QStringLiteral("title"), page.title },
        { QStringLiteral("visibility"), page.visibility },
        { QStringLiteral("createdAtMs"), page.createdAtMs },
        { QStringLiteral("updatedAtMs"), page.updatedAtMs },
        { QStringLiteral("revisionCount"), page.revisions.size() },
        { QStringLiteral("entries"), entries },
    };
}

QVariantList RoomKnowledgeController::decisionsFor(
    const QString &roomId) const
{
    QVariantList out;
    for (const Decision &decision : m_decisions)
        if (decision.roomId == roomId)
            out.append(decisionMap(decision));
    return out;
}

QVariantMap RoomKnowledgeController::decision(const QString &id) const
{
    const Decision *decision = findDecision(id);
    return decision ? decisionMap(*decision) : QVariantMap{};
}

QVariantList RoomKnowledgeController::decisionRevisions(
    const QString &id) const
{
    QVariantList out;
    const Decision *decision = findDecision(id);
    if (!decision)
        return out;
    for (const Revision &revision : decision->revisions) {
        out.append(QVariantMap{
            { QStringLiteral("atMs"), revision.atMs },
            { QStringLiteral("title"), revision.title },
            { QStringLiteral("owner"), revision.owner },
            { QStringLiteral("decidedAtMs"), revision.decidedAtMs },
            { QStringLiteral("supersedesEventId"),
              revision.supersedesEventId },
        });
    }
    return out;
}

QString RoomKnowledgeController::captureDecision(
    const QString &roomId, const QString &sourceEventId, const QString &title,
    const QString &owner, qint64 decidedAtMs,
    const QString &supersedesEventId)
{
    if (!m_loaded || m_path.isEmpty()) {
        fail(tr("No account is open."));
        return {};
    }
    if (!validRoomId(roomId) || !validEventId(sourceEventId)) {
        fail(tr("A decision needs a room and a source message."));
        return {};
    }
    const QString cleanTitle = cleanText(title, kMaxTitleChars);
    const QString cleanOwner = cleanText(owner, kMaxOwnerChars);
    if (cleanTitle.isEmpty() || cleanOwner.isEmpty() || decidedAtMs <= 0) {
        fail(tr("A decision needs a title, an owner and a date."));
        return {};
    }
    if (!supersedesEventId.isEmpty() && !validEventId(supersedesEventId)) {
        fail(tr("The superseded message is not an event id."));
        return {};
    }
    if (m_decisions.size() >= kMaxDecisions) {
        fail(tr("The decision register is full."));
        return {};
    }
    Decision decision;
    decision.id = newId(QStringLiteral("d"));
    decision.roomId = roomId;
    decision.sourceEventId = sourceEventId;
    decision.title = cleanTitle;
    decision.owner = cleanOwner;
    decision.decidedAtMs = decidedAtMs;
    decision.supersedesEventId = supersedesEventId;
    decision.createdAtMs = QDateTime::currentMSecsSinceEpoch();
    decision.updatedAtMs = decision.createdAtMs;
    appendRevision(decision);
    m_decisions.append(decision);
    m_error.clear();
    write();
    bump();
    return decision.id;
}

bool RoomKnowledgeController::reviseDecision(const QString &id,
                                             const QString &title,
                                             const QString &owner,
                                             qint64 decidedAtMs,
                                             const QString &supersedesEventId)
{
    Decision *decision = findDecision(id);
    if (!decision)
        return false;
    const QString cleanTitle = cleanText(title, kMaxTitleChars);
    const QString cleanOwner = cleanText(owner, kMaxOwnerChars);
    if (cleanTitle.isEmpty() || cleanOwner.isEmpty() || decidedAtMs <= 0) {
        fail(tr("A decision needs a title, an owner and a date."));
        return false;
    }
    if (!supersedesEventId.isEmpty() && !validEventId(supersedesEventId)) {
        fail(tr("The superseded message is not an event id."));
        return false;
    }
    if (decision->title == cleanTitle && decision->owner == cleanOwner
        && decision->decidedAtMs == decidedAtMs
        && decision->supersedesEventId == supersedesEventId)
        return false;
    decision->title = cleanTitle;
    decision->owner = cleanOwner;
    decision->decidedAtMs = decidedAtMs;
    decision->supersedesEventId = supersedesEventId;
    decision->updatedAtMs = QDateTime::currentMSecsSinceEpoch();
    appendRevision(*decision);
    m_error.clear();
    write();
    bump();
    return true;
}

bool RoomKnowledgeController::removeDecision(const QString &id)
{
    for (int i = 0; i < m_decisions.size(); ++i) {
        if (m_decisions.at(i).id != id)
            continue;
        m_decisions.removeAt(i);
        write();
        bump();
        return true;
    }
    return false;
}

QString RoomKnowledgeController::decisionText(const Decision &decision) const
{
    QString text = QStringLiteral("Decision: %1\nOwner: %2\nDate: %3\nSource: %4")
                       .arg(decision.title, decision.owner,
                            isoDate(decision.decidedAtMs),
                            permalink(decision.roomId,
                                      decision.sourceEventId));
    if (!decision.supersedesEventId.isEmpty())
        text += QStringLiteral("\nSupersedes: %1")
                    .arg(permalink(decision.roomId,
                                   decision.supersedesEventId));
    return text;
}

QString RoomKnowledgeController::decisionMessageText(const QString &id) const
{
    const Decision *decision = findDecision(id);
    return decision ? decisionText(*decision) : QString();
}

bool RoomKnowledgeController::publishDecision(const QString &id)
{
    Decision *decision = findDecision(id);
    if (!decision)
        return false;
    if (decision->published) {
        fail(tr("This decision is already published."));
        return false;
    }
    if (!m_client || !m_client->isLoggedIn()) {
        fail(tr("Publish needs a signed-in account."));
        return false;
    }
    if (!validRoomId(decision->roomId)) {
        fail(tr("A decision needs a room."));
        return false;
    }
    m_client->sendTextMessage(decision->roomId, decisionText(*decision));
    decision->published = true;
    decision->publishedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_error.clear();
    write();
    bump();
    return true;
}

QVariantList RoomKnowledgeController::pagesFor(const QString &roomId) const
{
    QVariantList out;
    for (const Page &page : m_pages)
        if (page.roomId == roomId)
            out.append(pageMap(page));
    return out;
}

QVariantMap RoomKnowledgeController::page(const QString &id) const
{
    const Page *page = findPage(id);
    return page ? pageMap(*page) : QVariantMap{};
}

QVariantList RoomKnowledgeController::pageRevisions(const QString &id) const
{
    QVariantList out;
    const Page *page = findPage(id);
    if (!page)
        return out;
    for (const Revision &revision : page->revisions) {
        out.append(QVariantMap{
            { QStringLiteral("atMs"), revision.atMs },
            { QStringLiteral("title"), revision.title },
            { QStringLiteral("visibility"), revision.visibility },
        });
    }
    return out;
}

QString RoomKnowledgeController::createPage(const QString &roomId,
                                            const QString &title,
                                            const QString &visibility)
{
    if (!m_loaded || m_path.isEmpty()) {
        fail(tr("No account is open."));
        return {};
    }
    if (!validRoomId(roomId)) {
        fail(tr("A knowledge page needs a room."));
        return {};
    }
    const QString cleanTitle = cleanText(title, kMaxTitleChars);
    if (cleanTitle.isEmpty()) {
        fail(tr("A knowledge page needs a title."));
        return {};
    }
    if (m_pages.size() >= kMaxPages) {
        fail(tr("The knowledge page list is full."));
        return {};
    }
    Page page;
    page.id = newId(QStringLiteral("p"));
    page.roomId = roomId;
    page.title = cleanTitle;
    page.visibility = visibilityName(visibility);
    page.createdAtMs = QDateTime::currentMSecsSinceEpoch();
    page.updatedAtMs = page.createdAtMs;
    appendRevision(page);
    m_pages.append(page);
    m_error.clear();
    write();
    bump();
    return page.id;
}

bool RoomKnowledgeController::removePage(const QString &id)
{
    for (int i = 0; i < m_pages.size(); ++i) {
        if (m_pages.at(i).id != id)
            continue;
        m_pages.removeAt(i);
        write();
        bump();
        return true;
    }
    return false;
}

bool RoomKnowledgeController::setPageVisibility(const QString &id,
                                                const QString &visibility)
{
    Page *page = findPage(id);
    if (!page)
        return false;
    const QString next = visibilityName(visibility);
    if (page->visibility == next)
        return false;
    page->visibility = next;
    page->updatedAtMs = QDateTime::currentMSecsSinceEpoch();
    appendRevision(*page);
    write();
    bump();
    return true;
}

bool RoomKnowledgeController::addPageEntry(const QString &pageId,
                                           const QString &sourceEventId,
                                           const QString &note)
{
    Page *page = findPage(pageId);
    if (!page)
        return false;
    if (!validEventId(sourceEventId)) {
        fail(tr("An entry needs a source message."));
        return false;
    }
    if (page->entries.size() >= kMaxEntriesPerPage) {
        fail(tr("This knowledge page is full."));
        return false;
    }
    PageEntry entry;
    entry.id = newId(QStringLiteral("e"));
    entry.sourceEventId = sourceEventId;
    entry.note = cleanText(note, kMaxNoteChars);
    entry.createdAtMs = QDateTime::currentMSecsSinceEpoch();
    appendRevision(entry);
    page->entries.append(entry);
    page->updatedAtMs = entry.createdAtMs;
    m_error.clear();
    write();
    bump();
    return true;
}

QVariantList RoomKnowledgeController::pageEntryRevisions(
    const QString &pageId, const QString &entryId) const
{
    QVariantList out;
    const Page *page = findPage(pageId);
    if (!page)
        return out;
    for (const PageEntry &entry : page->entries) {
        if (entry.id != entryId)
            continue;
        for (const Revision &revision : entry.revisions) {
            out.append(QVariantMap{
                { QStringLiteral("atMs"), revision.atMs },
                { QStringLiteral("note"), revision.note },
            });
        }
        break;
    }
    return out;
}

bool RoomKnowledgeController::revisePageEntry(const QString &pageId,
                                              const QString &entryId,
                                              const QString &note)
{
    Page *page = findPage(pageId);
    if (!page)
        return false;
    PageEntry *entry = findEntry(*page, entryId);
    if (!entry)
        return false;
    const QString cleanNote = cleanText(note, kMaxNoteChars);
    if (entry->note == cleanNote)
        return false;
    entry->note = cleanNote;
    appendRevision(*entry);
    page->updatedAtMs = QDateTime::currentMSecsSinceEpoch();
    write();
    bump();
    return true;
}

bool RoomKnowledgeController::removePageEntry(const QString &pageId,
                                              const QString &entryId)
{
    Page *page = findPage(pageId);
    if (!page)
        return false;
    for (int i = 0; i < page->entries.size(); ++i) {
        if (page->entries.at(i).id != entryId)
            continue;
        page->entries.removeAt(i);
        page->updatedAtMs = QDateTime::currentMSecsSinceEpoch();
        write();
        bump();
        return true;
    }
    return false;
}

QString RoomKnowledgeController::pageText(const QString &id) const
{
    const Page *page = findPage(id);
    if (!page)
        return {};
    QString text = QStringLiteral("# %1\n").arg(page->title);
    text += page->visibility == QLatin1String("shared")
        ? tr("Declared for sharing; not published.") + QLatin1Char('\n')
        : tr("Local only; not published.") + QLatin1Char('\n');
    for (const PageEntry &entry : page->entries) {
        if (!entry.note.isEmpty())
            text += QStringLiteral("\n%1\n").arg(entry.note);
        else
            text += QLatin1Char('\n');
        text += permalink(page->roomId, entry.sourceEventId) + QLatin1Char('\n');
    }
    return text;
}

QVariantMap RoomKnowledgeController::sourceState(const QString &roomId,
                                                 const QString &eventId) const
{
    if (!m_client || !validRoomId(roomId) || !validEventId(eventId))
        return { { QStringLiteral("known"), false } };
    for (const TimelineEvent &event : m_client->timeline(roomId)) {
        if (event.eventId != eventId)
            continue;
        return {
            { QStringLiteral("known"), true },
            { QStringLiteral("available"), !event.redacted },
            { QStringLiteral("redacted"), event.redacted },
            { QStringLiteral("edited"), event.edited },
        };
    }
    return { { QStringLiteral("known"), false } };
}
