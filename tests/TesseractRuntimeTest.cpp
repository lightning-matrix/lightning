#include "ai/AiTypes.h"
#include "ai/runtimes/tesseract/TesseractBackend.h"
#include "ai/runtime/AiFrame.h"
#include "ai/runtime/RuntimeMain.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QPainter>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <thread>
#include <utility>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobResult;
using lightning::ai::tesseract::ImageGeometry;
using lightning::ai::tesseract::TesseractBackend;
using lightning::ai::tesseract::boundResult;
using lightning::ai::tesseract::kMaxSegmentBytes;
using lightning::ai::tesseract::kMaxSegments;
using lightning::ai::tesseract::kMaxTextBytes;
using lightning::ai::tesseract::validateGray8;

namespace {

const QString kRuntime = QString::fromUtf8(AI_TESSERACT_RUNTIME);
const QString kCatalog = QString::fromUtf8(LIGHTNING_AI_TEST_TESSERACT_CATALOG);
const QString kCommit = QStringLiteral("65727574dfcd264acbb0c3e07860e4e9e9b22185");
const QString kEngSha256 =
    QStringLiteral("7d4322bd2a7749724879683fc3912cb542f19906c83bcc1a52132556427170b2");
const QString kPinnedUrl =
    QStringLiteral("https://raw.githubusercontent.com/tesseract-ocr/tessdata_fast/")
    + kCommit + QLatin1Char('/');

QStringList g_messages;

void captureMessage(QtMsgType, const QMessageLogContext &, const QString &message)
{
    g_messages.append(message);
}

QString writeFile(const QTemporaryDir &directory, const QString &name,
                  const QByteArray &contents)
{
    const QString path = directory.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(contents);
    file.close();
    return path;
}

bool sendFrame(QProcess &process, const QJsonObject &header,
               const QByteArray &payload = {})
{
    const QByteArray frame = lightning::ai::runtime::encodeFrame(header, payload);
    if (frame.isEmpty())
        return false;
    process.write(frame);
    return process.waitForBytesWritten(5000);
}

QJsonObject readJsonFrame(QProcess &process, QByteArray *payloadOut = nullptr,
                          int timeoutMs = 15000)
{
    lightning::ai::runtime::FrameReader reader;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (process.bytesAvailable() > 0)
            reader.feed(process.readAllStandardOutput());
        else if (!process.waitForReadyRead(500)
                 && process.state() == QProcess::NotRunning) {
            break;
        }
        while (auto frame = reader.next()) {
            if (payloadOut)
                *payloadOut = frame->payload;
            return frame->header;
        }
    }
    return {};
}

bool waitForFinishedDraining(QProcess &process, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (process.state() != QProcess::NotRunning && timer.elapsed() < timeoutMs) {
        process.waitForReadyRead(50);
        process.readAllStandardOutput();
        process.readAllStandardError();
    }
    return process.state() == QProcess::NotRunning;
}

QJsonObject readResultFrame(QProcess &process, int timeoutMs = 30000)
{
    lightning::ai::runtime::FrameReader reader;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (process.bytesAvailable() > 0)
            reader.feed(process.readAllStandardOutput());
        else if (!process.waitForReadyRead(500)
                 && process.state() == QProcess::NotRunning) {
            break;
        }
        while (auto frame = reader.next()) {
            if (frame->header.contains(QStringLiteral("segments")))
                return frame->header;
        }
    }
    return {};
}

QString fileSha256(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file))
        return {};
    return QString::fromLatin1(hash.result().toHex());
}

QString findEngModel()
{
    const QString fromEnvironment = qEnvironmentVariable("LIGHTNING_AI_TEST_TESSDATA");
    if (!fromEnvironment.isEmpty() && QFileInfo(fromEnvironment).isFile()
        && fileSha256(fromEnvironment) == kEngSha256) {
        return QFileInfo(fromEnvironment).absoluteFilePath();
    }

    QStringList candidates;
    const QString executable = QStandardPaths::findExecutable(QStringLiteral("tesseract"));
    if (!executable.isEmpty()) {
        const QDir bin = QFileInfo(executable).absoluteDir();
        candidates.append(
            QDir::cleanPath(bin.filePath(QStringLiteral("../share/tessdata/eng.traineddata"))));
    }
    candidates.append({
        QStringLiteral("/usr/share/tesseract-ocr/5/tessdata/eng.traineddata"),
        QStringLiteral("/usr/share/tesseract-ocr/4.00/tessdata/eng.traineddata"),
        QStringLiteral("/usr/share/tessdata/eng.traineddata"),
        QStringLiteral("/usr/local/share/tessdata/eng.traineddata"),
    });
    for (const QString &candidate : candidates) {
        if (QFileInfo(candidate).isFile() && fileSha256(candidate) == kEngSha256)
            return candidate;
    }
    return {};
}

