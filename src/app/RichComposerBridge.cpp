#include "app/RichComposerBridge.h"

#include "models/MessageComposer.h"
#include "models/MentionTokenizer.h"
#include "models/RichComposition.h"
#include "threads/ThreadController.h"

#include <QQuickTextDocument>
#include <QTextDocument>

RichComposerBridge::RichComposerBridge(QObject *parent)
    : QObject(parent)
{
}

void RichComposerBridge::setComposer(MessageComposer *composer)
{
    if (m_composer == composer)
        return;
    m_composer = composer;
    Q_EMIT composerChanged();
}

QTextDocument *RichComposerBridge::unwrap(QQuickTextDocument *document)
{
    return document ? document->textDocument() : nullptr;
}

void RichComposerBridge::sendDocument(QQuickTextDocument *document)
{
    QTextDocument *doc = unwrap(document);
    if (!doc || !m_composer)
        return;
    const RichComposition::Composed composed = RichComposition::compose(*doc);
    const QString plain = composed.plainBody.trimmed();
    if (plain.isEmpty() && composed.html.isEmpty()) {
        if (m_composer->hasAttachments())
            m_composer->send();
        else if (m_composer->isEditing())
            m_composer->sendPrepared(QString(), QString(), {}); // refuses, visibly
        return;
    }
    // Commands are checked before formatting, so a formatted "/spoiler" or
    // "/kick" is never published as text. Formatting is dropped.
    if (plain.startsWith(QLatin1Char('/'))
        && !plain.startsWith(QLatin1String("//"))) {
        m_composer->setText(plain);
        m_composer->send();
        return;
    }
    const bool escaped = plain.startsWith(QLatin1String("//"));
    const QString verbatim = escaped ? plain.mid(1) : plain;
    QStringList mentionIds = composed.mentionUserIds;
    mention::addTypedRoomMention(verbatim, composed.html, &mentionIds,
                                 m_composer->roomMentionAllowed());
    // An escaped slash is literal; drop formatting that would show the escape.
    if (escaped || composed.html.isEmpty()) {
        m_composer->sendPrepared(verbatim, QString(), mentionIds);
        return;
    }
    m_composer->sendPrepared(verbatim, composed.html, mentionIds);
}

void RichComposerBridge::sendDocumentToThread(QQuickTextDocument *document)
{
    QTextDocument *doc = unwrap(document);
    if (!doc || !m_thread)
        return;
    const RichComposition::Composed composed = RichComposition::compose(*doc);
    const QString plain = composed.plainBody.trimmed();
    if (plain.isEmpty() && composed.html.isEmpty()) {
        if (m_thread->hasAttachments())
            m_thread->sendText(QString());
        else if (m_thread->inEdit())
            m_thread->sendPrepared(QString(), QString(), {});
        return;
    }
    if (plain.startsWith(QLatin1Char('/'))
        && !plain.startsWith(QLatin1String("//"))) {
        m_thread->setText(plain);
        m_thread->sendText(plain);
        return;
    }
    const bool escaped = plain.startsWith(QLatin1String("//"));
    const QString verbatim = escaped ? plain.mid(1) : plain;
    QStringList mentionIds = composed.mentionUserIds;
    mention::addTypedRoomMention(verbatim, composed.html, &mentionIds,
                                 m_thread->roomMentionAllowed());
    if (escaped || composed.html.isEmpty()) {
        m_thread->sendPrepared(verbatim, QString(), mentionIds);
        return;
    }
    m_thread->sendPrepared(verbatim, composed.html, mentionIds);
}

QVariantMap RichComposerBridge::composeDocument(QQuickTextDocument *document) const
{
    QTextDocument *doc = unwrap(document);
    if (!doc)
        return {};
    const RichComposition::Composed composed = RichComposition::compose(*doc);
    const QString body = composed.plainBody.trimmed();
    QStringList mentionIds = composed.mentionUserIds;
    if (m_composer) {
        mention::addTypedRoomMention(body, composed.html, &mentionIds,
                                     m_composer->roomMentionAllowed());
    }
    return QVariantMap{
        { QStringLiteral("body"), body },
        { QStringLiteral("html"), composed.html },
        { QStringLiteral("mentionIds"), mentionIds },
    };
}

void RichComposerBridge::toggleFormat(QQuickTextDocument *document,
                                      int selectionStart, int selectionEnd,
                                      const QString &format,
                                      const QString &argument)
{
    if (QTextDocument *doc = unwrap(document))
        RichComposition::toggleFormat(doc, selectionStart, selectionEnd,
                                      format, argument);
}

QVariantMap RichComposerBridge::formatState(QQuickTextDocument *document,
                                            int selectionStart,
                                            int selectionEnd)
{
    if (QTextDocument *doc = unwrap(document))
        return RichComposition::formatState(*doc, selectionStart,
                                            selectionEnd);
    return {};
}

void RichComposerBridge::loadMarkdown(QQuickTextDocument *document,
                                      const QString &markdown)
{
    if (QTextDocument *doc = unwrap(document))
        RichComposition::loadMarkdown(doc, markdown);
}

void RichComposerBridge::loadMarkdownLines(QQuickTextDocument *document,
                                           const QString &markdown)
{
    if (QTextDocument *doc = unwrap(document))
        RichComposition::loadMarkdownLines(doc, markdown);
}

QString RichComposerBridge::markdownForPlainBox(QQuickTextDocument *document) const
{
    if (QTextDocument *doc = unwrap(document))
        return RichComposition::markdownForPlainBox(*doc);
    return {};
}

QString RichComposerBridge::toMarkdown(QQuickTextDocument *document) const
{
    if (QTextDocument *doc = unwrap(document))
        return doc->toMarkdown(QTextDocument::MarkdownDialectGitHub);
    return {};
}

bool RichComposerBridge::isSafeLinkTarget(const QString &url) const
{
    return RichComposition::isSafeLinkTarget(url);
}

QVariantList RichComposerBridge::spellSkipRanges(QQuickTextDocument *document) const
{
    if (QTextDocument *doc = unwrap(document))
        return RichComposition::spellSkipRanges(*doc);
    return {};
}

void RichComposerBridge::replaceRange(QQuickTextDocument *document, int start,
                                      int length, const QString &replacement)
{
    if (QTextDocument *doc = unwrap(document))
        RichComposition::replaceRange(doc, start, length, replacement);
}

bool RichComposerBridge::documentIsBlank(QQuickTextDocument *document) const
{
    if (QTextDocument *doc = unwrap(document))
        return RichComposition::documentIsBlank(*doc);
    return true;
}
