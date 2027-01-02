#include "ai/runtimes/bergamot/BergamotBackend.h"

#include "ai/runtime/AiFrame.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <memory>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobResult;
using lightning::ai::runtime::FrameReader;
using lightning::ai::runtime::encodeFrame;
using lightning::ai::bergamot::BergamotBackend;
using lightning::ai::bergamot::TranslationEngine;
using lightning::ai::runtime::RunContext;

namespace {

bool writeFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(bytes) == bytes.size();
}

bool writeModel(const QString &dir, const QString &id, const QString &source,
                const QString &target)
{
    if (!QDir().mkpath(dir))
        return false;
    const QString token = source + target;
    const bool files =
        writeFile(dir + QStringLiteral("/model.") + token
                      + QStringLiteral(".intgemm.bin"), QByteArrayLiteral("bin"))
        && writeFile(dir + QStringLiteral("/vocab.") + token
                         + QStringLiteral(".spm"), QByteArrayLiteral("vocab"))
        && writeFile(dir + QStringLiteral("/lex.") + token
                         + QStringLiteral(".s2t.bin"), QByteArrayLiteral("lex"));
    if (!files)
        return false;

    const QJsonObject record{
        {QStringLiteral("id"), id},
        {QStringLiteral("format"), QStringLiteral("bergamot")},
        {QStringLiteral("languages"), QJsonArray{source, target}},
        {QStringLiteral("languagePairs"),
         QJsonArray{QJsonArray{source, target}}},
        {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("translation")}}};
    return writeFile(dir + QStringLiteral("/model.json"),
                     QJsonDocument(record).toJson());
}

struct FakeState
{
    QStringList translatedTexts() const
    {
        QMutexLocker lock(&mutex);
        return texts;
    }

    QStringList loadedPaths() const
    {
        QMutexLocker lock(&mutex);
        return loadOrder;
    }

    int liveInstances() const { return live.load(); }
    int peakInstances() const { return peak.load(); }

    mutable QMutex mutex;
    QStringList loadOrder;
    QStringList texts;
    std::atomic_bool *cancelAfter = nullptr;
    int cancelAfterCall = -1;
    QString failLoadPath;
    int failLoadCount = 0;
    QString expansion;
    std::atomic_int live{0};
    std::atomic_int peak{0};
};

class FakeTranslationEngine final : public TranslationEngine
{
public:
    explicit FakeTranslationEngine(std::shared_ptr<FakeState> state)
        : m_state(std::move(state))
    {
        const int now = ++m_state->live;
        int seen = m_state->peak.load();
        while (now > seen
               && !m_state->peak.compare_exchange_weak(seen, now)) {
        }
    }

    ~FakeTranslationEngine() override { --m_state->live; }

    bool loadPair(const QString &modelDir, QString *errorId) override
    {
        {
            QMutexLocker lock(&m_state->mutex);
            if (!m_state->failLoadPath.isEmpty()
                && modelDir == m_state->failLoadPath
                && m_state->failLoadCount > 0) {
                --m_state->failLoadCount;
                if (errorId)
                    *errorId = QStringLiteral("engine_failed");
                return false;
            }
        }
        QFile file(modelDir + QStringLiteral("/model.json"));
        if (!file.open(QIODevice::ReadOnly)) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        const QJsonArray pairs = QJsonDocument::fromJson(file.readAll())
                                     .object()
                                     .value(QStringLiteral("languagePairs"))
                                     .toArray();
        const QJsonArray pair = pairs.isEmpty() ? QJsonArray{} : pairs.first().toArray();
        if (pair.size() != 2) {
            if (errorId)
                *errorId = QStringLiteral("model_incompatible");
            return false;
        }
        m_target = pair.at(1).toString();
        QMutexLocker lock(&m_state->mutex);
        m_state->loadOrder.append(modelDir);
        return true;
    }

    QString translate(const QString &text, const std::atomic_bool &cancelled,
                      QString *errorId) override
    {
        if (cancelled.load()) {
            if (errorId)
                *errorId = QStringLiteral("cancelled");
            return {};
        }
        QString expansion;
        {
            QMutexLocker lock(&m_state->mutex);
            m_state->texts.append(text);
            if (m_state->cancelAfter
                && m_state->texts.size() == m_state->cancelAfterCall) {
                m_state->cancelAfter->store(true);
            }
            expansion = m_state->expansion;
        }
        if (!expansion.isEmpty())
            return expansion;
        return m_target + QStringLiteral(":") + text;
    }

    QString version() const override { return QStringLiteral("fake-1"); }

private:
    std::shared_ptr<FakeState> m_state;
    QString m_target;
};