QImage textImage(const QString &text)
{
    QImage canvas(1400, 320, QImage::Format_RGB32);
    canvas.fill(Qt::white);
    QPainter painter(&canvas);
    painter.setRenderHint(QPainter::TextAntialiasing, false);
    QFont font;
    font.setPixelSize(120);
    font.setWeight(QFont::Bold);
    painter.setFont(font);
    painter.setPen(Qt::black);
    painter.drawText(canvas.rect(), Qt::AlignCenter, text);
    painter.end();
    return canvas.convertToFormat(QImage::Format_Grayscale8);
}

QByteArray gray8Payload(const QImage &image)
{
    return QByteArray(reinterpret_cast<const char *>(image.constBits()),
                      image.sizeInBytes());
}
QImage noiseImage(int width, int height)
{
    QImage image(width, height, QImage::Format_Grayscale8);
    quint32 state = 0x12345678;
    for (int y = 0; y < image.height(); ++y) {
        uchar *line = image.scanLine(y);
        for (int x = 0; x < image.bytesPerLine(); ++x) {
            state = state * 1664525u + 1013904223u;
            line[x] = uchar(state >> 24);
        }
    }
    return image;
}

QJsonObject gray8Info(const QImage &image)
{
    return {{QStringLiteral("kind"), QStringLiteral("gray8")},
            {QStringLiteral("width"), image.width()},
            {QStringLiteral("height"), image.height()},
            {QStringLiteral("stride"), image.bytesPerLine()}};
}

} // namespace

class TesseractRuntimeTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void helloReportsOcrAndTessdata();
    void probeRejectsGarbageModelData();
    void probeRejectsMissingModel();
    void loadRejectsMissingModel();
    void rejectsInvalidGray8_data();
    void rejectsInvalidGray8();
    void acceptsValidGray8();
    void boundsTextAndSegments();
    void loadSetRejectsInvalidSelections();
    void loadProtocolRejectsInvalidSelections();
    void resultHeaderFitsFrameBudget();
    void loadSetReplacesTheWholeSelection();
    void loadSetFailureKeepsThePreviousSelection();
    void shutdownDuringWorkCleansModelStaging();
    void forcedStopLeavesOnlyParentOwnedStaging();
    void tempDirectoryCleanedAfterFailedLoad();
    void recognisesLightning42();
    void cancellationStopsLargeImage();
    void diagnosticsContainNoRecognisedText();
    void catalogPinsVerifiedTessdata();
};

void TesseractRuntimeTest::initTestCase()
{
    QVERIFY2(QFileInfo::exists(kRuntime), qPrintable(kRuntime));
    QVERIFY2(QFileInfo::exists(kCatalog), qPrintable(kCatalog));
}

