#include "ai/runtimes/tesseract/TesseractBackend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QSet>
#include <QTemporaryDir>

#include <tesseract/baseapi.h>
#include <tesseract/ocrclass.h>
#include <tesseract/resultiterator.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#ifndef Q_OS_WIN
#include <unistd.h>
#endif

namespace lightning::ai::tesseract {

namespace {

QString errorIdString(ErrorCode code)
{
    return errorId(code);
}

QString devNullPath()
{
#ifdef Q_OS_WIN
    return QStringLiteral("NUL");
#else
    return QStringLiteral("/dev/null");
#endif
}

QString traineddataStem(const QString &path)
{
    return QFileInfo(path).completeBaseName();
}

QString truncateUtf8(const QString &text, qsizetype maxBytes)
{
    const QByteArray bytes = text.toUtf8();
    if (bytes.size() <= maxBytes)
        return text;
    qsizetype keep = maxBytes;
    while (keep > 0 && keep < bytes.size()
           && (quint8(bytes.at(keep)) & 0xc0) == 0x80) {
        --keep;
    }
    return QString::fromUtf8(bytes.constData(), keep);
}

bool validateModelPath(const QString &path, QString *errorId)
{
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isAbsolute()) {
        *errorId = errorIdString(ErrorCode::ModelIncompatible);
        return false;
    }
    if (!info.exists() || !info.isFile()) {
        *errorId = errorIdString(ErrorCode::ModelMissing);
        return false;
    }
    if (info.isSymLink()
        || info.suffix().compare(QLatin1String("traineddata"), Qt::CaseInsensitive) != 0
        || info.size() <= 0 || info.size() > kMaxModelBytes) {
        *errorId = errorIdString(ErrorCode::ModelIncompatible);
        return false;
    }
    return true;
}

std::unique_ptr<QTemporaryDir> createPrivateDirectory()
{
    QString base = qEnvironmentVariable("LIGHTNING_AI_RUNTIME_TMPDIR");
    if (base.isEmpty())
        base = QDir::tempPath();
    QDir().mkpath(base);
    auto directory = std::make_unique<QTemporaryDir>(
        QDir(base).filePath(QStringLiteral("tessdata-XXXXXX")));
    if (!directory->isValid())
        return nullptr;
    QFile::setPermissions(directory->path(), QFileDevice::ReadOwner
                                              | QFileDevice::WriteOwner
                                              | QFileDevice::ExeOwner);
    return directory;
}

bool linkModel(const QString &source, const QString &stem, const QString &directory,
               QString *errorId)
{
    const QString target =
        directory + QLatin1Char('/') + stem + QLatin1String(".traineddata");
#ifdef Q_OS_WIN
    if (!QFile::copy(source, target)) {
        *errorId = errorIdString(ErrorCode::EngineFailed);
        return false;
    }
#else
    if (::symlink(QFile::encodeName(source).constData(),
                  QFile::encodeName(target).constData()) != 0
        && !QFile::copy(source, target)) {
        *errorId = errorIdString(ErrorCode::EngineFailed);
        return false;
    }
#endif
    return true;
}

bool initApi(::tesseract::TessBaseAPI *api, const QString &directory,
             const QStringList &stems)
{
    const QByteArray dataPath = (directory + QLatin1Char('/')).toUtf8();
    const QByteArray language = stems.join(QLatin1Char('+')).toUtf8();
    api->SetVariable("debug_file", devNullPath().toUtf8().constData());
    const int rc =
        api->Init(dataPath.constData(), language.constData(), ::tesseract::OEM_LSTM_ONLY);
    if (rc != 0)
        return false;
    api->SetVariable("debug_file", devNullPath().toUtf8().constData());
    api->SetPageSegMode(::tesseract::PSM_AUTO);

    std::vector<std::string> loaded;
    api->GetLoadedLanguagesAsVector(&loaded);
    if (loaded.size() != size_t(stems.size()))
        return false;
    QSet<QString> requested;
    for (const QString &stem : stems)
        requested.insert(stem);
    QSet<QString> actual;
    for (const std::string &language : loaded)
        actual.insert(QString::fromStdString(language));
    if (actual != requested)
        return false;
    return true;
}

struct Monitor : ::tesseract::ETEXT_DESC
{
    const runtime::RunContext *context = nullptr;
};

bool cancelCallback(void *data, int)
{
    return data && static_cast<std::atomic_bool *>(data)->load();
}

bool progressCallback(::tesseract::ETEXT_DESC *description, int, int, int, int)
{
    auto *monitor = static_cast<Monitor *>(description);
    if (!monitor->context)
        return true;
    if (monitor->context->cancelled.load())
        return false;
    if (monitor->context->progress)
        monitor->context->progress(double(description->progress) / 100.0);
    return true;
}

} // namespace