JobResult runText(BergamotBackend &backend, const QString &text,
                  const std::atomic_bool &cancelled,
                  const QJsonObject &params = {})
{
    RunContext context{cancelled, [](double) {}, [](const QString &) {}};
    return backend.run(Capability::Translation, params, {}, text.toUtf8(), context);
}

QJsonObject parameters(const QStringList &models, const QString &source = {},
                       const QString &target = {})
{
    QJsonObject params;
    params.insert(QStringLiteral("models"),
                  QJsonArray::fromStringList(models));
    if (!source.isEmpty())
        params.insert(QStringLiteral("source"), source);
    if (!target.isEmpty())
        params.insert(QStringLiteral("target"), target);
    return params;
}

QJsonObject direction(const QString &source, const QString &target)
{
    return {{QStringLiteral("source"), source},
            {QStringLiteral("target"), target}};
}

QByteArray resultFrame(const JobResult &result)
{
    QJsonObject header{
        {QStringLiteral("job"), 1},
        {QStringLiteral("ok"), result.error == ErrorCode::None},
        {QStringLiteral("text"), result.text},
        {QStringLiteral("language"), result.language},
        {QStringLiteral("confidence"), result.confidence},
        {QStringLiteral("extra"), result.extra},
        {QStringLiteral("segments"), QJsonArray{}}};
    if (!result.engineId.isEmpty())
        header.insert(QStringLiteral("engine"), result.engineId);
    if (!result.engineVersion.isEmpty())
        header.insert(QStringLiteral("engineVersion"), result.engineVersion);
    if (!result.modelId.isEmpty())
        header.insert(QStringLiteral("model"), result.modelId);
    if (result.error != ErrorCode::None)
        header.insert(QStringLiteral("error"),
                      lightning::ai::errorId(result.error));
    return encodeFrame(header);
}

} // namespace

class BergamotBackendTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void helloReportsTranslationCapability();
    void probeAcceptsCompleteModelDir();
    void probeAndLoadSplitVocabularies();
    void probeRejectsIncompleteModelDir_data();
    void probeRejectsIncompleteModelDir();
    void probeRejectsModelWithoutManifest();
    void probeRejectsModelWithEmptyPairs();
    void probeRejectsWhitespacePairEndpoints();
    void probeRejectsEquivalentPairEndpoints();
    void probeReadsPairsFromTheRecordNotTheDirectoryName();
    void directModelTranslates();
    void pivotUsesTheLoadedModelsInOrder();
    void explicitPivotSelectionSurvivesSettledJobs();
    void perRunPivotSelectionSurvivesSettledJobs();
    void paramsModelsLoadInOrder();
    void paramsMoreThanTwoModelsRejected();
    void missingDirectionIsRejected_data();
    void missingDirectionIsRejected();
    void sameLanguageIsRejected();
    void oversizedJobDoesNotLoadUncachedModels();
    void invalidChainDoesNotLoadUncachedModels_data();
    void invalidChainDoesNotLoadUncachedModels();
    void pivotJobsSettleToAtMostOneIdleModel();
    void explicitLoadsCannotConstructAThirdModel();
    void invalidModelEntryIsRejected();
    void duplicateDirectoryIsRejected();
    void reversedDirectionIsRejected();
    void pivotStagesOutOfOrderRejected();
    void incompatiblePivotStagesRejected();
    void failedSecondLoadIsNotPublished();
    void oversizedRecordIsRejected();
    void oversizedMetadataResultIsBounded();
    void oversizedMetadataProbeIsBounded();
    void expandedOutputIsRejected();
    void escapedOutputIsRejectedByHeaderBudget();
    void cancelBeforeModelLoadingStops();
    void cancelBetweenPivotStagesStops();
    void chunksSplitAtParagraphBreaks();
    void chunksAreCappedAtTwoThousandChars();
    void chunkSplitsAtSentenceBeforeTheLimit();
    void chunkAvoidsSplittingAWordAcrossTheLimit();
    void cancelBetweenChunksStopsTranslation();
    void cancelBeforeWorkReturnsCancelled();
    void inputAtCapIsAccepted();
    void inputOverCapIsRejected();
    void runWithoutModelsIsModelMissing();
    void unloadForgetsLoadedModels();
};