void TesseractRuntimeTest::helloReportsOcrAndTessdata()
{
    QProcess process;
    process.setProgram(kRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    QVERIFY(sendFrame(process, QJsonObject{{QStringLiteral("op"),
                                            QStringLiteral("hello")}}));
    const QJsonObject hello = readJsonFrame(process);
    QCOMPARE(hello.value(QStringLiteral("protocol")).toInt(), 1);
    QCOMPARE(hello.value(QStringLiteral("engine")).toString(),
             QStringLiteral("tesseract"));
    const QJsonArray capabilities =
        hello.value(QStringLiteral("capabilities")).toArray();
    QCOMPARE(capabilities.size(), 1);
    QCOMPARE(capabilities.at(0).toString(), QStringLiteral("ocr"));
    const QJsonArray formats = hello.value(QStringLiteral("modelFormats")).toArray();
    QVERIFY(formats.contains(QStringLiteral("tessdata")));

    QVERIFY(sendFrame(process, QJsonObject{{QStringLiteral("op"),
                                            QStringLiteral("shutdown")}}));
    QVERIFY(process.waitForFinished(10000));
}

void TesseractRuntimeTest::probeRejectsGarbageModelData()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString model =
        writeFile(directory, QStringLiteral("garbage.traineddata"),
                  QByteArrayLiteral("not a tesseract model"));
    QVERIFY(!model.isEmpty());

    TesseractBackend backend;
    const QJsonObject reply = backend.probe(model, Capability::Ocr);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_incompatible"));

    const QJsonObject wrongCapability = backend.probe(model, Capability::Translation);
    QCOMPARE(wrongCapability.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(wrongCapability.value(QStringLiteral("error")).toString(),
             QStringLiteral("unsupported_format"));
}

void TesseractRuntimeTest::probeRejectsMissingModel()
{
    TesseractBackend backend;
    const QJsonObject empty = backend.probe(QString(), Capability::Ocr);
    QCOMPARE(empty.value(QStringLiteral("ok")).toBool(), false);

    const QJsonObject missing = backend.probe(
        QStringLiteral("/nonexistent/lightning-ai-test/eng.traineddata"),
        Capability::Ocr);
    QCOMPARE(missing.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(missing.value(QStringLiteral("error")).toString(),
             QStringLiteral("model_missing"));
}

void TesseractRuntimeTest::loadRejectsMissingModel()
{
    TesseractBackend backend;
    QString error;
    QVERIFY(!backend.load(QStringLiteral("/nonexistent/eng.traineddata"),
                          Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("model_missing"));
    QVERIFY(backend.modelDirectoryForTest().isEmpty());
}

void TesseractRuntimeTest::rejectsInvalidGray8_data()
{
    QTest::addColumn<QJsonObject>("info");
    QTest::addColumn<int>("payloadSize");

    const QJsonObject base{{QStringLiteral("kind"), QStringLiteral("gray8")},
                           {QStringLiteral("width"), 100},
                           {QStringLiteral("height"), 100},
                           {QStringLiteral("stride"), 100}};

    QJsonObject value = base;
    value.insert(QStringLiteral("kind"), QStringLiteral("rgba8"));
    QTest::newRow("wrong kind") << value << 10000;

    value = base;
    value.insert(QStringLiteral("width"), 0);
    QTest::newRow("zero width") << value << 10000;

    value = base;
    value.insert(QStringLiteral("height"), -1);
    QTest::newRow("negative height") << value << 10000;

    value = base;
    value.insert(QStringLiteral("stride"), 0);
    QTest::newRow("zero stride") << value << 10000;

    value = base;
    value.insert(QStringLiteral("stride"), 99);
    QTest::newRow("stride below width") << value << 10000;

    value = base;
    value.insert(QStringLiteral("width"), 6001);
    value.insert(QStringLiteral("stride"), 6001);
    QTest::newRow("width over limit") << value << 6001 * 100;

    value = base;
    value.insert(QStringLiteral("height"), 6001);
    QTest::newRow("height over limit") << value << 100 * 6001;

    value = base;
    value.insert(QStringLiteral("width"), 6000);
    value.insert(QStringLiteral("height"), 6000);
    value.insert(QStringLiteral("stride"), 24000);
    QTest::newRow("stride times height over budget") << value << 6000 * 24000;

    value = base;
    value.insert(QStringLiteral("width"), 2147483647);
    value.insert(QStringLiteral("height"), 2147483647);
    value.insert(QStringLiteral("stride"), 2147483647);
    QTest::newRow("overflowing dimensions") << value << 1000;

    value = base;
    value.insert(QStringLiteral("width"), QStringLiteral("100"));
    QTest::newRow("non-numeric width") << value << 10000;

    QTest::newRow("short payload") << base << 9999;
}

void TesseractRuntimeTest::rejectsInvalidGray8()
{
    QFETCH(QJsonObject, info);
    QFETCH(int, payloadSize);

    const auto geometry = validateGray8(info, payloadSize);
    QVERIFY(!geometry.has_value());
}

void TesseractRuntimeTest::acceptsValidGray8()
{
    const QJsonObject info{{QStringLiteral("kind"), QStringLiteral("gray8")},
                           {QStringLiteral("width"), 100},
                           {QStringLiteral("height"), 50},
                           {QStringLiteral("stride"), 104}};
    const auto geometry = validateGray8(info, 104 * 50);
    QVERIFY(geometry.has_value());
    QCOMPARE(geometry->width, 100);
    QCOMPARE(geometry->height, 50);
    QCOMPARE(geometry->stride, 104);
}

void TesseractRuntimeTest::boundsTextAndSegments()
{
    JobResult result;
    result.text = QString(kMaxTextBytes + 100, QLatin1Char('a'));
    result.segments.reserve(kMaxSegments + 5);
    for (int index = 0; index < kMaxSegments + 5; ++index) {
        lightning::ai::Segment segment;
        segment.text = QString(kMaxSegmentBytes + 10, QLatin1Char('b'));
        result.segments.append(segment);
    }

    boundResult(&result);

    QVERIFY(result.text.toUtf8().size() <= kMaxTextBytes);
    QCOMPARE(int(result.segments.size()), kMaxSegments);
    for (const lightning::ai::Segment &segment : std::as_const(result.segments))
        QVERIFY(segment.text.toUtf8().size() <= kMaxSegmentBytes);
    QCOMPARE(result.extra.value(QStringLiteral("truncated")).toBool(), true);

    JobResult small;
    small.text = QStringLiteral("small");
    small.segments.append(lightning::ai::Segment{0, 1, QStringLiteral("line"), 1.0});
    boundResult(&small);
    QCOMPARE(small.text, QStringLiteral("small"));
    QCOMPARE(int(small.segments.size()), 1);
    QVERIFY(!small.extra.contains(QStringLiteral("truncated")));
}

void TesseractRuntimeTest::loadSetRejectsInvalidSelections()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString eng = writeFile(directory, QStringLiteral("eng.traineddata"),
                                  QByteArrayLiteral("not a tesseract model"));
    const QString deu = writeFile(directory, QStringLiteral("deu.traineddata"),
                                  QByteArrayLiteral("not a tesseract model"));
    QVERIFY(!eng.isEmpty());
    QVERIFY(!deu.isEmpty());

    TesseractBackend backend;
    QString error;
    QVERIFY(!backend.loadModels({}, Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("unsupported_format"));

    QVERIFY(!backend.loadModels({eng, deu, eng, deu}, Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("unsupported_format"));

    QVERIFY(!backend.loadModels({eng, eng}, Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("unsupported_format"));

    QVERIFY(!backend.loadModels(
        {eng, QStringLiteral("/nonexistent/lightning-ai-test/deu.traineddata")},
        Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("model_missing"));
    QVERIFY(backend.modelDirectoryForTest().isEmpty());
}

void TesseractRuntimeTest::loadProtocolRejectsInvalidSelections()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString eng = writeFile(directory, QStringLiteral("eng.traineddata"),
                                  QByteArrayLiteral("not a tesseract model"));
    const QString deu = writeFile(directory, QStringLiteral("deu.traineddata"),
                                  QByteArrayLiteral("not a tesseract model"));
    QVERIFY(!eng.isEmpty());
    QVERIFY(!deu.isEmpty());

    QProcess process;
    process.setProgram(kRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("load")},
                                 {QStringLiteral("re"), 1},
                                 {QStringLiteral("models"), QJsonArray{eng, eng}},
                                 {QStringLiteral("capability"),
                                  QStringLiteral("ocr")}}));
    QJsonObject reply = readJsonFrame(process);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("error")).toString(),
             QStringLiteral("unsupported_format"));

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("load")},
                                 {QStringLiteral("re"), 2},
                                 {QStringLiteral("models"),
                                  QJsonArray{eng, deu, eng, deu}},
                                 {QStringLiteral("capability"),
                                  QStringLiteral("ocr")}}));
    reply = readJsonFrame(process);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("error")).toString(),
             QStringLiteral("unsupported_format"));

    QVERIFY(sendFrame(process, QJsonObject{{QStringLiteral("op"),
                                            QStringLiteral("hello")}}));
    const QJsonObject hello = readJsonFrame(process);
    QCOMPARE(hello.value(QStringLiteral("protocol")).toInt(), 1);

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("shutdown")}}));
    QVERIFY(process.waitForFinished(10000));
}

