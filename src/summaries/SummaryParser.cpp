#include "summaries/SummaryParser.h"

#include <QSet>

namespace summaries {
namespace {

bool isAsciiDigit(QChar ch)
{
    return ch >= QLatin1Char('0') && ch <= QLatin1Char('9');
}

bool isAsciiLetter(QChar ch)
{
    return (ch >= QLatin1Char('a') && ch <= QLatin1Char('z'))
        || (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z'));
}

qsizetype tagEnd(const QString &text, qsizetype pos, const QString &name)
{
    if (pos < 0 || pos >= text.size())
        return -1;
    if (text.indexOf(name, pos, Qt::CaseInsensitive) != pos)
        return -1;
    const qsizetype close = text.indexOf(QLatin1Char('>'), pos + name.size());
    return close < 0 ? -1 : close + 1;
}

QString stripLeadingThink(const QString &raw)
{
    const QString open = QStringLiteral("<think");
    const QString close = QStringLiteral("</think");
    qsizetype pos = 0;
    while (pos < raw.size()) {
        qsizetype start = pos;
        while (start < raw.size() && raw.at(start).isSpace())
            ++start;
        if (start >= raw.size())
            return {};
        if (raw.indexOf(open, start, Qt::CaseInsensitive) == start) {
            const qsizetype openEnd = tagEnd(raw, start, open);
            if (openEnd < 0)
                return {};
            const qsizetype closeStart =
                raw.indexOf(close, openEnd, Qt::CaseInsensitive);
            if (closeStart < 0)
                return {};
            const qsizetype closeEnd = tagEnd(raw, closeStart, close);
            if (closeEnd < 0)
                return {};
            pos = closeEnd;
            continue;
        }
        if (raw.indexOf(close, start, Qt::CaseInsensitive) == start) {
            const qsizetype strayEnd = tagEnd(raw, start, close);
            pos = strayEnd < 0 ? raw.size() : strayEnd;
            continue;
        }
        return raw.mid(start);
    }
    return {};
}

bool takeBullet(const QString &line, QString *rest)
{
    qsizetype i = 0;
    while (i < line.size() && line.at(i).isSpace())
        ++i;
    if (i >= line.size())
        return false;
    const QChar marker = line.at(i);
    if (marker == QLatin1Char('-') || marker == QLatin1Char('*')
        || marker == QChar(0x2022)) {
        ++i;
    } else if (isAsciiDigit(marker)) {
        qsizetype digits = i;
        while (digits < line.size() && isAsciiDigit(line.at(digits)))
            ++digits;
        if (digits >= line.size() || line.at(digits) != QLatin1Char('.'))
            return false;
        if (digits + 1 < line.size() && !line.at(digits + 1).isSpace())
            return false;
        i = digits + 1;
    } else {
        return false;
    }
    while (i < line.size() && line.at(i).isSpace())
        ++i;
    *rest = line.mid(i);
    return true;
}

// The references of one bracket: "m2", "2", "m2, m5" or "m2 m5". Empty when it
// holds anything else, which is then ordinary text.
QStringList refsInBracket(const QString &inside)
{
    QStringList refs;
    for (qsizetype i = 0; i < inside.size();) {
        if (inside.at(i).isSpace() || inside.at(i) == QLatin1Char(',')) {
            ++i;
            continue;
        }
        if (inside.at(i) == QLatin1Char('m'))
            ++i;
        const qsizetype first = i;
        while (i < inside.size() && isAsciiDigit(inside.at(i)))
            ++i;
        if (i == first
            || (i < inside.size() && !inside.at(i).isSpace()
                && inside.at(i) != QLatin1Char(',')))
            return {};
        refs.append(QLatin1Char('m') + inside.mid(first, i - first));
    }
    return refs;
}

void takeRefs(const QString &input,
              const QHash<QString, QString> &refToEventId,
              QStringList *eventIds, QSet<QString> *seenRefs, QString *rest)
{
    rest->reserve(input.size());
    for (qsizetype i = 0; i < input.size();) {
        if (input.at(i) == QLatin1Char('[')) {
            const qsizetype length = QStringView(input).mid(i, 64).indexOf(QLatin1Char(']'));
            const qsizetype close = length < 0 ? -1 : i + length;
            const QStringList refs = close < 0
                ? QStringList{} : refsInBracket(input.mid(i + 1, close - i - 1));
            if (!refs.isEmpty()) {
                for (const QString &ref : refs) {
                    if (seenRefs->contains(ref))
                        continue;
                    const auto it = refToEventId.constFind(ref);
                    if (it == refToEventId.constEnd())
                        continue;
                    seenRefs->insert(ref);
                    if (!it.value().isEmpty() && !eventIds->contains(it.value()))
                        eventIds->append(it.value());
                }
                i = close + 1;
                continue;
            }
        }
        *rest += input.at(i);
        ++i;
    }
}

QString removeMarkup(const QString &text)
{
    QString noTags;
    noTags.reserve(text.size());
    for (qsizetype i = 0; i < text.size();) {
        if (text.at(i) == QLatin1Char('<') && i + 1 < text.size()) {
            const QChar next = text.at(i + 1);
            if (next == QLatin1Char('/') || next == QLatin1Char('!')
                || isAsciiLetter(next)) {
                const qsizetype close =
                    text.indexOf(QLatin1Char('>'), i + 1);
                if (close >= 0) {
                    i = close + 1;
                    continue;
                }
            }
        }
        noTags += text.at(i);
        ++i;
    }

    QString out;
    out.reserve(noTags.size());
    bool pendingSpace = false;
    for (qsizetype i = 0; i < noTags.size(); ++i) {
        const QChar ch = noTags.at(i);
        if (ch == QLatin1Char('*') || ch == QLatin1Char('`'))
            continue;
        if (ch == QLatin1Char('_')) {
            const bool insideWord =
                i > 0 && i + 1 < noTags.size()
                && noTags.at(i - 1).isLetterOrNumber()
                && noTags.at(i + 1).isLetterOrNumber();
            if (!insideWord)
                continue;
        }
        const ushort u = ch.unicode();
        if (ch.isSpace() || u < 0x20 || u == 0x7f) {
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

QString capText(QString text)
{
    constexpr int kMaxClaimChars = 300;
    if (text.size() <= kMaxClaimChars)
        return text;
    qsizetype cut = kMaxClaimChars - 1;
    if (cut > 0 && text.at(cut - 1).isHighSurrogate())
        --cut;
    return text.left(cut) + QChar(0x2026);
}

} // namespace

ParsedSummary parse(const QString &raw,
                    const QHash<QString, QString> &refToEventId, int maxClaims)
{
    ParsedSummary result;
    const int claimLimit = qMax(maxClaims, 0);
    if (claimLimit == 0 || raw.isEmpty())
        return result;

    const QString body = stripLeadingThink(raw);
    qsizetype pos = 0;
    while (pos < body.size() && result.claims.size() < claimLimit) {
        qsizetype end = body.indexOf(QLatin1Char('\n'), pos);
        if (end < 0)
            end = body.size();
        const QString line = body.mid(pos, end - pos);
        pos = end + 1;

        QString afterBullet;
        if (!takeBullet(line, &afterBullet))
            continue;

        QStringList eventIds;
        QSet<QString> seenRefs;
        QString withoutRefs;
        takeRefs(afterBullet, refToEventId, &eventIds, &seenRefs,
                 &withoutRefs);

        QString claimText = removeMarkup(withoutRefs);
        // "Moved to Friday [m2]." leaves a space before the full stop.
        if (claimText.size() > 2 && claimText.back().isPunct()
            && claimText.at(claimText.size() - 2).isSpace())
            claimText.remove(claimText.size() - 2, 1);
        const QString text = capText(claimText);
        if (eventIds.isEmpty() || text.isEmpty()) {
            ++result.droppedUncited;
            continue;
        }
        // A small model can get stuck on one line.
        bool repeated = false;
        for (const Claim &claim : std::as_const(result.claims))
            repeated = repeated || claim.text.compare(text, Qt::CaseInsensitive) == 0;
        if (repeated)
            continue;
        result.claims.append(Claim{text, eventIds});
    }
    return result;
}

} // namespace summaries