void BergamotBackendTest::helloReportsTranslationCapability()
{
    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject hello = backend.hello();
    QCOMPARE(hello.value(QStringLiteral("protocol")).toInt(), 1);
    QCOMPARE(hello.value(QStringLiteral("engine")).toString(),
             QStringLiteral("bergamot"));
    const QJsonArray capabilities =
        hello.value(QStringLiteral("capabilities")).toArray();
    QCOMPARE(capabilities.size(), 1);
    QCOMPARE(capabilities.first().toString(), QStringLiteral("translation"));
    const QJsonArray formats =
        hello.value(QStringLiteral("modelFormats")).toArray();
    QCOMPARE(formats.size(), 1);
    QCOMPARE(formats.first().toString(), QStringLiteral("bergamot"));
}

void BergamotBackendTest::probeAcceptsCompleteModelDir()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("ende"));
    QVERIFY(writeModel(dir, QStringLiteral("de-en"), QStringLiteral("de"),
                       QStringLiteral("en")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("format")).toString(),
             QStringLiteral("bergamot"));
    QCOMPARE(probe.value(QStringLiteral("languagePairs")).toArray().size(), 1);
    const QJsonArray pair =
        probe.value(QStringLiteral("languagePairs")).toArray().first().toArray();
    QCOMPARE(pair.at(0).toString(), QStringLiteral("de"));
    QCOMPARE(pair.at(1).toString(), QStringLiteral("en"));
}

void BergamotBackendTest::probeAndLoadSplitVocabularies()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("enja"));
    QVERIFY(writeModel(dir, QStringLiteral("en-ja"), QStringLiteral("en"), QStringLiteral("ja")));
    const QDir bundle(dir);
    QVERIFY(QFile::remove(bundle.filePath(QStringLiteral("vocab.enja.spm"))));
    const QString source = bundle.filePath(QStringLiteral("srcvocab.enja.spm"));
    const QString target = bundle.filePath(QStringLiteral("trgvocab.enja.spm"));
    QVERIFY(writeFile(source, QByteArrayLiteral("source vocabulary")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QVERIFY(!backend.probe(dir, Capability::Translation).value(QStringLiteral("ok")).toBool());
    QVERIFY(writeFile(target, QByteArrayLiteral("target vocabulary")));
    QVERIFY(backend.probe(dir, Capability::Translation).value(QStringLiteral("ok")).toBool());
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 1, &error), qPrintable(error));
    backend.unload();
    QVERIFY(QFile::remove(source));
    QVERIFY(!backend.probe(dir, Capability::Translation).value(QStringLiteral("ok")).toBool());
}

void BergamotBackendTest::probeRejectsIncompleteModelDir_data()
{
    QTest::addColumn<QString>("missing");
    QTest::newRow("model") << QStringLiteral("model.ltde.intgemm.bin");
    QTest::newRow("vocab") << QStringLiteral("vocab.ltde.spm");
    QTest::newRow("shortlist") << QStringLiteral("lex.ltde.s2t.bin");
}

void BergamotBackendTest::probeRejectsIncompleteModelDir()
{
    QFETCH(QString, missing);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("ltde"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));
    QVERIFY(QFile::remove(dir + QLatin1Char('/') + missing));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::probeRejectsModelWithoutManifest()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("nomanifest"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));
    QVERIFY(QFile::remove(dir + QStringLiteral("/model.json")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::probeRejectsModelWithEmptyPairs()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("emptypairs"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));
    const QJsonObject record{
        {QStringLiteral("id"), QStringLiteral("lt-de")},
        {QStringLiteral("languages"), QJsonArray{QStringLiteral("lt"),
                                                 QStringLiteral("de")}},
        {QStringLiteral("languagePairs"), QJsonArray{}}};
    QVERIFY(writeFile(dir + QStringLiteral("/model.json"),
                      QJsonDocument(record).toJson()));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::probeRejectsWhitespacePairEndpoints()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("whitespace"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));
    const QJsonObject record{
        {QStringLiteral("id"), QStringLiteral("lt-de")},
        {QStringLiteral("languages"), QJsonArray{QStringLiteral("lt"),
                                                 QStringLiteral("de")}},
        {QStringLiteral("languagePairs"),
         QJsonArray{QJsonArray{QStringLiteral("   "), QStringLiteral("de")}}}};
    QVERIFY(writeFile(dir + QStringLiteral("/model.json"),
                      QJsonDocument(record).toJson()));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::probeRejectsEquivalentPairEndpoints()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("equivalent"));
    QVERIFY(writeModel(dir, QStringLiteral("de-de"), QStringLiteral("de"),
                       QStringLiteral("de")));
    const QJsonObject record{
        {QStringLiteral("id"), QStringLiteral("de-de")},
        {QStringLiteral("languages"), QJsonArray{QStringLiteral("de")}},
        {QStringLiteral("languagePairs"),
         QJsonArray{QJsonArray{QStringLiteral("de"), QStringLiteral("DE")}}}};
    QVERIFY(writeFile(dir + QStringLiteral("/model.json"),
                      QJsonDocument(record).toJson()));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::probeReadsPairsFromTheRecordNotTheDirectoryName()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("ende"));
    QVERIFY(writeModel(dir, QStringLiteral("fr-it"), QStringLiteral("fr"),
                       QStringLiteral("it")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(probe.value(QStringLiteral("ok")).toBool());
    const QJsonArray pair =
        probe.value(QStringLiteral("languagePairs")).toArray().first().toArray();
    QCOMPARE(pair.at(0).toString(), QStringLiteral("fr"));
    QCOMPARE(pair.at(1).toString(), QStringLiteral("it"));
}

void BergamotBackendTest::directModelTranslates()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));
    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("de:hello"));
    QCOMPARE(result.language, QStringLiteral("de"));
    QCOMPARE(result.modelId, QStringLiteral("lt-de"));
    QCOMPARE(result.engineId, QStringLiteral("bergamot"));
    QCOMPARE(result.engineVersion, QStringLiteral("fake-1"));
    QCOMPARE(state->loadedPaths(), QStringList{dir});
}

