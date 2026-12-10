#include "ai/runtimes/bergamot/BergamotBackend.h"
#include "ai/runtimes/bergamot/TranslationEngine.h"

#include "ai/runtime/AiFrame.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <functional>
#include <memory>
#include <optional>

using lightning::ai::runtime::FrameReader;
using lightning::ai::runtime::encodeFrame;

namespace lightning::ai::bergamot {
std::unique_ptr<TranslationEngine> createBergamotEngine();
}

namespace {

QString configName(const QString &modelDir)
{
    const QStringList names = QDir(modelDir).entryList(
        {QStringLiteral("config*.yml")}, QDir::Files, QDir::Name);
    return names.isEmpty() ? QString() : names.first();
}

QString modelName(const QString &modelDir)
{
    const QStringList names = QDir(modelDir).entryList(
        {QStringLiteral("model*.bin")}, QDir::Files, QDir::Name);
    return names.isEmpty() ? QString() : names.first();
}

QString testModelDir()
{
    const QString root = qEnvironmentVariable("LIGHTNING_BERGAMOT_MODEL_DIR");
    if (root.isEmpty())
        return {};
    const QDir base(root);
    if (!configName(root).isEmpty())
        return root;
    const QStringList entries =
        base.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &entry : entries) {
        const QString candidate = base.filePath(entry);
        if (!configName(candidate).isEmpty())
            return candidate;
    }
    return {};
}

bool writeRecord(const QString &dir, const QString &id, const QString &source,
                 const QString &target)
{
    const QJsonObject record{
        {QStringLiteral("id"), id},
        {QStringLiteral("format"), QStringLiteral("bergamot")},
        {QStringLiteral("languages"), QJsonArray{source, target}},
        {QStringLiteral("languagePairs"),
         QJsonArray{QJsonArray{source, target}}},
        {QStringLiteral("capabilities"),
         QJsonArray{QStringLiteral("translation")}}};
    QFile file(dir + QStringLiteral("/model.json"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(QJsonDocument(record).toJson()) > 0;
}

QString buildModel(const QString &root, const QString &name,
                   const QString &source, const QString &target,
                   const QStringList &skip = {},
                   const QByteArray &corruptModel = {},
                   const QByteArray &configOverride = {})
{
    const QString real = testModelDir();
    if (real.isEmpty())
        return {};
    const QString dir = root + QLatin1Char('/') + name;
    if (!QDir().mkpath(dir))
        return {};

    const QString configFile = configName(real);
    const QFileInfoList files =
        QDir(real).entryInfoList(QDir::Files, QDir::Name);
    for (const QFileInfo &file : files) {
        const QString fileName = file.fileName();
        if (fileName == QLatin1String("model.json") || skip.contains(fileName))
            continue;
        const QString target = dir + QLatin1Char('/') + fileName;
        // A copied config keeps relative model paths inside this temp dir; a
        // symlink would resolve them against the pinned store directory.
        if (fileName == configFile) {
            if (!QFile::copy(file.absoluteFilePath(), target))
                return {};
            continue;
        }
        if (!QFile::link(file.absoluteFilePath(), target))
            return {};
    }

    if (!configOverride.isEmpty() && !configFile.isEmpty()) {
        QFile::remove(dir + QLatin1Char('/') + configFile);
        QFile file(dir + QLatin1Char('/') + configFile);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
            || file.write(configOverride) != configOverride.size())
            return {};
    }

    if (!corruptModel.isEmpty()) {
        const QString modelFile = modelName(dir);
        if (modelFile.isEmpty())
            return {};
        QFile::remove(dir + QLatin1Char('/') + modelFile);
        QFile file(dir + QLatin1Char('/') + modelFile);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
            || file.write(corruptModel) != corruptModel.size())
            return {};
    }

    if (!writeRecord(dir, name, source, target)) {
        return {};
    }
    return dir;
}

QJsonObject translationParams(const QStringList &models = {})
{
    QJsonObject params{
        {QStringLiteral("source"), QStringLiteral("fr")},
        {QStringLiteral("target"), QStringLiteral("en")}};
    if (!models.isEmpty())
        params.insert(QStringLiteral("models"), QJsonArray::fromStringList(models));
    return params;
}