std::optional<ImageGeometry> validateGray8(const QJsonObject &payloadInfo,
                                           qsizetype payloadSize)
{
    if (payloadInfo.value(QStringLiteral("kind")).toString()
        != QLatin1String("gray8")) {
        return std::nullopt;
    }
    const qint64 width = payloadInfo.value(QStringLiteral("width")).toInteger(-1);
    const qint64 height = payloadInfo.value(QStringLiteral("height")).toInteger(-1);
    const qint64 stride = payloadInfo.value(QStringLiteral("stride")).toInteger(-1);
    if (width <= 0 || height <= 0 || stride <= 0)
        return std::nullopt;
    if (width > kMaxDimension || height > kMaxDimension)
        return std::nullopt;
    if (stride < width || stride > qint64(kMaxDimension) * 4)
        return std::nullopt;
    const qint64 required = stride * height;
    if (required <= 0 || required > kMaxGray8Bytes)
        return std::nullopt;
    if (qint64(payloadSize) < required)
        return std::nullopt;
    return ImageGeometry{int(width), int(height), int(stride)};
}

QString languageCodeForTraineddata(const QString &stem)
{
    static const QHash<QString, QString> languages{
        {QStringLiteral("ara"), QStringLiteral("ar")},
        {QStringLiteral("ces"), QStringLiteral("cs")},
        {QStringLiteral("chi_sim"), QStringLiteral("zh-Hans")},
        {QStringLiteral("deu"), QStringLiteral("de")},
        {QStringLiteral("eng"), QStringLiteral("en")},
        {QStringLiteral("est"), QStringLiteral("et")},
        {QStringLiteral("fin"), QStringLiteral("fi")},
        {QStringLiteral("fra"), QStringLiteral("fr")},
        {QStringLiteral("heb"), QStringLiteral("he")},
        {QStringLiteral("ita"), QStringLiteral("it")},
        {QStringLiteral("jpn"), QStringLiteral("ja")},
        {QStringLiteral("lav"), QStringLiteral("lv")},
        {QStringLiteral("lit"), QStringLiteral("lt")},
        {QStringLiteral("nld"), QStringLiteral("nl")},
        {QStringLiteral("pol"), QStringLiteral("pl")},
        {QStringLiteral("por"), QStringLiteral("pt")},
        {QStringLiteral("rus"), QStringLiteral("ru")},
        {QStringLiteral("spa"), QStringLiteral("es")},
        {QStringLiteral("swe"), QStringLiteral("sv")},
        {QStringLiteral("tur"), QStringLiteral("tr")},
        {QStringLiteral("ukr"), QStringLiteral("uk")},
    };
    const auto it = languages.constFind(stem);
    return it == languages.constEnd() ? stem : it.value();
}

void boundResult(JobResult *result)
{
    if (!result)
        return;
    bool truncated = false;
    const QByteArray bytes = result->text.toUtf8();
    if (bytes.size() > kMaxTextBytes) {
        result->text = truncateUtf8(result->text, kMaxTextBytes);
        truncated = true;
    }
    if (result->segments.size() > kMaxSegments) {
        result->segments = result->segments.mid(0, kMaxSegments);
        truncated = true;
    }
    for (Segment &segment : result->segments) {
        if (segment.text.toUtf8().size() > kMaxSegmentBytes) {
            segment.text = truncateUtf8(segment.text, kMaxSegmentBytes);
            truncated = true;
        }
    }
    if (truncated)
        result->extra.insert(QStringLiteral("truncated"), true);
}