void BergamotBackendTest::pivotUsesTheLoadedModelsInOrder()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(toEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(fromEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("de:en:hello"));
    QCOMPARE(result.language, QStringLiteral("de"));
    QCOMPARE(result.modelId, QStringLiteral("en-de"));
    QCOMPARE(state->loadedPaths(), (QStringList{toEnglish, fromEnglish}));
    QCOMPARE(state->translatedTexts(),
             (QStringList{QStringLiteral("hello"), QStringLiteral("en:hello")}));
}

void BergamotBackendTest::explicitPivotSelectionSurvivesSettledJobs()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(toEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(fromEnglish, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{false};
    for (int run = 0; run < 2; ++run) {
        const JobResult result = runText(
            backend, QStringLiteral("hello"), cancelled,
            direction(QStringLiteral("lt"), QStringLiteral("de")));
        QCOMPARE(result.error, ErrorCode::None);
        QCOMPARE(result.text, QStringLiteral("de:en:hello"));
        QCOMPARE(state->peakInstances(), 2);
        QVERIFY(state->liveInstances() <= 1);
    }
}

void BergamotBackendTest::perRunPivotSelectionSurvivesSettledJobs()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult first = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({toEnglish, fromEnglish}, QStringLiteral("lt"),
                   QStringLiteral("de")));
    QCOMPARE(first.error, ErrorCode::None);
    QCOMPARE(first.text, QStringLiteral("de:en:hello"));
    QCOMPARE(state->peakInstances(), 2);
    QVERIFY(state->liveInstances() <= 1);

    const JobResult second = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));
    QCOMPARE(second.error, ErrorCode::None);
    QCOMPARE(second.text, QStringLiteral("de:en:hello"));
    QCOMPARE(state->peakInstances(), 2);
    QVERIFY(state->liveInstances() <= 1);
}

void BergamotBackendTest::paramsModelsLoadInOrder()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QJsonObject params;
    params.insert(QStringLiteral("models"),
                  QJsonArray::fromStringList({toEnglish, fromEnglish}));
    params.insert(QStringLiteral("source"), QStringLiteral("lt"));
    params.insert(QStringLiteral("target"), QStringLiteral("de"));
    std::atomic_bool cancelled{false};
    const JobResult result =
        runText(backend, QStringLiteral("hello"), cancelled, params);

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.text, QStringLiteral("de:en:hello"));
    QCOMPARE(state->loadedPaths(), (QStringList{toEnglish, fromEnglish}));
    const QJsonArray loaded =
        result.extra.value(QStringLiteral("models")).toArray();
    QCOMPARE(loaded.size(), 2);
    QCOMPARE(loaded.at(0).toString(), toEnglish);
    QCOMPARE(loaded.at(1).toString(), fromEnglish);
}

