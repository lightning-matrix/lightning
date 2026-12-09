#include "ai/TranslationPairs.h"

#include <QtTest>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::ModelInfo;
using lightning::ai::TranslationPairPlan;
using lightning::ai::TranslationPairs;

namespace {

ModelInfo installedModel(const QString &id, const QString &source,
                         const QString &target)
{
    ModelInfo info;
    info.id = id;
    info.state = ModelInfo::State::Installed;
    info.capabilities = {Capability::Translation};
    info.languagePairs.append({source, target});
    return info;
}

} // namespace

class TranslationPairsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void directPairIsPreferred();
    void pivotUsesEnglishInOrder();
    void pivotSkipsAModelThatProvidesBothHalves();
    void pivotUnsupportedWhenOnlyOneModelHasBothHalves();
    void reversedDirectionIsUnsupported();
    void missingSecondHalfIsNamed();
    void missingFirstHalfIsNamed();
    void identicalLanguageIsExplicit();
    void unsupportedPairNamesTheMissingHalf();
    void catalogOnlyModelsAreNotSelected();
    void pairMetadataIsMatchedCaseInsensitively();
};

void TranslationPairsTest::directPairIsPreferred()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")),
        installedModel(QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de")),
        installedModel(QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Direct);
    QCOMPARE(plan.modelIds, QStringList{QStringLiteral("lt-de")});
    QCOMPARE(plan.error(), ErrorCode::None);
    QVERIFY(plan.usable());
}

void TranslationPairsTest::pivotUsesEnglishInOrder()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de")),
        installedModel(QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Pivot);
    QCOMPARE(plan.modelIds,
             (QStringList{QStringLiteral("lt-en"), QStringLiteral("en-de")}));
    QCOMPARE(plan.error(), ErrorCode::None);
}

void TranslationPairsTest::pivotSkipsAModelThatProvidesBothHalves()
{
    ModelInfo multi;
    multi.id = QStringLiteral("multi");
    multi.state = ModelInfo::State::Installed;
    multi.capabilities = {Capability::Translation};
    multi.languagePairs = {{QStringLiteral("lt"), QStringLiteral("en")},
                           {QStringLiteral("en"), QStringLiteral("de")}};
    const ModelInfo second = installedModel(QStringLiteral("alt-en-de"),
                                            QStringLiteral("en"),
                                            QStringLiteral("de"));

    const TranslationPairPlan plan =
        TranslationPairs::resolve({multi, second}, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Pivot);
    QCOMPARE(plan.modelIds,
             (QStringList{QStringLiteral("multi"), QStringLiteral("alt-en-de")}));
    QCOMPARE(plan.error(), ErrorCode::None);
}

void TranslationPairsTest::pivotUnsupportedWhenOnlyOneModelHasBothHalves()
{
    ModelInfo multi;
    multi.id = QStringLiteral("multi");
    multi.state = ModelInfo::State::Installed;
    multi.capabilities = {Capability::Translation};
    multi.languagePairs = {{QStringLiteral("lt"), QStringLiteral("en")},
                           {QStringLiteral("en"), QStringLiteral("de")}};

    const TranslationPairPlan plan =
        TranslationPairs::resolve({multi}, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QVERIFY(plan.modelIds.isEmpty());
    QCOMPARE(plan.error(), ErrorCode::UnsupportedLanguage);
    QCOMPARE(plan.missingPair, QStringLiteral("lt\u2192de"));
}

void TranslationPairsTest::reversedDirectionIsUnsupported()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("de-en"), QStringLiteral("de"),
                       QStringLiteral("en"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("en"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QVERIFY(plan.modelIds.isEmpty());
    QCOMPARE(plan.error(), ErrorCode::UnsupportedLanguage);
    QCOMPARE(plan.missingPair, QStringLiteral("en\u2192de"));
}

void TranslationPairsTest::missingSecondHalfIsNamed()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QCOMPARE(plan.error(), ErrorCode::UnsupportedLanguage);
    QCOMPARE(plan.missingPair, QStringLiteral("en\u2192de"));
}

void TranslationPairsTest::missingFirstHalfIsNamed()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QCOMPARE(plan.missingPair, QStringLiteral("lt\u2192en"));
}

void TranslationPairsTest::identicalLanguageIsExplicit()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("en"),
                                  QStringLiteral("en"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::SameLanguage);
    QVERIFY(plan.modelIds.isEmpty());
    QVERIFY(!plan.usable());
    QCOMPARE(plan.error(), ErrorCode::None);
}

void TranslationPairsTest::unsupportedPairNamesTheMissingHalf()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("fr"),
                                  QStringLiteral("es"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QCOMPARE(plan.error(), ErrorCode::UnsupportedLanguage);
    QCOMPARE(plan.missingPair, QStringLiteral("fr\u2192en"));
}

void TranslationPairsTest::catalogOnlyModelsAreNotSelected()
{
    ModelInfo available = installedModel(QStringLiteral("lt-de"),
                                         QStringLiteral("lt"),
                                         QStringLiteral("de"));
    available.state = ModelInfo::State::Available;

    const TranslationPairPlan plan =
        TranslationPairs::resolve({available}, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Unsupported);
    QVERIFY(plan.modelIds.isEmpty());
}

void TranslationPairsTest::pairMetadataIsMatchedCaseInsensitively()
{
    const QList<ModelInfo> models{
        installedModel(QStringLiteral("lt-de"), QStringLiteral("LT"),
                       QStringLiteral("DE"))};

    const TranslationPairPlan plan =
        TranslationPairs::resolve(models, QStringLiteral("lt"),
                                  QStringLiteral("de"));

    QCOMPARE(plan.kind, TranslationPairPlan::Kind::Direct);
    QCOMPARE(plan.modelIds, QStringList{QStringLiteral("lt-de")});
}

QTEST_GUILESS_MAIN(TranslationPairsTest)
#include "TranslationPairsTest.moc"
