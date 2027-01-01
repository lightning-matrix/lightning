#include "models/LinkPreview.h"

#include <QRegularExpression>
#include <QUrl>

namespace matrix::link_preview {

namespace {

QString withoutCodeSpans(const QString &body)
{
    QString out = body;
    static const QRegularExpression fenced(
        QStringLiteral("```.*?(```|$)"),
        QRegularExpression::DotMatchesEverythingOption);
    out.replace(fenced, QStringLiteral(" "));
    static const QRegularExpression inlineCode(QStringLiteral("`[^`\\n]*`"));
    out.replace(inlineCode, QStringLiteral(" "));
    return out;
}

QString trimTrailingPunctuation(QString url)
{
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
            const QChar open = last == QLatin1Char(')')   ? QLatin1Char('(')
                : last == QLatin1Char(']')                ? QLatin1Char('[')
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

bool validMxcParts(const QString &server, const QString &mediaId)
{
    static const QRegularExpression serverRe(QStringLiteral("^[A-Za-z0-9.:\\[\\]-]+$"));
    static const QRegularExpression mediaRe(QStringLiteral("^[A-Za-z0-9_-]+$"));
    return serverRe.match(server).hasMatch() && mediaRe.match(mediaId).hasMatch();
}

struct Candidate {
    QString url;
    int pos = -1;
};

Candidate firstHttpsCandidate(const QString &text)
{
    static const QRegularExpression urlRe(
        QStringLiteral("\\bhttps://[^\\s<>]+"),
        QRegularExpression::CaseInsensitiveOption);

    auto it = urlRe.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        // "blob:https://…" (and any other wrapped-scheme form) must not
        // expose its inner URL: reject matches directly preceded by ':'.
        const int start = match.capturedStart(0);
        if (start > 0 && text.at(start - 1) == QLatin1Char(':'))
            continue;
        const QString candidate = trimTrailingPunctuation(match.captured(0));
        const QUrl url(candidate, QUrl::StrictMode);
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (!url.userInfo().isEmpty())
            continue;
        if (url.host().compare(QLatin1String("matrix.to"),
                               Qt::CaseInsensitive) == 0)
            continue;
        return { candidate, start };
    }
    return {};
}

Candidate firstMxcCandidate(const QString &text)
{
    static const QRegularExpression anyRe(
        QStringLiteral("\\b(?:https?://|mxc://)[^\\s<>]+"),
        QRegularExpression::CaseInsensitiveOption);
    auto it = anyRe.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const int start = match.capturedStart(0);
        if (start > 0 && text.at(start - 1) == QLatin1Char(':'))
            continue;
        const QString canonical = mxcFromMediaDownloadUrl(
            trimTrailingPunctuation(match.captured(0)));
        if (!canonical.isEmpty())
            return { canonical, start };
    }
    return {};
}

} // namespace

bool isValidMxcUrl(const QString &url)
{
    static const QRegularExpression mxcRe(
        QStringLiteral("^mxc://[A-Za-z0-9.:\\[\\]-]+/[A-Za-z0-9_-]+$"),
        QRegularExpression::CaseInsensitiveOption);
    return mxcRe.match(url).hasMatch();
}

QString mxcFromMediaDownloadUrl(const QString &rawUrl)
{
    const QString url = trimTrailingPunctuation(rawUrl.trimmed());
    if (url.isEmpty())
        return {};
    if (isValidMxcUrl(url))
        return QStringLiteral("mxc://") + url.mid(6);
    const QUrl parsed(url, QUrl::StrictMode);
    if (!parsed.isValid() || parsed.host().isEmpty()
        || !parsed.userInfo().isEmpty())
        return {};
    const QString scheme = parsed.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https"))
        return {};
    const QStringList parts = parsed.path(QUrl::FullyDecoded)
                                  .split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const auto isAction = [](const QString &part) {
        const QString lowered = part.toLower();
        return lowered == QLatin1String("download")
            || lowered == QLatin1String("thumbnail");
    };
    for (int i = 0; i + 1 < parts.size(); ++i) {
        if (parts.at(i).compare(QLatin1String("media"), Qt::CaseInsensitive) != 0)
            continue;
        // /media/<version>/download/… and /client/<version>/media/download/…
        const int action = isAction(parts.at(i + 1))
            ? i + 1
            : (i + 2 < parts.size() && isAction(parts.at(i + 2)) ? i + 2 : -1);
        if (action < 0)
            continue;
        if (action + 2 >= parts.size())
            return {};
        const QString &server = parts.at(action + 1);
        const QString &mediaId = parts.at(action + 2);
        if (validMxcParts(server, mediaId))
            return QStringLiteral("mxc://") + server + QLatin1Char('/') + mediaId;
        return {};
    }
    return {};
}

