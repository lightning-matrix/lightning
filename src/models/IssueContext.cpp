#include "models/IssueContext.h"

#include <QRegularExpression>
#include <QStringList>

namespace matrix::issue_context {

namespace {

bool allDigits(const QString &text)
{
    if (text.isEmpty() || text.size() > 9)
        return false;
    for (const QChar c : text)
        if (c < QLatin1Char('0') || c > QLatin1Char('9'))
            return false;
    return text.toInt() > 0;
}

QString trimTrailing(const QString &raw)
{
    QString url = raw;
    const QString plain = QStringLiteral(".,;:!?'\"");
    for (;;) {
        if (url.isEmpty())
            break;
        const QChar last = url.back();
        if (plain.contains(last)) {
            url.chop(1);
            continue;
        }
        if (last == QLatin1Char(')') || last == QLatin1Char(']')
            || last == QLatin1Char('}')) {
            const QChar open = last == QLatin1Char(')') ? QLatin1Char('(')
                : last == QLatin1Char(']') ? QLatin1Char('[')
                                           : QLatin1Char('{');
            if (url.count(open) < url.count(last)) {
                url.chop(1);
                continue;
            }
        }
        break;
    }
    return url;
}

QStringList pathSegments(const QUrl &url)
{
    QStringList segments;
    for (const QString &part : url.path(QUrl::FullyDecoded).split(QLatin1Char('/'),
                                                                  Qt::SkipEmptyParts)) {
        if (part == QLatin1String(".") || part == QLatin1String("..")
            || part.contains(QChar(0x1f)))
            return {};
        segments.append(part);
    }
    return segments;
}

Card cardFor(const QUrl &input, const QString &provider,
             const QStringList &segments, int kindIndex, const QStringList &kinds)
{
    if (kindIndex < 2 || kindIndex + 2 != segments.size()
        || !kinds.contains(segments.at(kindIndex))
        || !allDigits(segments.at(kindIndex + 1)))
        return {};
    Card card;
    QUrl clean = input;
    clean.setQuery(QString());
    clean.setFragment(QString());
    card.url = clean.adjusted(QUrl::NormalizePathSegments).toString(QUrl::FullyEncoded);
    card.host = input.host().toLower();
    card.provider = provider;
    card.kind = segments.at(kindIndex) == QLatin1String("issues")
        ? QStringLiteral("issue") : QStringLiteral("pull");
    card.owner = segments.mid(0, kindIndex - 1).join(QLatin1Char('/'));
    if (card.owner.isEmpty())
        card.owner = segments.at(0);
    card.repo = segments.at(kindIndex - 1);
    card.number = segments.at(kindIndex + 1).toInt();
    return card;
}

} // namespace

Card classify(const QUrl &url)
{
    if (!url.isValid() || url.scheme().compare(QLatin1String("https"),
                                              Qt::CaseInsensitive) != 0
        || url.host().isEmpty() || !url.userInfo().isEmpty() || url.port() != -1)
        return {};
    const QString host = url.host().toLower();
    QStringList segments = pathSegments(url);
    if (segments.isEmpty())
        return {};

    if (host == QLatin1String("github.com")) {
        // /owner/repo/issues/N or /owner/repo/pull/N
        if (segments.size() != 4)
            return {};
        return cardFor(url, QStringLiteral("GitHub"), segments, 2,
                       {QStringLiteral("issues"), QStringLiteral("pull")});
    }
    if (host == QLatin1String("gitlab.com")) {
        // /group/sub/repo/-/issues/N or /-/merge_requests/N
        const int dash = int(segments.indexOf(QStringLiteral("-")));
        if (dash < 2 || dash + 3 != segments.size())
            return {};
        QStringList trimmed = segments;
        trimmed.removeAt(dash);
        return cardFor(url, QStringLiteral("GitLab"), trimmed, dash,
                       {QStringLiteral("issues"), QStringLiteral("merge_requests")});
    }
    if (host == QLatin1String("codeberg.org")) {
        if (segments.size() != 4)
            return {};
        return cardFor(url, QStringLiteral("Codeberg"), segments, 2,
                       {QStringLiteral("issues"), QStringLiteral("pulls")});
    }
    return {};
}

Card firstInBody(const QString &body)
{
    if (body.isEmpty())
        return {};
    static const QRegularExpression urlRe(
        QStringLiteral("\\bhttps://[^\\s<>]+"),
        QRegularExpression::CaseInsensitiveOption);
    auto it = urlRe.globalMatch(body);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const int start = match.capturedStart(0);
        if (start > 0 && body.at(start - 1) == QLatin1Char(':'))
            continue;
        Card card = classify(QUrl(trimTrailing(match.captured(0)), QUrl::StrictMode));
        if (card.valid())
            return card;
    }
    return {};
}

} // namespace matrix::issue_context
