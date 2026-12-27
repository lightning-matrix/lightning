#pragma once

#include "profile/PersonalNameLookup.h"

#include <QString>
#include <QStringList>
#include <QVariantList>

// Forum presentation of a room's thread list: titles, #tags, sort and filter.
// Pure view logic over ThreadController's list; nothing is sent or stored.
namespace forum {

QStringList tagsIn(const QString &text);
// Adds "title", "preview", "tags", "unanswered" and "searchText" to one entry.
QVariantMap decorateEntry(QVariantMap entry);
// Decorates any entry not already decorated, then filters ("all", "unread",
// "unanswered", plus an optional tag) and sorts ("activity" keeps the list's
// own order, "newest", "replies").
QVariantList arrange(const QVariantList &threads, const QString &sort,
                     const QString &filter, const QString &tag);
// The threads in which every word of `text` occurs: in the first message, the
// last reply, or the public or personal name of somebody in the thread.
// `people` gives the other participants of a root as far as they are known.
// The order stays; an empty text keeps everything.
using ThreadPeople = std::function<QVariantList(const QString &rootEventId)>;
QVariantList search(const QVariantList &threads, const QString &text,
                    const PersonalNameLookup &personalNames = {},
                    const ThreadPeople &people = {});
// The tags used in `threads`, most used first.
QStringList allTags(const QVariantList &threads);

} // namespace forum
