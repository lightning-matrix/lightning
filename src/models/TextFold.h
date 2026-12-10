#pragma once

#include <QChar>
#include <QString>
#include <QStringList>

// One fold for every "type a few letters, find the name" surface, so the room
// list filter, the quick switcher and the local message search (whose index
// removes diacritics) agree: "cafe" finds "Café Zürich" and "CAFE" does too.
// NFD, drop combining marks outside U+0900–U+0DFF (Thai vowel marks are above
// that range, so distinct Thai words can match alike), case-fold, and keep
// supplementary-plane letters. Applied to the query AND the candidate;
// folding only one side is the defect this exists to prevent.
namespace textfold {

// Unicode scalar values, so a letter outside the BMP is one character here
// and not two surrogates that no category test recognises.
inline QList<uint> scalars(const QString &text)
{
    QList<uint> out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < text.size()
            && text.at(i + 1).isLowSurrogate()) {
            out.append(QChar::surrogateToUcs4(ch, text.at(i + 1)));
            ++i;
        } else {
            out.append(ch.unicode());
        }
    }
    return out;
}

inline void appendScalar(QString &out, uint codePoint)
{
    // QChar's surrogate helpers take the full code point, not the offset.
    if (QChar::requiresSurrogates(codePoint)) {
        out.append(QChar(QChar::highSurrogate(codePoint)));
        out.append(QChar(QChar::lowSurrogate(codePoint)));
    } else {
        out.append(QChar(ushort(codePoint)));
    }
}

inline bool isMark(uint codePoint)
{
    const QChar::Category category = QChar::category(codePoint);
    return category == QChar::Mark_NonSpacing
        || category == QChar::Mark_SpacingCombining
        || category == QChar::Mark_Enclosing;
}

// The Indic scripts write vowels as marks on the consonant, so removing them
// would make different words match each other.
inline bool isIndicScalar(uint codePoint)
{
    return codePoint >= 0x0900 && codePoint <= 0x0DFF;  // Devanagari..Sinhala
}

inline QString fold(const QString &text)
{
    const QList<uint> decomposed =
        scalars(text.normalized(QString::NormalizationForm_D));
    QString out;
    out.reserve(decomposed.size());
    for (const uint codePoint : decomposed) {
        // A scalar-range test, not a script property: combining marks in
        // U+0900–U+0DFF stay; every other mark is dropped for matching.
        if (isMark(codePoint) && !isIndicScalar(codePoint))
            continue;
        appendScalar(out, codePoint);
    }
    return out.toCaseFolded();
}

// The human-readable "type a few words, find it" policy shared by the quick
// switcher and Settings search (QML calls AppController::foldForSearch) and
// the saved-messages filter: the name fold above, with anything that is not a
// letter, digit or meaningful Indic mark collapsed to one space, so
// punctuation never has to be typed. Matching only: never use it for an
// identifier's routing or display.
inline QString foldForSearch(const QString &text)
{
    const QList<uint> folded = scalars(fold(text));
    QString out;
    out.reserve(folded.size());
    for (const uint codePoint : folded) {
        if (QChar::isLetterOrNumber(codePoint)
            || (isMark(codePoint) && isIndicScalar(codePoint))) {
            appendScalar(out, codePoint);
        } else if (!out.isEmpty() && !out.endsWith(QLatin1Char(' '))) {
            out.append(QLatin1Char(' '));
        }
    }
    while (out.endsWith(QLatin1Char(' ')))
        out.chop(1);
    return out;
}

inline QStringList searchTokens(const QString &text)
{
    return foldForSearch(text).split(QLatin1Char(' '), Qt::SkipEmptyParts);
}

}
