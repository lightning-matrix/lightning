#include "threads/ForumView.h"

#include "models/TextFold.h"

#include <QDateTime>
#include <QHash>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>

namespace forum {
namespace {

constexpr int kMaxTitle = 120;
constexpr int kMaxTags = 5;
constexpr int kMaxAllTags = 20;

bool decorated(const QVariantMap &entry)
{
    return entry.contains(QStringLiteral("title"))
           && entry.contains(QStringLiteral("tags"));
}

QString localpart(const QString &userId)
{
    return userId.startsWith(QLatin1Char('@'))
        ? userId.mid(1).section(QLatin1Char(':'), 0, 0) : userId;
}

QString searchText(const QVariantMap &entry)
{
    const auto text = [&entry](const char *key) {
        return entry.value(QLatin1String(key)).toString();
    };
    return textfold::foldForSearch(
        QStringList{ text("rootPreview"), text("latestPreview"),
                     text("rootSenderName"), text("latestSenderName"),
                     localpart(text("rootSender")), localpart(text("latestSender")) }
            .join(QLatin1Char('\n')));
}

QVariantMap decorate(QVariantMap entry)
{
    const QString text = entry.value(QStringLiteral("rootPreview")).toString();
    QStringList lines = text.split(QLatin1Char('\n'));
    while (!lines.isEmpty() && lines.first().trimmed().isEmpty())
        lines.removeFirst();
    QString title = lines.isEmpty() ? QString() : lines.takeFirst().trimmed();
    if (title.size() > kMaxTitle)
        title = title.left(kMaxTitle - 1) + QChar(0x2026);
    entry.insert(QStringLiteral("title"), title);
    entry.insert(QStringLiteral("preview"), lines.join(QLatin1Char(' ')).simplified());
    entry.insert(QStringLiteral("tags"), tagsIn(text));
    entry.insert(QStringLiteral("unanswered"),
                 entry.value(QStringLiteral("replyCount")).toInt() == 0);
    entry.insert(QStringLiteral("searchText"), searchText(entry));
    return entry;
}

qint64 ms(const QVariantMap &entry, const char *key)
{
    return entry.value(QLatin1String(key)).toDateTime().toMSecsSinceEpoch();
}

} // namespace

QVariantMap decorateEntry(QVariantMap entry)
{
    return decorate(entry);
}

QStringList tagsIn(const QString &text)
{
    // Not inside a word or URL fragment, and not a room alias (#room:server).
    static const QRegularExpression re(
        QStringLiteral("(?<![\\w/#&])#([\\p{L}\\p{N}_-]{1,32})(?![\\p{L}\\p{N}_:-])"),
        QRegularExpression::UseUnicodePropertiesOption);
    QStringList out;
    auto it = re.globalMatch(text);
    while (it.hasNext() && out.size() < kMaxTags) {
        const QString tag = it.next().captured(1).toLower();
        if (!out.contains(tag))
            out.append(tag);
    }
    return out;
}

QVariantList arrange(const QVariantList &threads, const QString &sort,
                     const QString &filter, const QString &tag)
{
    QList<QVariantMap> rows;
    rows.reserve(threads.size());
    for (const QVariant &value : threads) {
        const QVariantMap raw = value.toMap();
        const QVariantMap entry = decorated(raw) ? raw : decorate(raw);
        if (filter == QLatin1String("unread")
            && !entry.value(QStringLiteral("unread")).toBool())
            continue;
        if (filter == QLatin1String("unanswered")
            && !entry.value(QStringLiteral("unanswered")).toBool())
            continue;
        if (!tag.isEmpty()
            && !entry.value(QStringLiteral("tags")).toStringList().contains(tag))
            continue;
        rows.append(entry);
    }
    if (sort == QLatin1String("newest")) {
        std::stable_sort(rows.begin(), rows.end(), [](const QVariantMap &a, const QVariantMap &b) {
            return ms(a, "rootTimestamp") > ms(b, "rootTimestamp");
        });
    } else if (sort == QLatin1String("replies")) {
        std::stable_sort(rows.begin(), rows.end(), [](const QVariantMap &a, const QVariantMap &b) {
            return a.value(QStringLiteral("replyCount")).toInt()
                > b.value(QStringLiteral("replyCount")).toInt();
        });
    }
    QVariantList out;
    out.reserve(rows.size());
    for (const QVariantMap &row : std::as_const(rows))
        out.append(row);
    return out;
}

QVariantList search(const QVariantList &threads, const QString &text,
                    const PersonalNameLookup &personalNames, const ThreadPeople &people)
{
    const QString typed = text.trimmed();
    if (typed.isEmpty())
        return threads;
    const QStringList words = textfold::searchTokens(typed);
    // A server name is in every id, so whole ids count only when one is typed.
    const bool ids = typed.startsWith(QLatin1Char('@'));

    QVariantList out;
    for (const QVariant &value : threads) {
        const QVariantMap entry = value.toMap();
        if (words.isEmpty()) {
            // Only symbols were typed, which the fold removes.
            if (entry.value(QStringLiteral("rootPreview")).toString()
                    .contains(typed, Qt::CaseInsensitive)
                || entry.value(QStringLiteral("latestPreview")).toString()
                       .contains(typed, Qt::CaseInsensitive))
                out.append(value);
            continue;
        }
        const QVariant ready = entry.value(QStringLiteral("searchText"));
        QString hay = ready.isValid() ? ready.toString() : searchText(entry);

        QStringList names;
        const auto addPerson = [&](const QString &userId, const QString &publicName) {
            if (userId.isEmpty())
                return;
            names << publicName << localpart(userId)
                  << personalNameOr(personalNames, userId, QString());
            if (ids)
                names << userId;
        };
        addPerson(entry.value(QStringLiteral("rootSender")).toString(), QString());
        addPerson(entry.value(QStringLiteral("latestSender")).toString(), QString());
        if (people) {
            const QVariantList others =
                people(entry.value(QStringLiteral("rootEventId")).toString());
            for (const QVariant &other : others) {
                const QVariantMap person = other.toMap();
                addPerson(person.value(QStringLiteral("userId")).toString(),
                          person.value(QStringLiteral("displayName")).toString());
            }
        }
        hay += QLatin1Char(' ') + textfold::foldForSearch(names.join(QLatin1Char('\n')));
        if (std::all_of(words.cbegin(), words.cend(),
                        [&hay](const QString &word) { return hay.contains(word); }))
            out.append(value);
    }
    return out;
}

QStringList allTags(const QVariantList &threads)
{
    QHash<QString, int> counts;
    QStringList order;
    for (const QVariant &value : threads) {
        const QVariantMap map = value.toMap();
        const QStringList tags = decorated(map)
            ? map.value(QStringLiteral("tags")).toStringList()
            : tagsIn(map.value(QStringLiteral("rootPreview")).toString());
        for (const QString &tag : tags) {
            if (!counts.contains(tag))
                order.append(tag);
            ++counts[tag];
        }
    }
    std::stable_sort(order.begin(), order.end(), [&](const QString &a, const QString &b) {
        return counts.value(a) > counts.value(b);
    });
    return order.mid(0, kMaxAllTags);
}

} // namespace forum