void TesseractRuntimeTest::resultHeaderFitsFrameBudget()
{
    JobResult result;
    result.capability = Capability::Ocr;
    result.text = QStringLiteral("quote \" backslash \\ newline \n ")
        + QString(200000, QChar(0x4e2d)) + QStringLiteral("🙂");
    for (int index = 0; index < 12000; ++index) {
        lightning::ai::Segment segment;
        segment.startMs = index;
        segment.endMs = index + 1;
        segment.text = QStringLiteral("line %1 \"x\" \\ \n ").arg(index)
            + QString(400, QChar(0x00e9));
        segment.confidence = 0.9;
        result.segments.append(segment);
    }

    const QJsonObject header = lightning::ai::runtime::resultHeader(result, 7);
    const QByteArray frame = lightning::ai::runtime::encodeFrame(header);
    QVERIFY(!frame.isEmpty());
    QVERIFY(QJsonDocument(header).toJson(QJsonDocument::Compact).size()
            <= lightning::ai::runtime::kMaxHeaderBytes);

    lightning::ai::runtime::FrameReader reader;
    reader.feed(frame);
    const auto decoded = reader.next();
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->header.value(QStringLiteral("job")).toInteger(), qint64(7));
    QCOMPARE(decoded->header.value(QStringLiteral("extra"))
                 .toObject()
                 .value(QStringLiteral("truncated"))
                 .toBool(),
             true);
    const QString text = decoded->header.value(QStringLiteral("text")).toString();
    QVERIFY(!text.isEmpty());
    QVERIFY(!text.contains(QChar::ReplacementCharacter));
    QVERIFY(result.text.startsWith(text));
    const QJsonArray segments =
        decoded->header.value(QStringLiteral("segments")).toArray();
    QVERIFY(segments.size() < result.segments.size());
    for (const QJsonValue &value : segments) {
        QVERIFY(!value.toObject()
                     .value(QStringLiteral("text"))
                     .toString()
                     .contains(QChar::ReplacementCharacter));
    }
}

