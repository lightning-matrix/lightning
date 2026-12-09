#pragma once

#include "matrix/TimelineEvent.h"

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace summaries {

enum class ScopeKind { Selection, FromHere, Unread, Thread };

struct SourceItem {
    QString ref;
    QString eventId;
    QString speaker;
    QDateTime ts;
    QString text;
    QByteArray contentHash;
};

struct Coverage {
    int scanned = 0;
    int included = 0;
    int undecryptable = 0;
    int redacted = 0;
    int notSent = 0;
    int other = 0;
    int droppedForCap = 0;
    bool olderHistoryMissing = false;
    bool unreadStartNotLoaded = false;
    bool threadRepliesExcluded = false;
    QDateTime first;
    QDateTime last;
};

struct SourceSet {
    QString roomId;
    QString threadRootId;
    ScopeKind kind = ScopeKind::Selection;
    QList<SourceItem> items;
    Coverage coverage;
};

struct ExtractOptions {
    int maxScan = 2000;
    int maxItems = 200;
    int maxCharsPerItem = 1500;
    int maxTotalChars = 12000;
    bool atTimelineStart = true;
};

using TextFor = std::function<QString(const TimelineEvent &)>;

SourceSet extractRows(const QList<TimelineEvent> &events, int fromRow, int toRow,
                      ScopeKind kind, const QString &roomId,
                      const QString &threadRootId, const ExtractOptions &opts,
                      const TextFor &textFor);

SourceSet extractIds(const QList<TimelineEvent> &events,
                     const QStringList &eventIds, ScopeKind kind,
                     const QString &roomId, const QString &threadRootId,
                     const ExtractOptions &opts, const TextFor &textFor);

SourceSet selectionSource(const QList<TimelineEvent> &events,
                          const QStringList &eventIds, const QString &roomId,
                          const QString &threadRootId,
                          const ExtractOptions &opts, const TextFor &textFor);

SourceSet fromHereSource(const QList<TimelineEvent> &events,
                         const QString &eventId, const QString &roomId,
                         const QString &threadRootId,
                         const ExtractOptions &opts, const TextFor &textFor);

SourceSet unreadSource(const QList<TimelineEvent> &events, int readMarkerRow,
                       bool roomHasUnread, const QString &roomId,
                       const ExtractOptions &opts, const TextFor &textFor);

SourceSet threadSource(const QList<TimelineEvent> &events, const QString &roomId,
                       const QString &rootEventId, const ExtractOptions &opts,
                       const TextFor &textFor);

QString placeholderFor(const TimelineEvent &event);

QString coverageText(const Coverage &coverage, int hiddenUncited = 0);

QString scopeLabel(ScopeKind kind);

} // namespace summaries
