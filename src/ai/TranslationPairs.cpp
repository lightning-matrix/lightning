#include "ai/TranslationPairs.h"

namespace lightning::ai {

namespace {

bool sameLanguage(const QString &a, const QString &b)
{
    return !a.isEmpty() && !b.isEmpty()
        && a.compare(b, Qt::CaseInsensitive) == 0;
}

bool usable(const ModelInfo &model)
{
    return model.state == ModelInfo::State::Installed
        && model.capabilities.contains(Capability::Translation);
}

bool hasPair(const ModelInfo &model, const QString &source,
             const QString &target)
{
    for (const auto &pair : model.languagePairs) {
        if (sameLanguage(pair.first, source)
            && sameLanguage(pair.second, target)) {
            return true;
        }
    }
    return false;
}

QString findModel(const QList<ModelInfo> &installed, const QString &source,
                  const QString &target)
{
    for (const ModelInfo &model : installed) {
        if (usable(model) && hasPair(model, source, target))
            return model.id;
    }
    return {};
}

} // namespace

QString TranslationPairs::pairLabel(const QString &source, const QString &target)
{
    return source + QChar(0x2192) + target;
}

TranslationPairPlan TranslationPairs::resolve(const QList<ModelInfo> &installed,
                                              const QString &source,
                                              const QString &target)
{
    TranslationPairPlan plan;
    plan.source = source.trimmed();
    plan.target = target.trimmed();

    if (plan.source.isEmpty() || plan.target.isEmpty()) {
        plan.kind = TranslationPairPlan::Kind::Unsupported;
        return plan;
    }

    if (sameLanguage(plan.source, plan.target)) {
        plan.kind = TranslationPairPlan::Kind::SameLanguage;
        return plan;
    }

    const QString direct = findModel(installed, plan.source, plan.target);
    if (!direct.isEmpty()) {
        plan.kind = TranslationPairPlan::Kind::Direct;
        plan.modelIds = {direct};
        return plan;
    }

    if (!sameLanguage(plan.source, QStringLiteral("en"))
        && !sameLanguage(plan.target, QStringLiteral("en"))) {
        bool hasToEnglish = false;
        bool hasFromEnglish = false;
        for (const ModelInfo &first : installed) {
            if (!usable(first)
                || !hasPair(first, plan.source, QStringLiteral("en"))) {
                continue;
            }
            hasToEnglish = true;
            for (const ModelInfo &second : installed) {
                if (!usable(second)
                    || second.id == first.id
                    || !hasPair(second, QStringLiteral("en"), plan.target)) {
                    continue;
                }
                hasFromEnglish = true;
                plan.kind = TranslationPairPlan::Kind::Pivot;
                plan.modelIds = {first.id, second.id};
                return plan;
            }
        }
        for (const ModelInfo &model : installed) {
            if (usable(model)
                && hasPair(model, QStringLiteral("en"), plan.target)) {
                hasFromEnglish = true;
                break;
            }
        }
        if (!hasToEnglish) {
            plan.missingPair = pairLabel(plan.source, QStringLiteral("en"));
        } else if (!hasFromEnglish) {
            plan.missingPair = pairLabel(QStringLiteral("en"), plan.target);
        } else {
            plan.missingPair = pairLabel(plan.source, plan.target);
        }
    } else {
        plan.missingPair = pairLabel(plan.source, plan.target);
    }

    plan.kind = TranslationPairPlan::Kind::Unsupported;
    return plan;
}

} // namespace lightning::ai