struct TesseractBackend::Impl
{
    void reset()
    {
        if (api) {
            api->End();
            api.reset();
        }
        directory.reset();
        paths.clear();
        stems.clear();
        languages.clear();
    }

    // Builds a complete replacement set before touching the loaded one, so a
    // failed load never exposes a partial selection.
    bool replace(const QStringList &modelPaths, QString *errorId)
    {
        if (modelPaths.isEmpty() || modelPaths.size() > kMaxSelectedModels) {
            *errorId = errorIdString(ErrorCode::UnsupportedFormat);
            return false;
        }
        QStringList freshStems;
        QStringList freshLanguages;
        QSet<QString> seenPaths;
        QSet<QString> seenStems;
        for (const QString &path : modelPaths) {
            if (seenPaths.contains(path)) {
                *errorId = errorIdString(ErrorCode::UnsupportedFormat);
                return false;
            }
            QString error;
            if (!validateModelPath(path, &error)) {
                *errorId = error;
                return false;
            }
            const QString stem = traineddataStem(path);
            if (seenStems.contains(stem)) {
                *errorId = errorIdString(ErrorCode::UnsupportedFormat);
                return false;
            }
            seenPaths.insert(path);
            seenStems.insert(stem);
            freshStems.append(stem);
            freshLanguages.append(languageCodeForTraineddata(stem));
        }

        auto freshDirectory = createPrivateDirectory();
        if (!freshDirectory) {
            *errorId = errorIdString(ErrorCode::EngineFailed);
            return false;
        }
        for (int index = 0; index < modelPaths.size(); ++index) {
            if (!linkModel(modelPaths.at(index), freshStems.at(index),
                           freshDirectory->path(), errorId)) {
                return false;
            }
        }
        auto freshApi = std::make_unique<::tesseract::TessBaseAPI>();
        if (!initApi(freshApi.get(), freshDirectory->path(), freshStems)) {
            *errorId = errorIdString(ErrorCode::ModelIncompatible);
            return false;
        }

        if (api) {
            api->End();
            api.reset();
        }
        api = std::move(freshApi);
        directory = std::move(freshDirectory);
        paths = modelPaths;
        stems = freshStems;
        languages = freshLanguages;
        return true;
    }

    mutable std::mutex mutex;
    std::unique_ptr<::tesseract::TessBaseAPI> api;
    std::unique_ptr<QTemporaryDir> directory;
    QStringList paths;
    QStringList stems;
    QStringList languages;
};

TesseractBackend::TesseractBackend()
    : m_impl(std::make_unique<Impl>())
{
}

TesseractBackend::~TesseractBackend()
{
    unload();
}

QJsonObject TesseractBackend::hello() const
{
    return {{QStringLiteral("protocol"), 1},
            {QStringLiteral("engine"), QStringLiteral("tesseract")},
            {QStringLiteral("engineVersion"),
             QString::fromLatin1(::tesseract::TessBaseAPI::Version())},
            {QStringLiteral("capabilities"),
             QJsonArray{QStringLiteral("ocr")}},
            {QStringLiteral("modelFormats"),
             QJsonArray{QStringLiteral("tessdata")}},
            {QStringLiteral("maxThreads"), 4}};
}

QJsonObject TesseractBackend::probe(const QString &modelPath, Capability capability)
{
    if (capability != Capability::Ocr) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorIdString(ErrorCode::UnsupportedFormat)}};
    }
    QString error;
    if (!validateModelPath(modelPath, &error)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), error}};
    }
    const QString stem = traineddataStem(modelPath);
    const auto directory = createPrivateDirectory();
    if (!directory) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorIdString(ErrorCode::EngineFailed)}};
    }
    if (!linkModel(modelPath, stem, directory->path(), &error)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), error}};
    }
    ::tesseract::TessBaseAPI api;
    if (!initApi(&api, directory->path(), {stem})) {
        api.End();
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorIdString(ErrorCode::ModelIncompatible)}};
    }
    api.End();
    const QString language = languageCodeForTraineddata(stem);
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("format"), QStringLiteral("tessdata")},
            {QStringLiteral("languages"), QJsonArray{language}},
            {QStringLiteral("languagePairs"), QJsonArray{}}};
}

