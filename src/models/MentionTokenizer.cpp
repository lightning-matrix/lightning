#include "models/MentionTokenizer.h"

#include <QRegularExpression>
#include <QUrl>

#include <algorithm>

namespace mention {
namespace {

constexpr int kMaxQuery = 40;

bool isQueryChar(QChar c)
{
    if (c.isLetterOrNumber())
        return true;
    switch (c.unicode()) {
    case u'.':
    case u'_':
    case u'=':
    case u'/':
    case u'+':
    case u'-':
    case u' ':
    case u':':
        return true;
    default:
        return false;
    }
}

// A '@' only opens a mention at the start of the line, after whitespace, or
// after an opening paren / blockquote marker. Any other preceding character
// (crucially an alphanumeric, i.e. a user@host address) is rejected.
bool isBoundaryBefore(QChar c)
{
    return c.isSpace() || c == QLatin1Char('(') || c == QLatin1Char('>');
}

// Same boundaries the timeline renderer uses for an @room pill, so a token
// never notifies where no pill can be drawn.
bool isRoomBoundaryBefore(QChar c)
{
    return !(c.isLetterOrNumber() || c == QLatin1Char('@')
             || c == QLatin1Char('_') || c == QLatin1Char('-')
             || c == QLatin1Char('.') || c == QLatin1Char('/'));
}

// A word keeps "@room" inside it; '.' and ':' only do when a domain or port
// follows, so "@room." ends the mention but "@room.example" does not.
bool isRoomBoundaryAfter(const QString &text, int pos)
{
    if (pos >= text.length())
        return true;
    const QChar c = text.at(pos);
    if (c.isLetterOrNumber() || c == QLatin1Char('_') || c == QLatin1Char('-'))
        return false;
    if (c == QLatin1Char('.') || c == QLatin1Char(':'))
        return pos + 1 >= text.length()
            || !text.at(pos + 1).isLetterOrNumber();
    return true;
}

bool insideMarkdownLink(const QString &text, int pos)
{
    for (int open = text.indexOf(QLatin1Char('[')); open >= 0;
         open = text.indexOf(QLatin1Char('['), open + 1)) {
        if (open > 0 && text.at(open - 1) == QLatin1Char('\\'))
            continue;
        int close = open + 1;
        while (close < text.length()) {
            if (text.at(close) == QLatin1Char('\\')) {
                close += 2;
                continue;
            }
            if (text.at(close) == QLatin1Char(']'))
                break;
            ++close;
        }
        if (close >= text.length() || close + 1 >= text.length()
            || text.at(close + 1) != QLatin1Char('('))
            continue;
        const int end = text.indexOf(QLatin1Char(')'), close + 2);
        if (end < 0)
            continue;
        if (pos >= open && pos < end + 1)
            return true;
    }
    return false;
}

bool insideCode(const QString &text, int atPos)
{
    int lineStart = 0;
    if (atPos > 0) {
        const int nl = text.lastIndexOf(QLatin1Char('\n'), atPos - 1);
        lineStart = nl < 0 ? 0 : nl + 1;
    }

    const QString above = text.left(lineStart);
    int fenceCount = 0;
    const auto lines = above.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        if (line.trimmed().startsWith(QLatin1String("```")))
            ++fenceCount;
    }
    if (fenceCount % 2 == 1)
        return true;

    int ticks = 0;
    for (int i = lineStart; i < atPos && i < text.length(); ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('\\')) {
            ++i;
            continue;
        }
        if (c == QLatin1Char('`'))
            ++ticks;
    }
    return (ticks % 2) == 1;
}

QString escapeLinkLabel(const QString &label)
{
    QString out;
    out.reserve(label.size());
    for (const QChar c : label) {
        // A display name is not Markdown: an unescaped '[', '`' or '<' in it
        // breaks the link and leaves part of the name outside the mention.
        if (c.unicode() < 0x80 && (c.isPunct() || c.isSymbol())
            && c != QLatin1Char('@'))
            out += QLatin1Char('\\');
        out += c;
    }
    return out;
}

QString matrixToUrl(const QString &userId)
{
    const QByteArray encoded = QUrl::toPercentEncoding(userId);
    return QLatin1String("https://matrix.to/#/") + QString::fromLatin1(encoded);
}

}