void BergamotBackendTest::paramsMoreThanTwoModelsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QStringList dirs;
    for (int i = 0; i < 3; ++i) {
        const QString dir =
            temp.filePath(QStringLiteral("model%1").arg(i));
        QVERIFY(writeModel(dir, QStringLiteral("id%1").arg(i),
                           QStringLiteral("lt"), QStringLiteral("de")));
        dirs.append(dir);
    }

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QJsonObject params;
    params.insert(QStringLiteral("models"), QJsonArray::fromStringList(dirs));
    params.insert(QStringLiteral("source"), QStringLiteral("lt"));
    params.insert(QStringLiteral("target"), QStringLiteral("de"));
    std::atomic_bool cancelled{false};
    const JobResult result =
        runText(backend, QStringLiteral("hello"), cancelled, params);

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(state->loadedPaths().isEmpty());
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::missingDirectionIsRejected_data()
{
    QTest::addColumn<QString>("source");
    QTest::addColumn<QString>("target");
    QTest::addColumn<bool>("includeSource");
    QTest::addColumn<bool>("includeTarget");

    QTest::newRow("missing-source")
        << QString() << QStringLiteral("de") << false << true;
    QTest::newRow("missing-target")
        << QStringLiteral("lt") << QString() << true << false;
    QTest::newRow("blank-source")
        << QStringLiteral("   ") << QStringLiteral("de") << true << true;
    QTest::newRow("blank-target")
        << QStringLiteral("lt") << QStringLiteral("  ") << true << true;
    QTest::newRow("missing-both")
        << QString() << QString() << false << false;
}

void BergamotBackendTest::missingDirectionIsRejected()
{
    QFETCH(QString, source);
    QFETCH(QString, target);
    QFETCH(bool, includeSource);
    QFETCH(bool, includeTarget);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QJsonObject params;
    params.insert(QStringLiteral("models"), QJsonArray{dir});
    if (includeSource)
        params.insert(QStringLiteral("source"), source);
    if (includeTarget)
        params.insert(QStringLiteral("target"), target);
    std::atomic_bool cancelled{false};
    const JobResult result =
        runText(backend, QStringLiteral("hello"), cancelled, params);

    QCOMPARE(result.error, ErrorCode::UnsupportedFormat);
    QVERIFY(result.text.isEmpty());
    QVERIFY(state->loadedPaths().isEmpty());
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::sameLanguageIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir}, QStringLiteral("lt"), QStringLiteral("LT")));

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(result.text.isEmpty());
    QVERIFY(state->loadedPaths().isEmpty());
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::oversizedJobDoesNotLoadUncachedModels()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString cachedToEnglish = temp.filePath(QStringLiteral("cached-lt-en"));
    const QString cachedFromEnglish = temp.filePath(QStringLiteral("cached-en-de"));
    const QString uncached = temp.filePath(QStringLiteral("uncached-de-en"));
    QVERIFY(writeModel(cachedToEnglish, QStringLiteral("lt-en"),
                       QStringLiteral("lt"), QStringLiteral("en")));
    QVERIFY(writeModel(cachedFromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));
    QVERIFY(writeModel(uncached, QStringLiteral("de-en"),
                       QStringLiteral("de"), QStringLiteral("en")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(cachedToEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(cachedFromEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    const QStringList cached{cachedToEnglish, cachedFromEnglish};
    QCOMPARE(state->loadedPaths(), cached);

    std::atomic_bool cancelled{false};
    const JobResult oversized = runText(
        backend, QString(20001, QLatin1Char('a')), cancelled,
        parameters({uncached}, QStringLiteral("de"), QStringLiteral("en")));

    QCOMPARE(oversized.error, ErrorCode::InputTooLarge);
    QCOMPARE(state->loadedPaths(), cached);
    QVERIFY(state->translatedTexts().isEmpty());

    const JobResult stillCached = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));
    QCOMPARE(stillCached.error, ErrorCode::None);
    QCOMPARE(stillCached.text, QStringLiteral("de:en:hello"));
}

void BergamotBackendTest::invalidChainDoesNotLoadUncachedModels_data()
{
    QTest::addColumn<QString>("firstSource");
    QTest::addColumn<QString>("firstTarget");
    QTest::addColumn<QString>("secondSource");
    QTest::addColumn<QString>("secondTarget");
    QTest::addColumn<bool>("reversedOrder");

    QTest::newRow("reversed-chain")
        << QStringLiteral("lt") << QStringLiteral("en")
        << QStringLiteral("en") << QStringLiteral("de") << true;
    QTest::newRow("incompatible-chain")
        << QStringLiteral("lt") << QStringLiteral("en")
        << QStringLiteral("fr") << QStringLiteral("de") << false;
}

void BergamotBackendTest::invalidChainDoesNotLoadUncachedModels()
{
    QFETCH(QString, firstSource);
    QFETCH(QString, firstTarget);
    QFETCH(QString, secondSource);
    QFETCH(QString, secondTarget);
    QFETCH(bool, reversedOrder);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString cachedToEnglish = temp.filePath(QStringLiteral("cached-lt-en"));
    const QString cachedFromEnglish = temp.filePath(QStringLiteral("cached-en-de"));
    const QString first = temp.filePath(QStringLiteral("first"));
    const QString second = temp.filePath(QStringLiteral("second"));
    QVERIFY(writeModel(cachedToEnglish, QStringLiteral("lt-en"),
                       QStringLiteral("lt"), QStringLiteral("en")));
    QVERIFY(writeModel(cachedFromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));
    QVERIFY(writeModel(first, QStringLiteral("first"), firstSource,
                       firstTarget));
    QVERIFY(writeModel(second, QStringLiteral("second"), secondSource,
                       secondTarget));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(cachedToEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(cachedFromEnglish, Capability::Translation, 0, &error),
             qPrintable(error));
    const QStringList cached{cachedToEnglish, cachedFromEnglish};
    QCOMPARE(state->loadedPaths(), cached);

    const QStringList requested = reversedOrder
        ? QStringList{second, first}
        : QStringList{first, second};
    std::atomic_bool cancelled{false};
    const JobResult rejected = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters(requested, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(rejected.error, ErrorCode::ModelIncompatible);
    QCOMPARE(state->loadedPaths(), cached);
    QVERIFY(state->translatedTexts().isEmpty());

    const JobResult stillCached = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));
    QCOMPARE(stillCached.error, ErrorCode::None);
    QCOMPARE(stillCached.text, QStringLiteral("de:en:hello"));
}

