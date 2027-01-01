#pragma once

#include <QList>
#include <QSize>
#include <QString>

#include <functional>

namespace MessageHtml {

struct MentionStyle {
    QString accentColor;
    QString linkColor;
    QString codeBackground;
    bool underlineMentions = false;
    QString quoteBar;
    QString quoteInk;
    // Fill of a hidden spoiler; codeBackground when empty.
    QString spoilerCover;
    // Family of inline code. Qt's own "monospace" is no real font on Windows,
    // and looking for each glyph elsewhere makes long texts very slow.
    QString codeFont;
};

QString sanitize(
    const QString &html,
    const std::function<QString(const QString &userId)> &resolveDisplayName,
    const QString &ownUserId,
    const MentionStyle &mentionStyle = {},
    bool revealSpoilers = false);

// Sanitizes raw or formatted Matrix HTML to the composer's outgoing subset for
// forwarding: drops <mx-reply>, dangerous tags/attrs, spoilers, mention pills
// and room-id permalinks while keeping blockquotes, lists, code blocks, links
// and validated mxc:// custom emoji. Returns empty when no formatting remains.
QString sanitizeForForward(const QString &html);

// Plain text of a formatted body with every spoiler's contents replaced by
// `placeholder`, for copying a message whose spoilers are still covered.
QString plainTextConcealingSpoilers(
    const QString &html, const QString &placeholder,
    const std::function<QString(const QString &userId)> &resolveDisplayName = {});

enum class SegmentKind {
    RichText,
    CodeBlock,
};

struct Segment {
    SegmentKind kind = SegmentKind::RichText;
    QString text;
    // CodeBlock only. Empty unless the source class was `language-xxx` /
    // `lang-xxx` with xxx matching ^[A-Za-z0-9+#._-]{1,24}$. The class
    // attribute is attacker-chosen; only this validated token leaves the
    // parser.
    QString language;
};

// The user a matrix:u/ or matrix.to link names; empty for any other link.
QString userIdFromLink(const QString &link);

QString markRoomMention(const QString &safeHtml, const QString &color,
                        const QString &fill = QString());

// Wraps every inline <code> run of a sanitize() result (never one inside a
// <pre>, which is a code block with its own copy button, and never one inside
// an anchor, whose link owns the click) in an internal "copycode:" anchor
// carrying the run's visible text percent-encoded. Display-only: the edit and
// history paths keep the unwrapped html.
QString markInlineCodeCopies(const QString &safeHtml);

inline constexpr int kInlineEmojiHeight = 20;
inline constexpr int kInlineEmojiMinWidth = 6;
inline constexpr int kInlineEmojiMaxWidth = 60;
QString resolveInlineImages(
    const QString &safeHtml,
    const std::function<QString(const QString &mxcUri)> &resolve,
    const std::function<double(const QString &source)> &aspectOf = {});
int inlineEmojiWidth(double aspect);
std::function<double(const QString &source)> rememberingAspect(
    std::function<QSize(const QString &source)> sizeOf);

QString markEmoji(const QString &safeHtml);

// Appends a chip with the reader's local time after every ISO-8601 timestamp
// that carries an explicit UTC offset, in text nodes only (never inside code
// blocks or attributes). Zone-less times are left untouched: they stay
// ambiguous on purpose.
QString markDateTimeChips(const QString &safeHtml, const QString &clockFormat,
                          const QString &ink, const QString &fill);

QList<Segment> segments(
    const QString &html,
    const std::function<QString(const QString &userId)> &resolveDisplayName,
    const QString &ownUserId,
    const MentionStyle &mentionStyle = {},
    bool revealSpoilers = false);

}
