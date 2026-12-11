#include "app/ReportComposer.h"

#include <QCoreApplication>
#include <QStringList>

namespace report {

namespace {

QString wireSafe(QString text)
{
    QString out;
    out.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c.isHighSurrogate()) {
            if (i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
                out.append(c);
                out.append(text.at(++i));
            } else {
                out.append(QChar(0xfffd));
            }
            continue;
        }
        if (c.isLowSurrogate()) {
            out.append(QChar(0xfffd));
            continue;
        }
        const ushort u = c.unicode();
        if (u == 0 || (u < 0x20 && u != QLatin1Char('\n')
                       && u != QLatin1Char('\t'))) {
            out.append(QLatin1Char(' '));
            continue;
        }
        if (u == 0x7f || (u >= 0x80 && u <= 0x9f))
            continue;
        out.append(c);
    }
    return out;
}

QString leftWithoutSplittingPairs(const QString &text, int length)
{
    if (length <= 0)
        return {};
    if (length >= text.size())
        return text;
    if (text.at(length - 1).isHighSurrogate()
        && text.at(length).isLowSurrogate()) {
        --length;
    }
    return text.left(length);
}

QString normalizedQuote(QString text, int limit)
{
    text = wireSafe(std::move(text));
    text.replace(QChar::ParagraphSeparator, QLatin1Char(' '));
    text.replace(QChar::LineSeparator, QLatin1Char(' '));
    text.replace(QLatin1Char('\n'), QLatin1Char(' '));
    text.replace(QLatin1Char('\r'), QLatin1Char(' '));
    text.replace(QChar::Nbsp, QLatin1Char(' '));
    text = text.simplified();
    if (text.size() > limit)
        text = leftWithoutSplittingPairs(text, limit - 1) + QChar(0x2026);
    return text;
}

QString prefix(const QString &category, const QString &note,
               const QList<Evidence> &evidence)
{
    QStringList lines;
    lines.append(QStringLiteral("Category: %1").arg(categoryLabel(category)));
    const QString trimmedNote = wireSafe(note).trimmed();
    if (!trimmedNote.isEmpty())
        lines.append(QStringLiteral("Note: %1").arg(trimmedNote));
    if (!evidence.isEmpty()) {
        lines.append(QStringLiteral("Messages:"));
        for (int i = 0; i < evidence.size(); ++i) {
            QString line = QStringLiteral("%1. %2")
                               .arg(i + 1)
                               .arg(wireSafe(evidence.at(i).permalink));
            if (evidence.at(i).reported)
                line += QStringLiteral(" (reported)");
            lines.append(line);
        }
    }
    return lines.join(QLatin1Char('\n'));
}

}

QString composeReason(const QString &category, const QString &note,
                      const QList<Evidence> &evidence, bool includeText,
                      int quoteLimit, int totalLimit, QString *problem)
{
    if (problem)
        problem->clear();
    const auto buildBase = [&](const QString &baseNote,
                               const QList<Evidence> &list) {
        QString out = prefix(category, baseNote, {});
        if (list.isEmpty())
            return out;
        out += QStringLiteral("\nMessages:");
        for (int i = 0; i < list.size(); ++i) {
            QString line = QStringLiteral("\n%1. %2")
                               .arg(i + 1)
                               .arg(wireSafe(list.at(i).permalink));
            if (list.at(i).reported)
                line += QStringLiteral(" (reported)");
            out += line;
        }
        return out;
    };

    bool noteUsed = true;
    QString base = buildBase(note, evidence);
    if (base.size() > totalLimit) {
        noteUsed = false;
        base = buildBase(QString(), evidence);
        if (base.size() > totalLimit) {
            QList<Evidence> primary;
            for (const Evidence &item : evidence) {
                if (item.reported) {
                    primary.append(item);
                    break;
                }
            }
            if (primary.isEmpty() && !evidence.isEmpty())
                primary.append(evidence.first());
            const QString primaryBase = buildBase(QString(), primary);
            if (problem) {
                *problem = primaryBase.size() > totalLimit
                    ? QCoreApplication::translate(
                          "ReportComposer",
                          "The reported message's link is too long to send in "
                          "one report.")
                    : QCoreApplication::translate(
                          "ReportComposer",
                          "This report has too much evidence to send in one "
                          "request. Remove some messages and try again.");
            }
            return base;
        }
    }
    if (!includeText || evidence.isEmpty() || quoteLimit <= 0)
        return base;

    QStringList quotes(evidence.size());
    int remaining = totalLimit - base.size();
    for (int i = 0; i < evidence.size(); ++i) {
        const QString &text = evidence.at(i).text;
        if (text.trimmed().isEmpty())
            continue;
        const QString quote = normalizedQuote(text, quoteLimit);
        const int addition = quote.size() + 6;
        if (addition <= remaining) {
            quotes[i] = quote;
            remaining -= addition;
            continue;
        }
        const int available = remaining - 6;
        if (available > 1) {
            QString cut = leftWithoutSplittingPairs(quote, available - 1);
            cut += QChar(0x2026);
            quotes[i] = cut;
        }
        break;
    }

    QString out = prefix(category, noteUsed ? note : QString(), {});
    if (evidence.isEmpty())
        return out;
    out += QStringLiteral("\nMessages:");
    for (int i = 0; i < evidence.size(); ++i) {
        QString line = QStringLiteral("\n%1. %2")
                           .arg(i + 1)
                           .arg(wireSafe(evidence.at(i).permalink));
        if (evidence.at(i).reported)
            line += QStringLiteral(" (reported)");
        out += line;
        if (!quotes.at(i).isEmpty())
            out += QStringLiteral("\n   \"%1\"").arg(quotes.at(i));
    }
    return out;
}

QString categoryLabel(const QString &category)
{
    if (category == QLatin1String("spam"))
        return QStringLiteral("Spam");
    if (category == QLatin1String("harassment"))
        return QStringLiteral("Harassment");
    if (category == QLatin1String("illegal"))
        return QStringLiteral("Illegal content");
    if (category == QLatin1String("impersonation"))
        return QStringLiteral("Impersonation");
    return QStringLiteral("Other");
}

}
