#include "models/TranscriptTextFormat.h"

#include <QAbstractTextDocumentLayout>
#include <QTextBlock>
#include <QTextDocument>

#include <algorithm>
#include <utility>

TranscriptTextFormat::TranscriptTextFormat(QObject *parent)
    : QSyntaxHighlighter(parent)
{
}

void TranscriptTextFormat::setTextDocument(QQuickTextDocument *document)
{
    if (m_document == document)
        return;
    m_document = document;
    setDocument(document ? document->textDocument() : nullptr);
    Q_EMIT textDocumentChanged();
}

void TranscriptTextFormat::setRanges(const QVariantList &ranges)
{
    if (m_ranges == ranges)
        return;
    m_ranges = ranges;
    m_spans.clear();
    m_spans.reserve(ranges.size());
    for (const QVariant &entry : ranges) {
        const QVariantMap range = entry.toMap();
        m_spans.append({range.value(QStringLiteral("start")).toInt(),
                        range.value(QStringLiteral("end")).toInt(),
                        range.value(QStringLiteral("uncertain")).toBool()});
    }
    rehighlight();
    Q_EMIT rangesChanged();
}

void TranscriptTextFormat::setHighlightedIndex(int index)
{
    if (m_highlightedIndex == index)
        return;
    const int previous = std::exchange(m_highlightedIndex, index);
    refreshRange(previous);
    refreshRange(index);
    Q_EMIT highlightedIndexChanged();
}

void TranscriptTextFormat::setHighlightColor(const QColor &color)
{
    if (m_highlightColor == color)
        return;
    m_highlightColor = color;
    refreshRange(m_highlightedIndex);
    Q_EMIT highlightColorChanged();
}

QList<TranscriptTextFormat::Range>::const_iterator
TranscriptTextFormat::firstRangeAt(int position) const
{
    return std::lower_bound(m_spans.cbegin(), m_spans.cend(), position,
                            [](const Range &range, int offset) {
                                return range.end <= offset;
                            });
}

int TranscriptTextFormat::rangeAt(qreal x, qreal y) const
{
    if (!document() || m_spans.isEmpty())
        return -1;
    const int position = document()->documentLayout()->hitTest({x, y}, Qt::ExactHit);
    const auto range = firstRangeAt(position);
    return range != m_spans.cend() && position >= range->start
        ? int(range - m_spans.cbegin()) : -1;
}

void TranscriptTextFormat::refreshRange(int index)
{
    if (!document() || index < 0 || index >= m_spans.size())
        return;
    const Range &range = m_spans.at(index);
    for (auto block = document()->findBlock(range.start);
         block.isValid() && block.position() < range.end; block = block.next())
        rehighlightBlock(block);
}

void TranscriptTextFormat::highlightBlock(const QString &text)
{
    const int start = currentBlock().position();
    const int end = start + int(text.size());
    for (auto range = firstRangeAt(start); range != m_spans.cend() && range->start < end; ++range) {
        const bool highlighted = range - m_spans.cbegin() == m_highlightedIndex;
        if (!highlighted && !range->uncertain)
            continue;
        QTextCharFormat format;
        if (range->uncertain)
            format.setFontItalic(true);
        if (highlighted)
            format.setBackground(m_highlightColor);
        const int from = std::max(range->start, start);
        setFormat(from - start, std::min(range->end, end) - from, format);
    }
}