Token activeToken(const QString &text, int cursorPos)
{
    Token tok;
    if (cursorPos < 0)
        cursorPos = 0;
    if (cursorPos > text.length())
        cursorPos = text.length();

    int at = -1;
    int spaces = 0;
    for (int i = cursorPos - 1; i >= 0; --i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('@')) {
            at = i;
            break;
        }
        if (c.isSpace() && ++spaces > 1)
            return tok;
        if (!isQueryChar(c))
            return tok;
        if (cursorPos - i > kMaxQuery)
            return tok;
    }
    if (at < 0)
        return tok;
    if (at > 0 && !isBoundaryBefore(text.at(at - 1)))
        return tok;

    const QString query = text.mid(at + 1, cursorPos - at - 1);
    if (query.length() > kMaxQuery)
        return tok;
    if (insideCode(text, at))
        return tok;

    tok.active = true;
    tok.start = at;
    tok.query = query;
    return tok;
}

InsertResult buildInsertion(const QString &text, int tokenStart, int cursorPos,
                            const QString &userId, const QString &displayName)
{
    InsertResult r;
    const int start = qBound(0, tokenStart, text.length());
    const int end = qBound(start, cursorPos, text.length());
    const QString label = QLatin1Char('@') + displayName;
    r.text = text.left(start) + label + QLatin1Char(' ') + text.mid(end);
    r.cursorPos = start + label.length() + 1;
    r.ref.userId = userId;
    r.ref.displayText = label;
    r.ref.start = start;
    r.ref.length = label.length();
    return r;
}

QList<MentionRef> shiftRefs(const QList<MentionRef> &refs, const QString &oldText,
                            const QString &newText)
{
    if (refs.isEmpty())
        return {};

    const int oldLen = oldText.length();
    const int newLen = newText.length();

    int p = 0;
    const int maxP = qMin(oldLen, newLen);
    while (p < maxP && oldText.at(p) == newText.at(p))
        ++p;

    int s = 0;
    const int maxS = qMin(oldLen - p, newLen - p);
    while (s < maxS && oldText.at(oldLen - 1 - s) == newText.at(newLen - 1 - s))
        ++s;

    const int oldChangeEnd = oldLen - s;
    const int delta = newLen - oldLen;

    QList<MentionRef> out;
    for (const MentionRef &ref : refs) {
        const int rs = ref.start;
        const int re = ref.start + ref.length;
        int newStart;
        if (re <= p)
            newStart = rs;
        else if (rs >= oldChangeEnd)
            newStart = rs + delta;
        else
            continue;
        if (newStart < 0 || newStart + ref.length > newLen)
            continue;
        if (newText.mid(newStart, ref.length) != ref.displayText)
            continue;
        MentionRef moved = ref;
        moved.start = newStart;
        out.append(moved);
    }
    return out;
}

namespace {

QList<MentionRef> typedRoomMentions(const QString &text,
                                    const QList<MentionRef> &refs)
{
    static const QString needle = QStringLiteral("@room");
    QList<MentionRef> out;
    int from = 0;
    while (true) {
        const int at = text.indexOf(needle, from);
        if (at < 0)
            break;
        from = at + int(needle.size());
        if (at > 0 && !isRoomBoundaryBefore(text.at(at - 1)))
            continue;
        const int end = at + int(needle.size());
        if (!isRoomBoundaryAfter(text, end))
            continue;
        if (insideCode(text, at) || insideMarkdownLink(text, at))
            continue;
        bool overlaps = false;
        for (const MentionRef &r : refs) {
            if (at < r.start + r.length && r.start < end) {
                overlaps = true;
                break;
            }
        }
        if (overlaps)
            continue;
        MentionRef ref;
        ref.userId = needle;
        ref.displayText = needle;
        ref.start = at;
        ref.length = int(needle.size());
        out.append(ref);
    }
    return out;
}

QList<MentionRef> typedUserIds(const QString &text,
                               const QList<MentionRef> &refs)
{
    static const QRegularExpression mxid(QStringLiteral(
        "@[a-z0-9._=/+-]{1,128}:[A-Za-z0-9](?:[A-Za-z0-9.-]{0,251}[A-Za-z0-9])?"
        "(?::[0-9]{1,5})?"));
    QList<MentionRef> out;
    auto it = mxid.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const int start = static_cast<int>(m.capturedStart());
        const int len = static_cast<int>(m.capturedLength());
        if (start > 0 && !isBoundaryBefore(text.at(start - 1)))
            continue;
        const int end = start + len;
        if (end < text.length() && text.at(end).isLetterOrNumber())
            continue;
        if (insideCode(text, start))
            continue;
        bool overlaps = false;
        for (const MentionRef &r : refs) {
            if (start < r.start + r.length && r.start < end)
                overlaps = true;
        }
        if (overlaps)
            continue;
        MentionRef ref;
        ref.userId = m.captured(0);
        ref.displayText = ref.userId;
        ref.start = start;
        ref.length = len;
        out.append(ref);
    }
    return out;
}

}