bool TesseractBackend::load(const QString &modelPath, Capability capability,
                            int threads, QString *errorId)
{
    return loadModels(QStringList{modelPath}, capability, threads, errorId);
}

bool TesseractBackend::loadModels(const QStringList &modelPaths,
                                  Capability capability, int threads,
                                  QString *errorId)
{
    Q_UNUSED(threads);
    if (capability != Capability::Ocr) {
        *errorId = errorIdString(ErrorCode::UnsupportedFormat);
        return false;
    }
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->replace(modelPaths, errorId);
}

void TesseractBackend::unload()
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->reset();
}

QString TesseractBackend::modelDirectoryForTest() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->directory ? m_impl->directory->path() : QString();
}

JobResult TesseractBackend::run(Capability capability, const QJsonObject &params,
                                const QJsonObject &payloadInfo,
                                const QByteArray &payload,
                                const runtime::RunContext &context)
{
    Q_UNUSED(params);
    JobResult result;
    result.capability = capability;
    result.engineId = QStringLiteral("tesseract");
    result.engineVersion = QString::fromLatin1(::tesseract::TessBaseAPI::Version());
    if (capability != Capability::Ocr) {
        result.error = ErrorCode::UnsupportedFormat;
        return result;
    }
    const auto geometry = validateGray8(payloadInfo, payload.size());
    if (!geometry) {
        result.error = ErrorCode::UnsupportedFormat;
        return result;
    }

    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->api) {
        result.error = ErrorCode::ModelMissing;
        return result;
    }
    if (context.cancelled.load()) {
        result.error = ErrorCode::Cancelled;
        return result;
    }

    ::tesseract::TessBaseAPI *api = m_impl->api.get();
    api->SetVariable("debug_file", devNullPath().toUtf8().constData());
    api->SetPageSegMode(::tesseract::PSM_AUTO);
    api->SetImage(reinterpret_cast<const unsigned char *>(payload.constData()),
                  geometry->width, geometry->height, 1, geometry->stride);
    api->SetSourceResolution(300);

    Monitor monitor;
    monitor.context = &context;
    monitor.cancel = &cancelCallback;
    monitor.cancel_this = const_cast<std::atomic_bool *>(&context.cancelled);
    monitor.progress_callback2 = &progressCallback;

    const int recognized = api->Recognize(&monitor);
    if (context.cancelled.load()) {
        result.error = ErrorCode::Cancelled;
        return result;
    }
    if (recognized != 0) {
        result.error = ErrorCode::EngineFailed;
        return result;
    }

    char *recognizedText = api->GetUTF8Text();
    if (recognizedText) {
        result.text = QString::fromUtf8(recognizedText);
        delete[] recognizedText;
    }

    std::unique_ptr<::tesseract::ResultIterator> iterator(api->GetIterator());
    if (iterator) {
        double confidenceSum = 0;
        int confidenceCount = 0;
        do {
            if (result.segments.size() >= kMaxSegments) {
                result.extra.insert(QStringLiteral("truncated"), true);
                break;
            }
            std::unique_ptr<char[]> line(
                iterator->GetUTF8Text(::tesseract::RIL_TEXTLINE));
            if (!line)
                continue;
            const QString text = QString::fromUtf8(line.get()).trimmed();
            if (text.isEmpty())
                continue;
            Segment segment;
            segment.text = truncateUtf8(text, kMaxSegmentBytes);
            segment.confidence =
                double(iterator->Confidence(::tesseract::RIL_TEXTLINE)) / 100.0;
            result.segments.append(segment);
            confidenceSum += segment.confidence;
            ++confidenceCount;
        } while (iterator->Next(::tesseract::RIL_TEXTLINE));
        if (confidenceCount > 0)
            result.confidence = confidenceSum / confidenceCount;
    }

    result.language = m_impl->languages.join(QLatin1Char('+'));
    result.modelId = m_impl->stems.join(QLatin1Char('+'));
    boundResult(&result);
    return result;
}

} // namespace lightning::ai::tesseract