class RuntimeClient
{
public:
    explicit RuntimeClient(QString program)
        : m_program(std::move(program))
    {
        m_process.setProcessChannelMode(QProcess::SeparateChannels);
        m_process.setStandardErrorFile(QProcess::nullDevice());
        m_process.setProgram(m_program);
    }

    ~RuntimeClient()
    {
        if (m_process.state() != QProcess::NotRunning) {
            m_process.kill();
            m_process.waitForFinished(2000);
        }
    }

    bool start()
    {
        m_process.start();
        return m_process.waitForStarted(15000);
    }

    void writeFrame(QJsonObject header, const QByteArray &payload = {})
    {
        unsetNoReply(header);
        m_process.write(encodeFrame(header, payload));
        m_process.waitForBytesWritten(2000);
    }

    QJsonObject request(QJsonObject header, const QByteArray &payload = {},
                        int timeoutMs = 120000)
    {
        const qint64 id = ++m_lastRequest;
        header.insert(QStringLiteral("re"), QJsonValue(double(id)));
        m_process.write(encodeFrame(header, payload));
        m_process.waitForBytesWritten(2000);
        const auto reply = waitFor(
            [id](const QJsonObject &object) {
                return object.value(QStringLiteral("re")).toInteger() == id;
            },
            timeoutMs);
        return reply.value_or(QJsonObject{});
    }

    QJsonObject run(qint64 job, const QJsonObject &params,
                    const QByteArray &payload, int timeoutMs = 120000)
    {
        QJsonObject header{
            {QStringLiteral("op"), QStringLiteral("run")},
            {QStringLiteral("capability"), QStringLiteral("translation")},
            {QStringLiteral("job"), QJsonValue(double(job))},
            {QStringLiteral("params"), params},
            {QStringLiteral("re"), QJsonValue(double(++m_lastRequest))}};
        m_process.write(encodeFrame(header, payload));
        m_process.waitForBytesWritten(2000);
        return waitFor(
                   [job](const QJsonObject &object) {
                       return object.value(QStringLiteral("job")).toInteger() == job
                           && object.contains(QStringLiteral("ok"));
                   },
                   timeoutMs)
            .value_or(QJsonObject{});
    }

    void cancel(qint64 job)
    {
        QJsonObject header{
            {QStringLiteral("op"), QStringLiteral("cancel")},
            {QStringLiteral("job"), QJsonValue(double(job))}};
        m_process.write(encodeFrame(header));
        m_process.waitForBytesWritten(2000);
    }

    std::optional<QJsonObject> waitFor(
        const std::function<bool(const QJsonObject &)> &predicate,
        int timeoutMs = 120000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            while (auto frame = m_reader.next()) {
                if (predicate(frame->header))
                    return frame->header;
            }
            if (m_process.state() == QProcess::NotRunning)
                break;
            m_process.waitForReadyRead(20);
            const QByteArray bytes = m_process.readAllStandardOutput();
            if (!bytes.isEmpty())
                m_reader.feed(bytes);
        }
        while (auto frame = m_reader.next()) {
            if (predicate(frame->header))
                return frame->header;
        }
        return std::nullopt;
    }

private:
    static void unsetNoReply(QJsonObject &header)
    {
        if (header.value(QStringLiteral("op")).toString() == QLatin1String("cancel"))
            header.remove(QStringLiteral("re"));
    }

    QString m_program;
    QProcess m_process;
    FrameReader m_reader;
    qint64 m_lastRequest = 0;
};

QString runtimePath()
{
    return QStringLiteral(AI_BERGAMOT_RUNTIME);
}

} // namespace

class BergamotRuntimeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void runtimeAdvertisesOnlyTranslation();
    void realPairTranslatesDirectly();
    void pivotRunsRealEngineStagesInOrder();
    void missingVocabIsRejectedWithoutOutput();
    void missingShortlistIsRejectedWithoutOutput();
    void missingConfigFailsTruthfully();
    void mismatchedArchitectureFailsTruthfully();
    void malformedModelFailsTruthfully();
    void cancellationReturnsCancelledWithoutText();
};

