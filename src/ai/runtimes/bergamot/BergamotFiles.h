#pragma once

#include <QRegularExpression>
#include <QStringList>

namespace lightning::ai::bergamot {

struct BergamotFiles
{
    explicit BergamotFiles(const QStringList &names)
    {
        // Generated configs use these names as plain YAML scalars.
        static const QRegularExpression weights(QStringLiteral("\\Amodel(?:\\.[A-Za-z0-9._-]+)?\\.bin\\z"));
        static const QRegularExpression lex(QStringLiteral("\\Alex(?:\\.[A-Za-z0-9._-]+)?\\.s2t\\.bin\\z"));
        static const QRegularExpression vocab(QStringLiteral("\\A(src|trg)?vocab(?:\\.[A-Za-z0-9._-]+)?\\.spm\\z"));

        for (const QString &name : names) {
            if (model.isEmpty() && weights.match(name).hasMatch())
                model = name;
            if (shortlist.isEmpty() && lex.match(name).hasMatch())
                shortlist = name;
            const auto match = vocab.match(name);
            if (!match.hasMatch())
                continue;
            const QString role = match.captured(1);
            QString &slot = role == QLatin1String("src") ? sourceVocab
                : role == QLatin1String("trg") ? targetVocab : sharedVocab;
            if (slot.isEmpty())
                slot = name;
        }
    }

    QString missingFile() const
    {
        if (model.isEmpty())
            return QStringLiteral("model.*.bin");
        if (shortlist.isEmpty())
            return QStringLiteral("lex.*.s2t.bin");
        if (!sharedVocab.isEmpty())
            return {};
        if (sourceVocab.isEmpty() && targetVocab.isEmpty())
            return QStringLiteral("vocab.*.spm");
        if (sourceVocab.isEmpty())
            return QStringLiteral("srcvocab.*.spm");
        if (targetVocab.isEmpty())
            return QStringLiteral("trgvocab.*.spm");
        return {};
    }

    QStringList vocabs() const
    {
        if (!sourceVocab.isEmpty() && !targetVocab.isEmpty())
            return {sourceVocab, targetVocab};
        return {sharedVocab, sharedVocab};
    }

    QString model;
    QString shortlist;
    QString sharedVocab;
    QString sourceVocab;
    QString targetVocab;
};

} // namespace lightning::ai::bergamot