QString firstMxcMediaUrl(const QString &body)
{
    if (body.isEmpty())
        return {};
    return firstMxcCandidate(withoutCodeSpans(body)).url;
}

QString firstPreviewableUrl(const QString &body)
{
    if (body.isEmpty())
        return {};
    return firstHttpsCandidate(withoutCodeSpans(body)).url;
}

QString firstPreviewCandidateUrl(const QString &body)
{
    if (body.isEmpty())
        return {};
    const QString text = withoutCodeSpans(body);
    const Candidate https = firstHttpsCandidate(text);
    const Candidate mxc = firstMxcCandidate(text);
    if (mxc.pos >= 0 && (https.pos < 0 || mxc.pos <= https.pos))
        return mxc.url;
    return https.url;
}

QString sanitizedHost(const QString &url)
{
    return QUrl(url).host();
}

bool isSafeExternalUrl(const QUrl &url)
{
    const QString scheme = url.scheme().toLower();
    return url.isValid() && !url.host().isEmpty()
        && (scheme == QLatin1String("http") || scheme == QLatin1String("https"))
        && url.userInfo().isEmpty();
}

static QString linkifiedHtml(const QString &body, bool bareWww,
                             const QString &linkStyle = {})
{
    static const QRegularExpression webUrl(
        QStringLiteral("\\bhttps?://[^\\s<>]+|\\bmxc://[^\\s<>]+"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression webOrWww(
        QStringLiteral("\\bhttps?://[^\\s<>]+|(?<![\\w.@/:-])www\\.[^\\s<>]+"),
        QRegularExpression::CaseInsensitiveOption);
    QString out;
    qsizetype cursor = 0;
    auto matches = (bareWww ? webOrWww : webUrl).globalMatch(body);
    while (matches.hasNext()) {
        const auto match = matches.next();
        out += body.mid(cursor, match.capturedStart() - cursor).toHtmlEscaped();
        const QString raw = match.captured();
        const QString candidate = trimTrailingPunctuation(raw);
        const bool isMxc = candidate.startsWith(QLatin1String("mxc://"),
                                                Qt::CaseInsensitive);
        const bool bare = !isMxc
            && !candidate.startsWith(QLatin1String("http"),
                                     Qt::CaseInsensitive);
        const QString target =
            bare ? QStringLiteral("https://") + candidate : candidate;
        const QUrl url(target, QUrl::StrictMode);
        const int start = match.capturedStart(0);
        const bool wrapped = start > 0
            && body.at(start - 1) == QLatin1Char(':');
        const bool linkable = !wrapped
            && (isMxc ? isValidMxcUrl(candidate)
                      : isSafeExternalUrl(url)
                            && (!bare || url.host().count(QLatin1Char('.')) >= 2));
        if (linkable) {
            out += QStringLiteral("<a href=\"") + target.toHtmlEscaped()
                + QStringLiteral("\"") + linkStyle + QStringLiteral(">")
                + candidate.toHtmlEscaped()
                + QStringLiteral("</a>");
            out += raw.mid(candidate.size()).toHtmlEscaped();
        } else {
            out += raw.toHtmlEscaped();
        }
        cursor = match.capturedEnd();
    }
    out += body.mid(cursor).toHtmlEscaped();
    return out.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
}

QString linkifiedMessageHtml(const QString &body, const QString &linkColor)
{
    static const QRegularExpression hexColor(
        QStringLiteral("\\A#[0-9a-fA-F]{6}\\z"));
    const QString style = hexColor.match(linkColor).hasMatch()
        ? QStringLiteral(" style=\"color:") + linkColor.toLower() + QLatin1Char('"')
        : QString();
    return linkifiedHtml(body, false, style);
}

QString linkifiedTopicHtml(const QString &topic)
{
    return linkifiedHtml(topic, true);
}

GifClass classifyGif(const QString &validatedMime, qint64 sizeBytes,
                     int width, int height, const GifLimits &limits)
{
    const QString mime =
        validatedMime.section(QLatin1Char(';'), 0, 0).trimmed().toLower();
    if (mime != QLatin1String("image/gif"))
        return GifClass::NotGif;
    if (sizeBytes > limits.maxBytes)
        return GifClass::Oversized;
    if (width > limits.maxWidth || height > limits.maxHeight)
        return GifClass::Oversized;
    return GifClass::Gif;
}

}