void TesseractRuntimeTest::loadSetReplacesTheWholeSelection()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    QTemporaryDir copies;
    QVERIFY(copies.isValid());
    const QString deu = copies.filePath(QStringLiteral("deu.traineddata"));
    const QString fra = copies.filePath(QStringLiteral("fra.traineddata"));
    QVERIFY(QFile::copy(model, deu));
    QVERIFY(QFile::copy(model, fra));

    TesseractBackend backend;
    QString error;
    QVERIFY2(backend.loadModels({model, deu}, Capability::Ocr, 0, &error),
             qPrintable(error));
    const QString firstDirectory = backend.modelDirectoryForTest();
    QStringList files = QDir(firstDirectory)
                            .entryList(QDir::Files | QDir::NoDotAndDotDot);
    files.sort();
    QCOMPARE(files, (QStringList{QStringLiteral("deu.traineddata"),
                                 QStringLiteral("eng.traineddata")}));

    QVERIFY2(backend.loadModels({fra}, Capability::Ocr, 0, &error),
             qPrintable(error));
    const QString secondDirectory = backend.modelDirectoryForTest();
    QVERIFY(secondDirectory != firstDirectory);
    QVERIFY(!QFileInfo::exists(firstDirectory));
    files = QDir(secondDirectory)
                .entryList(QDir::Files | QDir::NoDotAndDotDot);
    QCOMPARE(files, (QStringList{QStringLiteral("fra.traineddata")}));
    backend.unload();
}

void TesseractRuntimeTest::loadSetFailureKeepsThePreviousSelection()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    QTemporaryDir copies;
    QVERIFY(copies.isValid());
    const QString deu = copies.filePath(QStringLiteral("deu.traineddata"));
    const QString corrupt = writeFile(copies, QStringLiteral("fra.traineddata"),
                                      QByteArrayLiteral("not a tesseract model"));
    QVERIFY(QFile::copy(model, deu));
    QVERIFY(!corrupt.isEmpty());

    TesseractBackend backend;
    QString error;
    QVERIFY2(backend.loadModels({model}, Capability::Ocr, 0, &error),
             qPrintable(error));
    const QString directory = backend.modelDirectoryForTest();
    QVERIFY(!directory.isEmpty());

    QVERIFY(!backend.loadModels(
        {model, deu, QStringLiteral("/nonexistent/lightning-ai-test/deu.traineddata")},
        Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("model_missing"));
    QCOMPARE(backend.modelDirectoryForTest(), directory);

    // The corrupt file passes path validation, so the failure reaches Init.
    QVERIFY(!backend.loadModels({model, corrupt}, Capability::Ocr, 0, &error));
    QCOMPARE(error, QStringLiteral("model_incompatible"));
    QCOMPARE(backend.modelDirectoryForTest(), directory);
    const QStringList files =
        QDir(directory).entryList(QDir::Files | QDir::NoDotAndDotDot);
    QCOMPARE(files, (QStringList{QStringLiteral("eng.traineddata")}));
    backend.unload();
}