void BergamotRuntimeTest::runtimeAdvertisesOnlyTranslation()
{
    RuntimeClient client(runtimePath());
    QVERIFY2(client.start(), qPrintable(runtimePath()));
    const QJsonObject hello =
        client.request({{QStringLiteral("op"), QStringLiteral("hello")}});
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

void BergamotRuntimeTest::realPairTranslatesDirectly()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(temp.path(), QStringLiteral("fr-en"),
                                   QStringLiteral("fr"), QStringLiteral("en"));
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject probe = client.request(
        {{QStringLiteral("op"), QStringLiteral("probe")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(probe.value(QStringLiteral("ok")).toBool());
    const QJsonArray pairs =
        probe.value(QStringLiteral("languagePairs")).toArray();
    QCOMPARE(pairs.size(), 1);
    QCOMPARE(pairs.first().toArray().at(0).toString(), QStringLiteral("fr"));
    QCOMPARE(pairs.first().toArray().at(1).toString(), QStringLiteral("en"));

    const QJsonObject load = client.request(
        {{QStringLiteral("op"), QStringLiteral("load")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(load.value(QStringLiteral("ok")).toBool());

    const QJsonObject result = client.run(
        1, translationParams({dir}), QByteArrayLiteral("Bonjour"));
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(QString::fromUtf8(
                 QJsonDocument(result).toJson(QJsonDocument::Compact))));
    QCOMPARE(result.value(QStringLiteral("text")).toString(),
             QStringLiteral("Hello"));
    QCOMPARE(result.value(QStringLiteral("language")).toString(),
             QStringLiteral("en"));
    QCOMPARE(result.value(QStringLiteral("model")).toString(),
             QStringLiteral("fr-en"));
}

void BergamotRuntimeTest::pivotRunsRealEngineStagesInOrder()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString toEnglish = buildModel(
        temp.path(), QStringLiteral("fr-en"), QStringLiteral("fr"),
        QStringLiteral("en"));
    const QString fromEnglish = buildModel(
        temp.path(), QStringLiteral("en-de"), QStringLiteral("en"),
        QStringLiteral("de"));
    QVERIFY(!toEnglish.isEmpty());
    QVERIFY(!fromEnglish.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    QJsonObject params = translationParams({toEnglish, fromEnglish});
    params.insert(QStringLiteral("target"), QStringLiteral("de"));
    const QJsonObject result = client.run(
        2, params, QByteArrayLiteral("Bonjour"));
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(QString::fromUtf8(
                 QJsonDocument(result).toJson(QJsonDocument::Compact))));
    const QJsonArray loaded =
        result.value(QStringLiteral("extra"))
            .toObject()
            .value(QStringLiteral("models"))
            .toArray();
    QCOMPARE(loaded.size(), 2);
    QCOMPARE(loaded.at(0).toString(), toEnglish);
    QCOMPARE(loaded.at(1).toString(), fromEnglish);
    QCOMPARE(result.value(QStringLiteral("model")).toString(),
             QStringLiteral("en-de"));
    QVERIFY(!result.value(QStringLiteral("text")).toString().isEmpty());
}

void BergamotRuntimeTest::missingVocabIsRejectedWithoutOutput()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(
        temp.path(), QStringLiteral("fr-en"), QStringLiteral("fr"),
        QStringLiteral("en"), {QStringLiteral("vocab.fren.spm")});
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject probe = client.request(
        {{QStringLiteral("op"), QStringLiteral("probe")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(!probe.value(QStringLiteral("ok")).toBool());
    QCOMPARE(probe.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));

    const QJsonObject result =
        client.run(3, translationParams({dir}), QByteArrayLiteral("Bonjour"));
    QVERIFY(!result.value(QStringLiteral("ok")).toBool());
    QCOMPARE(result.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
    QVERIFY(result.value(QStringLiteral("text")).toString().isEmpty());
}

void BergamotRuntimeTest::missingShortlistIsRejectedWithoutOutput()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(
        temp.path(), QStringLiteral("fr-en"), QStringLiteral("fr"),
        QStringLiteral("en"), {QStringLiteral("lex.s2t.bin")});
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject result =
        client.run(4, translationParams({dir}), QByteArrayLiteral("Bonjour"));
    QVERIFY(!result.value(QStringLiteral("ok")).toBool());
    QCOMPARE(result.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
    QVERIFY(result.value(QStringLiteral("text")).toString().isEmpty());
}

void BergamotRuntimeTest::missingConfigFailsTruthfully()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(
        temp.path(), QStringLiteral("fr-en"), QStringLiteral("fr"),
        QStringLiteral("en"), {configName(testModelDir())});
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject load = client.request(
        {{QStringLiteral("op"), QStringLiteral("load")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(!load.value(QStringLiteral("ok")).toBool());
    QCOMPARE(load.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotRuntimeTest::mismatchedArchitectureFailsTruthfully()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray config =
        QByteArrayLiteral("relative-paths: true\n"
                          "models:\n"
                          "  - model.absent.bin\n"
                          "vocabs:\n"
                          "  - vocab.fren.spm\n"
                          "  - vocab.fren.spm\n"
                          "shortlist:\n"
                          "  - lex.s2t.bin\n"
                          "  - false\n"
                          "beam-size: 1\n");
    const QString dir = buildModel(
        temp.path(), QStringLiteral("fr-en"), QStringLiteral("fr"),
        QStringLiteral("en"), {}, {}, config);
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject load = client.request(
        {{QStringLiteral("op"), QStringLiteral("load")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(!load.value(QStringLiteral("ok")).toBool());
    QCOMPARE(load.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotRuntimeTest::malformedModelFailsTruthfully()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(temp.path(), QStringLiteral("fr-en"),
                                   QStringLiteral("fr"), QStringLiteral("en"));
    QVERIFY(!dir.isEmpty());
    const QString modelFile = modelName(dir);
    QVERIFY(!modelFile.isEmpty());
    QVERIFY(QFile::remove(dir + QLatin1Char('/') + modelFile));
    QFile truncated(dir + QLatin1Char('/') + modelFile);
    QVERIFY(truncated.open(QIODevice::WriteOnly | QIODevice::Truncate));
    truncated.close();

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject load = client.request(
        {{QStringLiteral("op"), QStringLiteral("load")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(!load.value(QStringLiteral("ok")).toBool());
    QCOMPARE(load.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));
}

void BergamotRuntimeTest::cancellationReturnsCancelledWithoutText()
{
    QVERIFY2(!testModelDir().isEmpty(),
             "LIGHTNING_BERGAMOT_MODEL_DIR must name the pinned fr-en model");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = buildModel(temp.path(), QStringLiteral("fr-en"),
                                   QStringLiteral("fr"), QStringLiteral("en"));
    QVERIFY(!dir.isEmpty());

    RuntimeClient client(runtimePath());
    QVERIFY(client.start());
    const QJsonObject load = client.request(
        {{QStringLiteral("op"), QStringLiteral("load")},
         {QStringLiteral("capability"), QStringLiteral("translation")},
         {QStringLiteral("modelPath"), dir}});
    QVERIFY(load.value(QStringLiteral("ok")).toBool());

    const QByteArray payload =
        QByteArray("Bonjour le monde. ").repeated(900);
    QJsonObject header{
        {QStringLiteral("op"), QStringLiteral("run")},
        {QStringLiteral("capability"), QStringLiteral("translation")},
        {QStringLiteral("job"), QJsonValue(double(5))},
        {QStringLiteral("params"), translationParams({dir})},
        {QStringLiteral("re"), QJsonValue(double(100))}};
    client.writeFrame(header, payload);
    client.cancel(5);

    const auto result = client.waitFor(
        [](const QJsonObject &object) {
            return object.value(QStringLiteral("job")).toInteger() == 5
                && object.contains(QStringLiteral("ok"));
        });
    QVERIFY(result.has_value());
    QVERIFY(!result->value(QStringLiteral("ok")).toBool());
    QCOMPARE(result->value(QStringLiteral("error")).toString(),
             QStringLiteral("cancelled"));
    QVERIFY(result->value(QStringLiteral("text")).toString().isEmpty());
}

QTEST_MAIN(BergamotRuntimeTest)
#include "BergamotRuntimeTest.moc"