Expansion expand(const QString &text, const QList<MentionRef> &pickedRefs,
                 bool roomMentionAllowed)
{
    Expansion result;

    QList<MentionRef> refs = pickedRefs + typedUserIds(text, pickedRefs);
    if (roomMentionAllowed)
        refs += typedRoomMentions(text, refs);
    QList<MentionRef> valid;
    valid.reserve(refs.size());
    for (const MentionRef &ref : refs) {
        if (ref.userId.isEmpty() || ref.length <= 0 || ref.start < 0
            || ref.start + ref.length > text.length())
            continue;
        if (text.mid(ref.start, ref.length) != ref.displayText)
            continue;
        valid.append(ref);
    }
    std::sort(valid.begin(), valid.end(),
              [](const MentionRef &a, const MentionRef &b) {
                  return a.start < b.start;
              });

    for (const MentionRef &ref : valid) {
        if (!result.userIds.contains(ref.userId))
            result.userIds.append(ref.userId);
    }

    QString body = text;
    for (int i = valid.size() - 1; i >= 0; --i) {
        const MentionRef &ref = valid.at(i);
        // @room is not a link: matrix.to has no URL for "everyone here". It
        // stays the literal "@room" as Element sends it; the notification comes
        // from m.mentions.room, carried by the id in userIds.
        if (ref.userId == QLatin1String("@room"))
            continue;
        const QString link = QLatin1Char('[') + escapeLinkLabel(ref.displayText)
            + QLatin1String("](") + matrixToUrl(ref.userId) + QLatin1Char(')');
        body.replace(ref.start, ref.length, link);
    }
    result.body = body;
    return result;
}

Recovery recoverFromBody(const QString &body)
{
    Recovery out;
    static const QRegularExpression link(QStringLiteral(
        "\\[((?:[^\\]\\\\\\n]|\\\\.){1,120})\\]"
        "\\((https://matrix\\.to/#/[^)\\s]{1,512})\\)"));

    QString text;
    text.reserve(body.size());
    qsizetype cursor = 0;
    auto it = link.globalMatch(body);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();

        const QUrl url(m.captured(2));
        QString frag = url.fragment(QUrl::FullyDecoded);
        if (frag.startsWith(QLatin1Char('/')))
            frag = frag.mid(1);
        const qsizetype slash = frag.indexOf(QLatin1Char('/'));
        if (slash >= 0)
            frag = frag.left(slash);
        const bool isUser = frag.startsWith(QLatin1Char('@'))
            && frag.contains(QLatin1Char(':'));
        if (!isUser
            || url.host().compare(QLatin1String("matrix.to"),
                                  Qt::CaseInsensitive) != 0) {
            text += body.mid(cursor, m.capturedEnd() - cursor);
            cursor = m.capturedEnd();
            continue;
        }

        static const QRegularExpression escaped(
            QStringLiteral("\\\\([!-/:-@\\[-`{-~])"));
        QString label = m.captured(1);
        label.replace(escaped, QStringLiteral("\\1"));

        text += body.mid(cursor, m.capturedStart() - cursor);
        MentionRef ref;
        ref.userId = frag;
        ref.displayText = label;
        ref.start = static_cast<int>(text.length());
        ref.length = static_cast<int>(label.length());
        out.refs.append(ref);
        text += label;
        cursor = m.capturedEnd();
    }
    text += body.mid(cursor);
    out.text = text;
    return out;
}