void TesseractRuntimeTest::shutdownDuringWorkCleansModelStaging()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    QTemporaryDir base;
    QVERIFY(base.isValid());
    QProcess process;
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("LIGHTNING_AI_RUNTIME_TMPDIR"), base.path());
    environment.insert(QStringLiteral("LANG"), qEnvironmentVariable("LANG"));
    process.setProcessEnvironment(environment);
    process.setProgram(kRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("load")},
                                 {QStringLiteral("re"), 1},
                                 {QStringLiteral("models"), QJsonArray{model}},
                                 {QStringLiteral("capability"),
                                  QStringLiteral("ocr")}}));
    QVERIFY(readJsonFrame(process).value(QStringLiteral("ok")).toBool());

    const QStringList staging = QDir(base.path())
                                    .entryList({QStringLiteral("tessdata-*")},
                                               QDir::Dirs | QDir::NoDotAndDotDot);
    QCOMPARE(staging.size(), 1);
    const QString stagingPath = QDir(base.path()).filePath(staging.first());
    QCOMPARE(QDir(stagingPath).entryList(QDir::Files | QDir::NoDotAndDotDot),
             (QStringList{QStringLiteral("eng.traineddata")}));

    const QImage image = noiseImage(2000, 2000);
    QVERIFY(sendFrame(process,
                      QJsonObject{{QStringLiteral("op"), QStringLiteral("run")},
                                  {QStringLiteral("job"), 2},
                                  {QStringLiteral("capability"), QStringLiteral("ocr")},
                                  {QStringLiteral("payloadInfo"), gray8Info(image)}},
                      gray8Payload(image)));
    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("shutdown")}}));
    QVERIFY(waitForFinishedDraining(process, 15000));
    QVERIFY(QDir(base.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
}

void TesseractRuntimeTest::forcedStopLeavesOnlyParentOwnedStaging()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    QTemporaryDir base;
    QVERIFY(base.isValid());
    QProcess process;
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("LIGHTNING_AI_RUNTIME_TMPDIR"), base.path());
    environment.insert(QStringLiteral("LANG"), qEnvironmentVariable("LANG"));
    process.setProcessEnvironment(environment);
    process.setProgram(kRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("load")},
                                 {QStringLiteral("re"), 1},
                                 {QStringLiteral("models"), QJsonArray{model}},
                                 {QStringLiteral("capability"),
                                  QStringLiteral("ocr")}}));
    QVERIFY(readJsonFrame(process).value(QStringLiteral("ok")).toBool());

    const QImage image = noiseImage(2000, 2000);
    QVERIFY(sendFrame(process,
                      QJsonObject{{QStringLiteral("op"), QStringLiteral("run")},
                                  {QStringLiteral("job"), 2},
                                  {QStringLiteral("capability"), QStringLiteral("ocr")},
                                  {QStringLiteral("payloadInfo"), gray8Info(image)}},
                      gray8Payload(image)));
    process.kill();
    QVERIFY(process.waitForFinished(10000));

    const QStringList staging = QDir(base.path())
                                    .entryList({QStringLiteral("tessdata-*")},
                                               QDir::Dirs | QDir::NoDotAndDotDot);
    QCOMPARE(staging.size(), 1);
    QVERIFY(base.remove());
    QVERIFY(!QFileInfo::exists(base.path()));
}

void TesseractRuntimeTest::tempDirectoryCleanedAfterFailedLoad()
{
    QTemporaryDir base;
    QVERIFY(base.isValid());
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString model =
        writeFile(directory, QStringLiteral("garbage.traineddata"),
                  QByteArrayLiteral("not a tesseract model"));
    QVERIFY(!model.isEmpty());

    qputenv("LIGHTNING_AI_RUNTIME_TMPDIR", base.path().toUtf8());
    TesseractBackend backend;
    QString error;
    const bool loaded = backend.load(model, Capability::Ocr, 0, &error);
    qunsetenv("LIGHTNING_AI_RUNTIME_TMPDIR");
    QVERIFY(!loaded);
    QCOMPARE(error, QStringLiteral("model_incompatible"));
    QVERIFY(backend.modelDirectoryForTest().isEmpty());

    const QStringList leftovers = QDir(base.path()).entryList(
        QDir::Dirs | QDir::NoDotAndDotDot);
    QCOMPARE(leftovers.size(), 0);
}

