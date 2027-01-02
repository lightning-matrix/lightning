#pragma once

#include <QColor>
#include <QPointer>
#include <QQuickTextDocument>
#include <QSyntaxHighlighter>
#include <QVariantList>
#include <qqmlintegration.h>

class TranscriptTextFormat : public QSyntaxHighlighter
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QQuickTextDocument *textDocument READ textDocument WRITE setTextDocument
                   NOTIFY textDocumentChanged)
    Q_PROPERTY(QVariantList ranges READ ranges WRITE setRanges NOTIFY rangesChanged)
    Q_PROPERTY(int highlightedIndex READ highlightedIndex WRITE setHighlightedIndex
                   NOTIFY highlightedIndexChanged)
    Q_PROPERTY(QColor highlightColor READ highlightColor WRITE setHighlightColor
                   NOTIFY highlightColorChanged)

public:
    explicit TranscriptTextFormat(QObject *parent = nullptr);

    QQuickTextDocument *textDocument() const { return m_document; }
    void setTextDocument(QQuickTextDocument *document);
    QVariantList ranges() const { return m_ranges; }
    void setRanges(const QVariantList &ranges);
    int highlightedIndex() const { return m_highlightedIndex; }
    void setHighlightedIndex(int index);
    QColor highlightColor() const { return m_highlightColor; }
    void setHighlightColor(const QColor &color);
    Q_INVOKABLE int rangeAt(qreal x, qreal y) const;

Q_SIGNALS:
    void textDocumentChanged();
    void rangesChanged();
    void highlightedIndexChanged();
    void highlightColorChanged();

protected:
    void highlightBlock(const QString &text) override;

private:
    struct Range {
        int start;
        int end;
        bool uncertain;
    };

    QList<Range>::const_iterator firstRangeAt(int position) const;
    void refreshRange(int index);

    QPointer<QQuickTextDocument> m_document;
    QVariantList m_ranges;
    QList<Range> m_spans;
    int m_highlightedIndex = -1;
    QColor m_highlightColor;
};