void BergamotBackendTest::pivotJobsSettleToAtMostOneIdleModel()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString firstToEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString firstFromEnglish = temp.filePath(QStringLiteral("en-de"));
    const QString secondToEnglish = temp.filePath(QStringLiteral("fr-en"));
    const QString secondFromEnglish = temp.filePath(QStringLiteral("en-it"));
    QVERIFY(writeModel(firstToEnglish, QStringLiteral("lt-en"),
                       QStringLiteral("lt"), QStringLiteral("en")));
    QVERIFY(writeModel(firstFromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));
    QVERIFY(writeModel(secondToEnglish, QStringLiteral("fr-en"),
                       QStringLiteral("fr"), QStringLiteral("en")));
    QVERIFY(writeModel(secondFromEnglish, QStringLiteral("en-it"),
                       QStringLiteral("en"), QStringLiteral("it")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult first = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({firstToEnglish, firstFromEnglish}, QStringLiteral("lt"),
                   QStringLiteral("de")));
    QCOMPARE(first.error, ErrorCode::None);
    QCOMPARE(first.text, QStringLiteral("de:en:hello"));
    QCOMPARE(state->peakInstances(), 2);
    QVERIFY(state->liveInstances() <= 1);

    const JobResult second = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({secondToEnglish, secondFromEnglish}, QStringLiteral("fr"),
                   QStringLiteral("it")));
    QCOMPARE(second.error, ErrorCode::None);
    QCOMPARE(second.text, QStringLiteral("it:en:hello"));
    QCOMPARE(state->peakInstances(), 2);
    QVERIFY(state->liveInstances() <= 1);
}