QList<MentionRef> refsFromSanitizedHtml(const QString &plainBody,
                                        const QString &sanitizedHtml)
{
    QList<MentionRef> refs;
    if (plainBody.isEmpty() || sanitizedHtml.isEmpty())
        return refs;
    static const QRegularExpression anchor(QStringLiteral(
        "<a href=\"mention:([^\"]{1,255})\"[^>]{0,512}>(.{0,300}?)</a>"));
    int searchFrom = 0;
    auto it = anchor.globalMatch(sanitizedHtml);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString userId = m.captured(1);
        if (!userId.startsWith(QLatin1Char('@'))
            || !userId.contains(QLatin1Char(':')))
            continue;
        QString label = m.captured(2);
        static const QRegularExpression innerTag(QStringLiteral("<[^>]{1,64}>"));
        label.remove(innerTag);
        label.replace(QLatin1String("&nbsp;"), QLatin1String(" "));
        label.replace(QLatin1String("&lt;"), QLatin1String("<"));
        label.replace(QLatin1String("&gt;"), QLatin1String(">"));
        label.replace(QLatin1String("&quot;"), QLatin1String("\""));
        label.replace(QLatin1String("&#39;"), QLatin1String("'"));
        label.replace(QLatin1String("&amp;"), QLatin1String("&"));
        label = label.trimmed();
        if (label.isEmpty())
            continue;
        const int at = plainBody.indexOf(label, searchFrom);
        if (at < 0)
            continue;
        MentionRef ref;
        ref.userId = userId;
        ref.displayText = label;
        ref.start = at;
        ref.length = static_cast<int>(label.length());
        refs.append(ref);
        searchFrom = at + ref.length;
    }
    return refs;
}

bool containsTypedRoomMention(const QString &text)
{
    return !typedRoomMentions(text, {}).isEmpty();
}

bool containsTypedRoomMentionInHtml(const QString &html)
{
    static const QString needle = QStringLiteral("@room");
    if (html.isEmpty() || !html.contains(needle))
        return false;

    int codeDepth = 0;
    int anchorDepth = 0;
    int i = 0;
    const int n = int(html.size());
    while (i < n) {
        const QChar ch = html.at(i);
        if (ch == QLatin1Char('<')) {
            const int gt = int(html.indexOf(QLatin1Char('>'), i));
            const int end = gt < 0 ? n : gt + 1;
            const QString lower = html.mid(i, end - i).toLower();
            if (lower.startsWith(QLatin1String("<code"))
                || lower.startsWith(QLatin1String("<pre")))
                ++codeDepth;
            else if (lower.startsWith(QLatin1String("</code"))
                     || lower.startsWith(QLatin1String("</pre")))
                codeDepth = qMax(0, codeDepth - 1);
            else if (lower.startsWith(QLatin1String("<a "))
                     || lower.startsWith(QLatin1String("<a>")))
                ++anchorDepth;
            else if (lower.startsWith(QLatin1String("</a")))
                anchorDepth = qMax(0, anchorDepth - 1);
            i = end;
            continue;
        }
        if (codeDepth == 0 && anchorDepth == 0 && ch == QLatin1Char('@')
            && QStringView(html).mid(i, needle.size()) == needle) {
            const QChar before = i > 0 ? html.at(i - 1) : QLatin1Char(' ');
            const int after = i + int(needle.size());
            if (isRoomBoundaryBefore(before) && isRoomBoundaryAfter(html, after))
                return true;
        }
        ++i;
    }
    return false;
}

void addTypedRoomMention(const QString &body, const QString &html,
                         QStringList *userIds, bool roomMentionAllowed)
{
    if (!userIds || !roomMentionAllowed
        || userIds->contains(QStringLiteral("@room")))
        return;
    const bool typed = html.isEmpty() ? containsTypedRoomMention(body)
                                      : containsTypedRoomMentionInHtml(html);
    if (typed)
        userIds->append(QStringLiteral("@room"));
}

}
