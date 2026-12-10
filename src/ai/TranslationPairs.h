#pragma once

#include "ai/AiModelManager.h"

#include <QList>
#include <QString>
#include <QStringList>

namespace lightning::ai {

struct TranslationPairPlan
{
    enum class Kind { Direct, Pivot, SameLanguage, Unsupported };

    Kind kind = Kind::Unsupported;
    QString source;
    QString target;
    QStringList modelIds;
    QString missingPair;

    bool usable() const { return kind == Kind::Direct || kind == Kind::Pivot; }
    ErrorCode error() const
    {
        return kind == Kind::Unsupported ? ErrorCode::UnsupportedLanguage
                                         : ErrorCode::None;
    }
};

class TranslationPairs
{
public:
    // installed must be the installed translation models; pairs come only from
    // their validated catalog or import records.
    static TranslationPairPlan resolve(const QList<ModelInfo> &installed,
                                       const QString &source, const QString &target);
    static QString pairLabel(const QString &source, const QString &target);
};

} // namespace lightning::ai