void BergamotBackendTest::explicitLoadsCannotConstructAThirdModel()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString first = temp.filePath(QStringLiteral("first"));
    const QString second = temp.filePath(QStringLiteral("second"));
    const QString third = temp.filePath(QStringLiteral("third"));
    QVERIFY(writeModel(first, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(second, QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de")));
    QVERIFY(writeModel(third, QStringLiteral("fr-it"), QStringLiteral("fr"),
                       QStringLiteral("it")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QString error;
    QVERIFY2(backend.load(first, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(second, Capability::Translation, 0, &error),
             qPrintable(error));
    QVERIFY2(backend.load(third, Capability::Translation, 0, &error),
             qPrintable(error));

    QCOMPARE(state->peakInstances(), 2);
    QVERIFY(state->liveInstances() <= 2);
}

void BergamotBackendTest::invalidModelEntryIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    QJsonObject params;
    QJsonArray models;
    models.append(dir);
    models.append(42);
    params.insert(QStringLiteral("models"), models);
    std::atomic_bool cancelled{false};
    const JobResult result =
        runText(backend, QStringLiteral("hello"), cancelled, params);

    QCOMPARE(result.error, ErrorCode::UnsupportedFormat);
    QVERIFY(state->loadedPaths().isEmpty());
}

void BergamotBackendTest::duplicateDirectoryIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir, dir}, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(state->loadedPaths().isEmpty());
}

void BergamotBackendTest::reversedDirectionIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(dir, QStringLiteral("en-de"), QStringLiteral("en"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir}, QStringLiteral("de"), QStringLiteral("en")));

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::pivotStagesOutOfOrderRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({fromEnglish, toEnglish}, QStringLiteral("lt"),
                   QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::incompatiblePivotStagesRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString unrelated = temp.filePath(QStringLiteral("fr-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(unrelated, QStringLiteral("fr-de"),
                       QStringLiteral("fr"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({toEnglish, unrelated}, QStringLiteral("lt"),
                   QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::ModelIncompatible);
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::failedSecondLoadIsNotPublished()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    state->failLoadPath = fromEnglish;
    state->failLoadCount = 1;
    const QJsonObject params =
        parameters({toEnglish, fromEnglish}, QStringLiteral("lt"),
                   QStringLiteral("de"));
    std::atomic_bool cancelled{false};
    const JobResult failed =
        runText(backend, QStringLiteral("hello"), cancelled, params);
    QCOMPARE(failed.error, ErrorCode::EngineFailed);

    const JobResult unpublished = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));
    QCOMPARE(unpublished.error, ErrorCode::ModelMissing);
    QVERIFY(state->translatedTexts().isEmpty());

    const JobResult retried =
        runText(backend, QStringLiteral("hello"), cancelled, params);
    QCOMPARE(retried.error, ErrorCode::None);
    QCOMPARE(retried.text, QStringLiteral("de:en:hello"));
    QCOMPARE(state->translatedTexts(),
             (QStringList{QStringLiteral("hello"), QStringLiteral("en:hello")}));
}

void BergamotBackendTest::oversizedRecordIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));
    QVERIFY(writeFile(dir + QStringLiteral("/model.json"),
                      QByteArray(300 * 1024, 'x')));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::oversizedMetadataResultIsBounded()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    const QString hugeId = QString(100000, QLatin1Char('m'));
    QVERIFY(writeModel(dir, hugeId, QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hi"), cancelled,
        parameters({dir}, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::InputTooLarge);
    QVERIFY(result.text.isEmpty());
    QVERIFY(result.modelId.isEmpty());
    QVERIFY(result.extra.isEmpty());
    const QByteArray frame = resultFrame(result);
    QVERIFY(!frame.isEmpty());
    FrameReader reader;
    reader.feed(frame);
    const auto parsed = reader.next();
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("input_too_large"));
    QVERIFY(parsed->header.value(QStringLiteral("text")).toString().isEmpty());
}

void BergamotBackendTest::oversizedMetadataProbeIsBounded()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    const QString hugeId = QString(100000, QLatin1Char('m'));
    QVERIFY(writeModel(dir, hugeId, QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    const QJsonObject probe = backend.probe(dir, Capability::Translation);
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
    const QByteArray frame = encodeFrame(probe);
    QVERIFY(!frame.isEmpty());
    FrameReader reader;
    reader.feed(frame);
    const auto parsed = reader.next();
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotBackendTest::expandedOutputIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    state->expansion = QString(50000, QLatin1Char('x'));
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir}, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::InputTooLarge);
    QVERIFY(result.text.isEmpty());
    const QByteArray frame = resultFrame(result);
    QVERIFY(!frame.isEmpty());
    FrameReader reader;
    reader.feed(frame);
    const auto parsed = reader.next();
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("input_too_large"));
    QVERIFY(parsed->header.value(QStringLiteral("text")).toString().isEmpty());
}

void BergamotBackendTest::escapedOutputIsRejectedByHeaderBudget()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    state->expansion = QString(12000, QChar(0x0001));
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir}, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::InputTooLarge);
    QVERIFY(result.text.isEmpty());
    const QByteArray frame = resultFrame(result);
    QVERIFY(!frame.isEmpty());
    FrameReader reader;
    reader.feed(frame);
    const auto parsed = reader.next();
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->header.value(QStringLiteral("error")).toString(),
             QStringLiteral("input_too_large"));
}