void TesseractRuntimeTest::recognisesLightning42()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    TesseractBackend backend;
    QString error;
    qputenv("TESSDATA_PREFIX", "/nonexistent/lightning-ai-tessdata-prefix");
    const bool loaded = backend.load(model, Capability::Ocr, 0, &error);
    qunsetenv("TESSDATA_PREFIX");
    QVERIFY2(loaded, qPrintable(error));

    const QString modelDirectory = backend.modelDirectoryForTest();
    QVERIFY(!modelDirectory.isEmpty());
    QVERIFY(QFileInfo(modelDirectory).isDir());
    const QStringList files =
        QDir(modelDirectory).entryList(QDir::Files | QDir::NoDotAndDotDot);
    QCOMPARE(files.size(), 1);
    QCOMPARE(files.first(), QStringLiteral("eng.traineddata"));

    const QImage image = textImage(QStringLiteral("Lightning 42"));
    const QByteArray payload = gray8Payload(image);
    const std::atomic_bool cancelled{false};
    const lightning::ai::runtime::RunContext context{cancelled, {}, {}};
    const JobResult result = backend.run(Capability::Ocr, {}, gray8Info(image),
                                         payload, context);
    QVERIFY(result.error == ErrorCode::None);
    QVERIFY(result.text.contains(QStringLiteral("Lightning")));
    QCOMPARE(result.language, QStringLiteral("en"));
    QVERIFY(result.segments.size() > 0);

    backend.unload();
    QVERIFY(!QFileInfo(modelDirectory).exists());
}

void TesseractRuntimeTest::cancellationStopsLargeImage()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    TesseractBackend backend;
    QString error;
    QVERIFY2(backend.load(model, Capability::Ocr, 0, &error), qPrintable(error));

    QImage image(6000, 6000, QImage::Format_Grayscale8);
    quint32 state = 0x12345678;
    for (int y = 0; y < image.height(); ++y) {
        uchar *line = image.scanLine(y);
        for (int x = 0; x < image.bytesPerLine(); ++x) {
            state = state * 1664525u + 1013904223u;
            line[x] = uchar(state >> 24);
        }
    }
    const QByteArray payload = gray8Payload(image);

    std::atomic_bool cancelled{false};
    std::atomic_bool started{false};
    const lightning::ai::runtime::RunContext context{
        cancelled, [&started](double) { started.store(true); }, {}};
    JobResult result;
    QElapsedTimer timer;
    timer.start();
    std::thread worker([&] {
        result = backend.run(Capability::Ocr, {}, gray8Info(image), payload, context);
    });
    while (!started.load() && timer.elapsed() < 2000)
        QTest::qWait(10);
    cancelled.store(true);
    worker.join();

    QVERIFY(result.error == ErrorCode::Cancelled);
    QVERIFY2(timer.elapsed() < 60000, "cancellation did not stop recognition promptly");

    QTemporaryDir copies;
    QVERIFY(copies.isValid());
    const QString deu = copies.filePath(QStringLiteral("deu.traineddata"));
    QVERIFY(QFile::copy(model, deu));
    QVERIFY2(backend.loadModels({deu}, Capability::Ocr, 0, &error),
             qPrintable(error));
    const QStringList files =
        QDir(backend.modelDirectoryForTest())
            .entryList(QDir::Files | QDir::NoDotAndDotDot);
    QCOMPARE(files, (QStringList{QStringLiteral("deu.traineddata")}));
    backend.unload();
}

void TesseractRuntimeTest::diagnosticsContainNoRecognisedText()
{
    const QString model = findEngModel();
    if (model.isEmpty())
        QSKIP("No verified eng.traineddata in the runner image (LIGHTNING_AI_TEST_TESSDATA unset)");

    g_messages.clear();
    QtMessageHandler previous = qInstallMessageHandler(captureMessage);
    {
        TesseractBackend backend;
        QString error;
        QVERIFY2(backend.load(model, Capability::Ocr, 0, &error), qPrintable(error));
        const QImage image = textImage(QStringLiteral("Lightning 42"));
        const QByteArray payload = gray8Payload(image);
        const std::atomic_bool cancelled{false};
        const lightning::ai::runtime::RunContext context{cancelled, {}, {}};
        const JobResult result = backend.run(Capability::Ocr, {}, gray8Info(image),
                                             payload, context);
        QVERIFY(result.error == ErrorCode::None);
        backend.unload();
    }
    qInstallMessageHandler(previous);

    for (const QString &message : std::as_const(g_messages)) {
        QVERIFY(!message.contains(QStringLiteral("Lightning")));
        QVERIFY(!message.contains(QStringLiteral("SourceResolution")));
        QVERIFY(!message.contains(QStringLiteral("SetImage")));
    }

    QProcess process;
    process.setProgram(kRuntime);
    process.setProcessChannelMode(QProcess::SeparateChannels);
    process.start();
    QVERIFY2(process.waitForStarted(10000), qPrintable(process.errorString()));

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("load")},
                                 {QStringLiteral("re"), 1},
                                 {QStringLiteral("models"),
                                  QJsonArray{model}},
                                 {QStringLiteral("capability"),
                                  QStringLiteral("ocr")}}));
    const QJsonObject loaded = readJsonFrame(process);
    QVERIFY(loaded.value(QStringLiteral("ok")).toBool());

    const QImage image = textImage(QStringLiteral("Lightning 42"));
    const QByteArray payload = gray8Payload(image);
    QJsonObject runHeader{{QStringLiteral("op"), QStringLiteral("run")},
                          {QStringLiteral("job"), 2},
                          {QStringLiteral("capability"), QStringLiteral("ocr")},
                          {QStringLiteral("payloadInfo"), gray8Info(image)}};
    QVERIFY(sendFrame(process, runHeader, payload));
    const QJsonObject result = readResultFrame(process);
    QCOMPARE(result.value(QStringLiteral("ok")).toBool(), true);

    QVERIFY(sendFrame(process, QJsonObject{
                                 {QStringLiteral("op"), QStringLiteral("shutdown")}}));
    QVERIFY(process.waitForFinished(10000));
    const QByteArray standardError = process.readAllStandardError();
    QVERIFY(!standardError.contains("Lightning"));
    QVERIFY(!standardError.contains("SourceResolution"));
    QVERIFY(!standardError.contains("SetImage"));
}

