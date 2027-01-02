#include "summaries/SummarySource.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QSet>

#include <algorithm>

namespace summaries {
namespace {

QString t(const char *source)
{
    return QCoreApplication::translate("Summaries", source);
}

// A catalogue without the entry yields the source with "%n" in it; English
// then gets a real plural instead of "(s)".
QString countText(const char *source, const char *one, const char *many, int n)
{
    const QString raw =
        QCoreApplication::translate("Summaries", source, nullptr, n);
    const QString bare =
        QString::fromLatin1(source)
            .replace(QLatin1String("%n"), QString::number(n));
    QString result = raw == bare
        ? QString::fromUtf8(n == 1 ? one : many)
        : raw;
    return result.replace(QLatin1String("%n"), QString::number(n));
}

QString normaliseText(QString text)
{
    QString out;
    out.reserve(text.size());
    bool pendingSpace = false;
    for (const QChar ch : text) {
        const ushort u = ch.unicode();
        if (ch.isSpace() || u < 0x20 || u == 0x7f || u == 0x2028 || u == 0x2029) {
            pendingSpace = !out.isEmpty();
            continue;
        }
        if (pendingSpace) {
            out += QLatin1Char(' ');
            pendingSpace = false;
        }
        out += ch;
    }
    return out;
}

QString cappedText(QString text, int maxChars)
{
    if (maxChars < 0 || text.size() <= maxChars)
        return text;
    if (maxChars == 0)
        return {};
    return text.left(maxChars - 1) + QChar(0x2026);
}

QString sanitisedSpeaker(const TimelineEvent &event)
{
    QString speaker =
        event.senderDisplayName.isEmpty() ? event.sender : event.senderDisplayName;
    QString out;
    out.reserve(speaker.size());
    for (const QChar ch : speaker) {
        const ushort u = ch.unicode();
        if (ch == QLatin1Char('[') || ch == QLatin1Char(']')
            || ch == QLatin1Char('<') || ch == QLatin1Char('>')
            || u < 0x20 || u == 0x7f)
            continue;
        out += ch;
    }
    out.truncate(64);
    return out;
}

bool isStateLike(const TimelineEvent &event)
{
    return event.type == TimelineEvent::StateChange
        || !event.stateKind.isEmpty() || !event.membershipChange.isEmpty()
        || !event.profileNameChange.isEmpty() || event.profileAvatarChanged;
}

bool startsAtOldestRealRow(const QList<TimelineEvent> &events, int row)
{
    for (int i = 0; i < events.size(); ++i) {
        if (!events.at(i).isVirtual())
            return row <= i;
    }
    return false;
}

SourceSet baseSet(ScopeKind kind, const QString &roomId,
                  const QString &threadRootId)
{
    SourceSet set;
    set.kind = kind;
    set.roomId = roomId;
    set.threadRootId = threadRootId;
    return set;
}

void appendItem(SourceSet &set, const TimelineEvent &event,
                const ExtractOptions &opts, const TextFor &textFor)
{
    QString raw = textFor ? textFor(event) : QString();
    if (raw.isEmpty())
        raw = placeholderFor(event);
    const QString text = cappedText(normaliseText(raw), opts.maxCharsPerItem);
    if (text.isEmpty()) {
        ++set.coverage.other;
        return;
    }

    SourceItem item;
    item.eventId = event.eventId;
    item.speaker = sanitisedSpeaker(event);
    item.ts = event.timestamp;
    item.text = text;
    item.contentHash = QCryptographicHash::hash(text.toUtf8(),
                                                QCryptographicHash::Sha256);
    set.items.append(item);
}

void classifyRow(SourceSet &set, const TimelineEvent &event,
                 const ExtractOptions &opts, const TextFor &textFor)
{
    if (event.isVirtual())
        return;
    ++set.coverage.scanned;

    if (event.undecryptable) {
        ++set.coverage.undecryptable;
        return;
    }
    if (event.redacted) {
        ++set.coverage.redacted;
        return;
    }
    if (event.isLocalEcho || event.status != TimelineEvent::Sent) {
        ++set.coverage.notSent;
        return;
    }
    if (event.type == TimelineEvent::CallEvent || isStateLike(event)) {
        ++set.coverage.other;
        return;
    }
    appendItem(set, event, opts, textFor);
}

void finish(SourceSet &set, const QList<TimelineEvent> &events,
            const ExtractOptions &opts)
{
    const int maxItems = opts.maxItems;
    const int maxTotal = opts.maxTotalChars;
    qsizetype totalChars = 0;
    for (const SourceItem &item : set.items)
        totalChars += item.text.size();

    while (!set.items.isEmpty()
           && ((maxItems >= 0 && set.items.size() > maxItems)
               || (maxTotal >= 0 && totalChars > maxTotal))) {
        totalChars -= set.items.first().text.size();
        set.items.removeFirst();
        ++set.coverage.droppedForCap;
    }

    for (int i = 0; i < set.items.size(); ++i)
        set.items[i].ref = QStringLiteral("m%1").arg(i + 1);

    set.coverage.included = set.items.size();
    if (!set.items.isEmpty()) {
        set.coverage.first = set.items.first().ts;
        set.coverage.last = set.items.last().ts;
    }

    if (set.kind != ScopeKind::Thread && set.threadRootId.isEmpty()) {
        QSet<QString> roots;
        for (const TimelineEvent &event : events) {
            if (event.isThreadRoot && !event.eventId.isEmpty())
                roots.insert(event.eventId);
        }
        for (const SourceItem &item : set.items) {
            if (roots.contains(item.eventId)) {
                set.coverage.threadRepliesExcluded = true;
                break;
            }
        }
    }
}

} // namespace

QString placeholderFor(const TimelineEvent &event)
{
    switch (event.type) {
    case TimelineEvent::Image:
        return QStringLiteral("[image]");
    case TimelineEvent::Video:
        return QStringLiteral("[video]");
    case TimelineEvent::Audio:
        return QStringLiteral("[audio]");
    case TimelineEvent::File:
        return QStringLiteral("[file]");
    case TimelineEvent::Sticker:
        return QStringLiteral("[sticker]");
    case TimelineEvent::Location:
        return QStringLiteral("[location]");
    case TimelineEvent::Poll:
        return event.pollQuestion;
    default:
        return {};
    }
}

SourceSet extractRows(const QList<TimelineEvent> &events, int fromRow, int toRow,
                      ScopeKind kind, const QString &roomId,
                      const QString &threadRootId, const ExtractOptions &opts,
                      const TextFor &textFor)
{
    SourceSet set = baseSet(kind, roomId, threadRootId);
    if (events.isEmpty())
        return set;

    int from = std::max(fromRow, 0);
    int to = std::min(toRow, static_cast<int>(events.size()) - 1);
    if (from > to)
        return set;

    const int scan = std::max(opts.maxScan, 0);
    const int span = to - from + 1;
    if (span > scan) {
        const int skipped = span - scan;
        from += skipped;
        set.coverage.droppedForCap += skipped;
    }
    if (from > to)
        return set;

    set.coverage.olderHistoryMissing =
        !opts.atTimelineStart && startsAtOldestRealRow(events, from);

    for (int row = from; row <= to; ++row)
        classifyRow(set, events.at(row), opts, textFor);

    finish(set, events, opts);
    return set;
}

SourceSet extractIds(const QList<TimelineEvent> &events,
                     const QStringList &eventIds, ScopeKind kind,
                     const QString &roomId, const QString &threadRootId,
                     const ExtractOptions &opts, const TextFor &textFor)
{
    SourceSet set = baseSet(kind, roomId, threadRootId);
    if (events.isEmpty() || eventIds.isEmpty())
        return set;

    QSet<QString> wanted;
    wanted.reserve(eventIds.size());
    for (const QString &id : eventIds)
        wanted.insert(id);

    QList<int> rows;
    rows.reserve(qMin(eventIds.size(), events.size()));
    for (int row = 0; row < events.size(); ++row) {
        if (wanted.contains(events.at(row).eventId))
            rows.append(row);
    }
    if (rows.isEmpty())
        return set;

    const int scan = std::max(opts.maxScan, 0);
    if (rows.size() > scan) {
        const int skipped = rows.size() - scan;
        rows.erase(rows.begin(), rows.begin() + skipped);
        set.coverage.droppedForCap += skipped;
    }
    if (rows.isEmpty())
        return set;

    set.coverage.olderHistoryMissing =
        !opts.atTimelineStart && startsAtOldestRealRow(events, rows.first());

    for (const int row : rows)
        classifyRow(set, events.at(row), opts, textFor);

    finish(set, events, opts);
    return set;
}

SourceSet selectionSource(const QList<TimelineEvent> &events,
                          const QStringList &eventIds, const QString &roomId,
                          const QString &threadRootId,
                          const ExtractOptions &opts, const TextFor &textFor)
{
    return extractIds(events, eventIds, ScopeKind::Selection, roomId,
                      threadRootId, opts, textFor);
}

SourceSet fromHereSource(const QList<TimelineEvent> &events,
                         const QString &eventId, const QString &roomId,
                         const QString &threadRootId,
                         const ExtractOptions &opts, const TextFor &textFor)
{
    int row = -1;
    for (int i = 0; i < events.size(); ++i) {
        if (events.at(i).eventId == eventId) {
            row = i;
            break;
        }
    }
    if (row < 0)
        return baseSet(ScopeKind::FromHere, roomId, threadRootId);
    return extractRows(events, row, static_cast<int>(events.size()) - 1,
                       ScopeKind::FromHere, roomId, threadRootId, opts, textFor);
}

SourceSet unreadSource(const QList<TimelineEvent> &events, int readMarkerRow,
                       bool roomHasUnread, const QString &roomId,
                       const ExtractOptions &opts, const TextFor &textFor)
{
    if (readMarkerRow >= 0) {
        return extractRows(events, readMarkerRow + 1,
                           static_cast<int>(events.size()) - 1,
                           ScopeKind::Unread, roomId, {}, opts, textFor);
    }
    if (!roomHasUnread)
        return baseSet(ScopeKind::Unread, roomId, {});

    SourceSet set =
        extractRows(events, 0, static_cast<int>(events.size()) - 1,
                    ScopeKind::Unread, roomId, {}, opts, textFor);
    set.coverage.unreadStartNotLoaded = true;
    return set;
}

SourceSet threadSource(const QList<TimelineEvent> &events, const QString &roomId,
                       const QString &rootEventId, const ExtractOptions &opts,
                       const TextFor &textFor)
{
    QStringList ids;
    for (const TimelineEvent &event : events) {
        if (event.eventId == rootEventId
            || event.threadRootId == rootEventId)
            ids.append(event.eventId);
    }
    return extractIds(events, ids, ScopeKind::Thread, roomId, rootEventId, opts,
                      textFor);
}

QString coverageText(const Coverage &coverage, int hiddenUncited)
{
    QStringList sentences;

    if (coverage.included > 0) {
        if (coverage.first.isValid() && coverage.last.isValid()) {
            sentences << countText(
                             QT_TRANSLATE_N_NOOP(
                                 "Summaries", "Covers %n message(s) from %1 to %2."),
                             "Covers %n message from %1 to %2.",
                             "Covers %n messages from %1 to %2.",
                             coverage.included)
                             .arg(coverage.first.toLocalTime().time().toString(
                                      QStringLiteral("HH:mm")),
                                  coverage.last.toLocalTime().time().toString(
                                      QStringLiteral("HH:mm")));
        } else {
            sentences << countText(
                QT_TRANSLATE_N_NOOP("Summaries", "Covers %n message(s)."),
                "Covers %n message.", "Covers %n messages.", coverage.included);
        }
    }

    QStringList leftOut;
    if (coverage.undecryptable > 0)
        leftOut << t(QT_TRANSLATE_NOOP("Summaries", "%1 not decrypted"))
                       .arg(coverage.undecryptable);
    if (coverage.redacted > 0)
        leftOut << t(QT_TRANSLATE_NOOP("Summaries", "%1 removed"))
                       .arg(coverage.redacted);
    if (coverage.notSent > 0)
        leftOut << t(QT_TRANSLATE_NOOP("Summaries", "%1 not sent yet"))
                       .arg(coverage.notSent);
    if (coverage.other > 0)
        leftOut << countText(
            QT_TRANSLATE_N_NOOP("Summaries", "%n other event(s)"),
            "%n other event", "%n other events", coverage.other);
    if (!leftOut.isEmpty())
        sentences << t(QT_TRANSLATE_NOOP("Summaries", "Left out: %1."))
                         .arg(leftOut.join(QStringLiteral(", ")));

    if (coverage.droppedForCap > 0) {
        sentences << countText(
            QT_TRANSLATE_N_NOOP(
                "Summaries",
                "%n older message(s) were left out to stay within the limit."),
            "%n older message was left out to stay within the limit.",
            "%n older messages were left out to stay within the limit.",
            coverage.droppedForCap);
    }

    if (coverage.olderHistoryMissing)
        sentences << t(QT_TRANSLATE_NOOP(
            "Summaries", "Older messages are not loaded and are not included."));
    if (coverage.unreadStartNotLoaded)
        sentences << t(QT_TRANSLATE_NOOP(
            "Summaries",
            "The first unread message is not loaded; this starts at the "
            "oldest loaded message."));
    if (coverage.threadRepliesExcluded)
        sentences << t(QT_TRANSLATE_NOOP(
            "Summaries", "Thread replies are not included."));

    if (hiddenUncited > 0) {
        sentences << countText(
            QT_TRANSLATE_N_NOOP(
                "Summaries",
                "%n statement(s) without a source were hidden."),
            "%n statement without a source was hidden.",
            "%n statements without a source were hidden.", hiddenUncited);
    }

    return sentences.join(QLatin1Char(' '));
}

QString scopeLabel(ScopeKind kind)
{
    switch (kind) {
    case ScopeKind::Selection:
        return t(QT_TRANSLATE_NOOP("Summaries", "Selected messages"));
    case ScopeKind::FromHere:
        return t(QT_TRANSLATE_NOOP("Summaries", "From a message"));
    case ScopeKind::Unread:
        return t(QT_TRANSLATE_NOOP("Summaries", "Unread messages"));
    case ScopeKind::Thread:
        return t(QT_TRANSLATE_NOOP("Summaries", "Thread"));
    }
    return {};
}

} // namespace summaries