void BergamotBackendTest::cancelBeforeModelLoadingStops()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{true};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({dir}, QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(state->loadedPaths().isEmpty());
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::cancelBetweenPivotStagesStops()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = temp.filePath(QStringLiteral("lt-en"));
    const QString fromEnglish = temp.filePath(QStringLiteral("en-de"));
    QVERIFY(writeModel(toEnglish, QStringLiteral("lt-en"), QStringLiteral("lt"),
                       QStringLiteral("en")));
    QVERIFY(writeModel(fromEnglish, QStringLiteral("en-de"),
                       QStringLiteral("en"), QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    state->cancelAfter = &cancelled;
    state->cancelAfterCall = 1;
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        parameters({toEnglish, fromEnglish}, QStringLiteral("lt"),
                   QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::Cancelled);
    QCOMPARE(state->translatedTexts(), QStringList{QStringLiteral("hello")});
}

void BergamotBackendTest::chunksSplitAtParagraphBreaks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("one\n\ntwo\n\nthree"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(state->translatedTexts(),
             (QStringList{QStringLiteral("one"), QStringLiteral("two"),
                          QStringLiteral("three")}));
    QCOMPARE(result.text,
             QStringLiteral("de:one\n\nde:two\n\nde:three"));
    QCOMPARE(result.extra.value(QStringLiteral("chunks")).toInt(), 3);
}

void BergamotBackendTest::chunksAreCappedAtTwoThousandChars()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    const QString text = QString(2500, QLatin1Char('a'))
        + QStringLiteral("\n\nb");
    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, text, cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    const QStringList texts = state->translatedTexts();
    QCOMPARE(texts.size(), 3);
    QCOMPARE(texts.at(0).size(), 2000);
    QCOMPARE(texts.at(1).size(), 500);
    QCOMPARE(texts.at(2), QStringLiteral("b"));
    QCOMPARE(result.extra.value(QStringLiteral("chunks")).toInt(), 3);
}

void BergamotBackendTest::chunkSplitsAtSentenceBeforeTheLimit()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    const QString first = QString(1990, QLatin1Char('a')) + QLatin1Char('.');
    const QString second = QLatin1Char(' ') + QString(100, QLatin1Char('b'));
    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, first + second, cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(state->translatedTexts(), (QStringList{first, second}));
    QCOMPARE(result.text, QStringLiteral("de:") + first + QStringLiteral("de:")
                            + second);
    QCOMPARE(result.extra.value(QStringLiteral("chunks")).toInt(), 2);
}

void BergamotBackendTest::chunkAvoidsSplittingAWordAcrossTheLimit()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    const QString prefix = QString(1995, QLatin1Char('a'));
    const QString word = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, prefix + QLatin1Char(' ') + word, cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(state->translatedTexts(),
             (QStringList{prefix + QLatin1Char(' '), word}));
    QCOMPARE(result.text, QStringLiteral("de:") + prefix + QStringLiteral(" ")
                            + QStringLiteral("de:") + word);
    QCOMPARE(result.extra.value(QStringLiteral("chunks")).toInt(), 2);
}

void BergamotBackendTest::cancelBetweenChunksStopsTranslation()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{false};
    state->cancelAfter = &cancelled;
    state->cancelAfterCall = 1;
    const JobResult result = runText(
        backend, QStringLiteral("one\n\ntwo\n\nthree"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(result.text.isEmpty());
    QCOMPARE(state->translatedTexts(), QStringList{QStringLiteral("one")});
}

void BergamotBackendTest::cancelBeforeWorkReturnsCancelled()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{true};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::Cancelled);
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::inputAtCapIsAccepted()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QString(20000, QLatin1Char('a')), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::None);
    QCOMPARE(result.extra.value(QStringLiteral("chunks")).toInt(), 10);
    QCOMPARE(state->translatedTexts().size(), 10);
}

void BergamotBackendTest::inputOverCapIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QString(20001, QLatin1Char('a')), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::InputTooLarge);
    QVERIFY(result.text.isEmpty());
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::runWithoutModelsIsModelMissing()
{
    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::ModelMissing);
    QVERIFY(state->translatedTexts().isEmpty());
}

void BergamotBackendTest::unloadForgetsLoadedModels()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.filePath(QStringLiteral("direct"));
    QVERIFY(writeModel(dir, QStringLiteral("lt-de"), QStringLiteral("lt"),
                       QStringLiteral("de")));

    const auto state = std::make_shared<FakeState>();
    BergamotBackend backend([state] {
        return std::make_unique<FakeTranslationEngine>(state);
    });
    QString error;
    QVERIFY2(backend.load(dir, Capability::Translation, 0, &error),
             qPrintable(error));
    backend.unload();

    std::atomic_bool cancelled{false};
    const JobResult result = runText(
        backend, QStringLiteral("hello"), cancelled,
        direction(QStringLiteral("lt"), QStringLiteral("de")));

    QCOMPARE(result.error, ErrorCode::ModelMissing);
    QVERIFY(state->translatedTexts().isEmpty());
}

QTEST_GUILESS_MAIN(BergamotBackendTest)
#include "BergamotBackendTest.moc"