void TesseractRuntimeTest::catalogPinsVerifiedTessdata()
{
    QFile file(kCatalog);
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(kCatalog));
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    QCOMPARE(parseError.error, QJsonParseError::NoError);
    const QJsonArray models = document.object().value(QStringLiteral("models")).toArray();
    QCOMPARE(models.size(), 21);

    bool sawEnglish = false;
    for (const QJsonValue &value : models) {
        const QJsonObject model = value.toObject();
        const QString id = model.value(QStringLiteral("id")).toString();
        QVERIFY(!id.isEmpty());
        QCOMPARE(model.value(QStringLiteral("engine")).toString(),
                 QStringLiteral("tesseract"));
        QCOMPARE(model.value(QStringLiteral("format")).toString(),
                 QStringLiteral("tessdata"));
        QCOMPARE(model.value(QStringLiteral("license")).toString(),
                 QStringLiteral("Apache-2.0"));
        const QJsonArray capabilities =
            model.value(QStringLiteral("capabilities")).toArray();
        QCOMPARE(capabilities.size(), 1);
        QCOMPARE(capabilities.at(0).toString(), QStringLiteral("ocr"));

        const QJsonArray allowedHosts =
            model.value(QStringLiteral("allowedHosts")).toArray();
        QCOMPARE(allowedHosts.size(), 1);
        QCOMPARE(allowedHosts.at(0).toString(), QStringLiteral("raw.githubusercontent.com"));

        const QJsonArray languages = model.value(QStringLiteral("languages")).toArray();
        QCOMPARE(languages.size(), 1);
        const QString language = languages.at(0).toString();
        QVERIFY(!language.isEmpty());
        QVERIFY(!language.contains(QLatin1Char('_')));

        const QJsonArray files = model.value(QStringLiteral("files")).toArray();
        QCOMPARE(files.size(), 1);
        const QJsonObject entry = files.at(0).toObject();
        const QString name = entry.value(QStringLiteral("name")).toString();
        QVERIFY(name.endsWith(QStringLiteral(".traineddata")));
        QVERIFY(!name.contains(QStringLiteral("osd")));
        QVERIFY(entry.value(QStringLiteral("url")).toString().startsWith(kPinnedUrl));
        QVERIFY(entry.value(QStringLiteral("size")).toInteger() > 0);
        const QString sha256 = entry.value(QStringLiteral("sha256")).toString();
        QCOMPARE(sha256.size(), 64);
        for (const QChar character : sha256)
            QVERIFY(QStringLiteral("0123456789abcdef").contains(character));

        if (id == QStringLiteral("tessdata-fast-eng")) {
            sawEnglish = true;
            QCOMPARE(model.value(QStringLiteral("recommended")).toBool(), true);
            QCOMPARE(language, QStringLiteral("en"));
            QCOMPARE(name, QStringLiteral("eng.traineddata"));
            QCOMPARE(entry.value(QStringLiteral("size")).toInteger(), qint64(4113088));
            QCOMPARE(sha256,
                     QStringLiteral("7d4322bd2a7749724879683fc3912cb542f19906c83bcc1a52132556427170b2"));
        } else {
            QCOMPARE(model.value(QStringLiteral("recommended")).toBool(), false);
        }
    }
    QVERIFY(sawEnglish);
}

QTEST_MAIN(TesseractRuntimeTest)
#include "TesseractRuntimeTest.moc"
