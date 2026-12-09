#include "ai/runtimes/bergamot/BergamotBackend.h"

#include "ai/runtime/AiFrame.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <optional>
#include <utility>

namespace lightning::ai::bergamot {

namespace {

constexpr int kMaxLoadedModels = 2;
constexpr qsizetype kMaxModelRecordBytes = 256 * 1024;
constexpr qsizetype kMaxHeaderMargin = 512;
constexpr int kMaxErrorIdChars = 64;
constexpr int kMaxVersionChars = 64;

struct TextChunk
{
    QString text;
    QString separator;
};

int characterCount(const QString &text)
{
    int count = 0;
    for (int i = 0; i < text.size(); ++i) {
        if (text.at(i).isHighSurrogate() && i + 1 < text.size()
            && text.at(i + 1).isLowSurrogate()) {
            ++i;
        }
        ++count;
    }
    return count;
}

bool isSentenceTerminator(QChar character)
{
    return character == QLatin1Char('.') || character == QLatin1Char('!')
        || character == QLatin1Char('?') || character == QChar(0x3002)
        || character == QChar(0xFF01) || character == QChar(0xFF1F);
}

int preferredChunkEnd(const QString &text, int start, int hardEnd)
{
    for (int i = hardEnd - 1; i > start; --i) {
        if (isSentenceTerminator(text.at(i)))
            return i + 1;
    }
    for (int i = hardEnd - 1; i > start; --i) {
        if (text.at(i).isSpace())
            return i + 1;
    }
    return hardEnd;
}

QList<TextChunk> chunkText(const QString &text)
{
    QList<TextChunk> chunks;
    const int size = text.size();
    int start = 0;
    while (start < size) {
        int end = qMin(start + kMaxTranslationChunkChars, size);
        const int paragraph = text.indexOf(QStringLiteral("\n\n"), start);
        if (paragraph > start && paragraph < end)
            end = paragraph;
        else if (end < size)
            end = preferredChunkEnd(text, start, end);
        if (end < size && text.at(end - 1).isHighSurrogate())
            --end;
        if (end <= start)
            end = qMin(start + kMaxTranslationChunkChars, size);

        TextChunk chunk;
        chunk.text = text.mid(start, end - start);
        int next = end;
        if (next + 1 < size && text.at(next) == QLatin1Char('\n')
            && text.at(next + 1) == QLatin1Char('\n')) {
            int separatorEnd = next;
            while (separatorEnd < size
                   && text.at(separatorEnd) == QLatin1Char('\n')) {
                ++separatorEnd;
            }
            chunk.separator = text.mid(next, separatorEnd - next);
            next = separatorEnd;
        }
        chunks.append(chunk);
        start = next;
    }
    return chunks;
}

ErrorCode errorFor(const QString &id, ErrorCode fallback)
{
    if (const auto error = errorFromId(id))
        return *error;
    return fallback;
}

bool sameLanguage(const QString &a, const QString &b)
{
    return !a.isEmpty() && !b.isEmpty()
        && a.compare(b, Qt::CaseInsensitive) == 0;
}

bool outputFits(const QString &text)
{
    if (text.size() > kMaxTranslationOutputChars)
        return false;
    const QJsonObject probe{{QStringLiteral("text"), text}};
    return QJsonDocument(probe).toJson(QJsonDocument::Compact).size()
        <= kMaxTranslationResultJsonBytes;
}

QString boundedErrorId(const QString &id)
{
    return id.left(kMaxErrorIdChars);
}

QString boundedVersion(const QString &version)
{
    return version.left(kMaxVersionChars);
}

JobResult boundedError(Capability capability, ErrorCode error)
{
    JobResult result;
    result.capability = capability;
    result.error = error;
    result.engineId = QStringLiteral("bergamot");
    return result;
}

QJsonObject resultHeader(const JobResult &result)
{
    QJsonObject header;
    header.insert(QStringLiteral("job"), 1);
    header.insert(QStringLiteral("ok"), result.error == ErrorCode::None);
    header.insert(QStringLiteral("text"), result.text);
    header.insert(QStringLiteral("language"), result.language);
    header.insert(QStringLiteral("confidence"), result.confidence);
    header.insert(QStringLiteral("extra"), result.extra);
    if (result.error != ErrorCode::None)
        header.insert(QStringLiteral("error"), errorId(result.error));
    if (!result.engineId.isEmpty())
        header.insert(QStringLiteral("engine"), result.engineId);
    if (!result.engineVersion.isEmpty())
        header.insert(QStringLiteral("engineVersion"), result.engineVersion);
    if (!result.modelId.isEmpty())
        header.insert(QStringLiteral("model"), result.modelId);
    QJsonArray segments;
    for (const Segment &segment : result.segments) {
        QJsonObject entry;
        entry.insert(QStringLiteral("startMs"), segment.startMs);
        entry.insert(QStringLiteral("endMs"), segment.endMs);
        entry.insert(QStringLiteral("text"), segment.text);
        entry.insert(QStringLiteral("confidence"), segment.confidence);
        segments.append(entry);
    }
    header.insert(QStringLiteral("segments"), segments);
    return header;
}

bool headerFits(const QJsonObject &header)
{
    return QJsonDocument(header).toJson(QJsonDocument::Compact).size()
        <= lightning::ai::runtime::kMaxHeaderBytes - kMaxHeaderMargin;
}

bool resultHeaderFits(const JobResult &result)
{
    return headerFits(resultHeader(result));
}

bool parseRequestedModels(const QJsonObject &params, QStringList *paths,
                          bool *present, QString *error)
{
    const QJsonValue value = params.value(QStringLiteral("models"));
    if (value.isUndefined() || value.isNull()) {
        *present = false;
        return true;
    }
    if (!value.isArray()) {
        *error = QStringLiteral("unsupported_format");
        return false;
    }
    const QJsonArray array = value.toArray();
    for (const QJsonValue &entry : array) {
        if (!entry.isString()) {
            *error = QStringLiteral("unsupported_format");
            return false;
        }
        const QString path = entry.toString();
        if (path.isEmpty()) {
            *error = QStringLiteral("unsupported_format");
            return false;
        }
        paths->append(path);
    }
    if (paths->isEmpty()) {
        *error = QStringLiteral("unsupported_format");
        return false;
    }
    *present = true;
    return true;
}

} // namespace

BergamotBackend::BergamotBackend(EngineFactory factory)
    : m_factory(std::move(factory))
{
}

BergamotBackend::~BergamotBackend() = default;

QJsonObject BergamotBackend::hello() const
{
    QString version;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded.isEmpty())
            version = m_loaded.first().version;
    }
    return {{QStringLiteral("protocol"), 1},
            {QStringLiteral("engine"), QStringLiteral("bergamot")},
            {QStringLiteral("engineVersion"), version},
            {QStringLiteral("capabilities"),
             QJsonArray{QStringLiteral("translation")}},
            {QStringLiteral("modelFormats"),
             QJsonArray{QStringLiteral("bergamot")}},
            {QStringLiteral("maxThreads"), 0}};
}

QJsonObject BergamotBackend::probe(const QString &modelPath,
                                   Capability capability)
{
    if (capability != Capability::Translation) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorId(ErrorCode::UnsupportedFormat)}};
    }
    if (!validateModelDir(modelPath, nullptr)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorId(ErrorCode::ModelIncompatible)}};
    }

    const PairInfo info = readPairInfo(modelPath);
    if (info.invalidRecord || info.pairs.isEmpty()) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorId(ErrorCode::ModelIncompatible)}};
    }
    QStringList languages = info.languages;
    QJsonArray pairs;
    for (const auto &pair : info.pairs) {
        pairs.append(QJsonArray{pair.first, pair.second});
        for (const QString &language : {pair.first, pair.second}) {
            if (!languages.contains(language))
                languages.append(language);
        }
    }

    QJsonObject reply{
        {QStringLiteral("ok"), true},
        {QStringLiteral("format"), QStringLiteral("bergamot")},
        {QStringLiteral("languages"), QJsonArray::fromStringList(languages)},
        {QStringLiteral("languagePairs"), pairs}};
    if (!info.modelId.isEmpty())
        reply.insert(QStringLiteral("id"), info.modelId);
    if (!headerFits(reply)) {
        return {{QStringLiteral("ok"), false},
                {QStringLiteral("error"), errorId(ErrorCode::ModelIncompatible)}};
    }
    return reply;
}

bool BergamotBackend::loadModel(const QString &modelPath,
                                std::shared_ptr<TranslationEngine> *engine,
                                PairInfo *info, QString *error)
{
    auto fail = [error](const QString &reason) {
        if (error)
            *error = reason;
        return false;
    };

    if (!validateModelDir(modelPath, error))
        return false;
    const PairInfo record = readPairInfo(modelPath);
    if (record.invalidRecord || record.pairs.isEmpty())
        return fail(errorId(ErrorCode::ModelIncompatible));
    if (!m_factory)
        return fail(errorId(ErrorCode::EngineFailed));
    std::unique_ptr<TranslationEngine> created = m_factory();
    if (!created)
        return fail(errorId(ErrorCode::EngineFailed));
    QString engineError;
    if (!created->loadPair(modelPath, &engineError)) {
        return fail(engineError.isEmpty()
                        ? errorId(ErrorCode::ModelIncompatible)
                        : boundedErrorId(engineError));
    }

    *engine = std::shared_ptr<TranslationEngine>(std::move(created));
    *info = record;
    return true;
}

bool BergamotBackend::load(const QString &modelPath, Capability capability,
                           int threads, QString *error)
{
    Q_UNUSED(threads);
    auto fail = [error](const QString &reason) {
        if (error)
            *error = reason;
        return false;
    };

    if (capability != Capability::Translation)
        return fail(errorId(ErrorCode::UnsupportedFormat));
    if (!m_factory)
        return fail(errorId(ErrorCode::EngineFailed));

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const LoadedModel &model : m_loaded) {
            if (model.path == modelPath) {
                if (!m_selection.contains(modelPath)) {
                    while (m_selection.size() >= kMaxLoadedModels)
                        m_selection.removeFirst();
                    m_selection.append(modelPath);
                }
                return true;
            }
        }
        if (m_loaded.size() >= kMaxLoadedModels)
            m_loaded.removeFirst();
    }

    std::shared_ptr<TranslationEngine> engine;
    PairInfo info;
    if (!loadModel(modelPath, &engine, &info, error))
        return false;
    const QString version = boundedVersion(engine->version());

    std::lock_guard<std::mutex> lock(m_mutex);
    for (const LoadedModel &model : m_loaded) {
        if (model.path == modelPath)
            return true;
    }
    while (m_loaded.size() >= kMaxLoadedModels)
        m_loaded.removeFirst();
    m_loaded.append({modelPath, engine, info, version});
    if (!m_selection.contains(modelPath)) {
        while (m_selection.size() >= kMaxLoadedModels)
            m_selection.removeFirst();
        m_selection.append(modelPath);
    }
    return true;
}

void BergamotBackend::unload()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_loaded.clear();
    m_selection.clear();
    m_runSelection.clear();
}

void BergamotBackend::retainOneIdle()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    while (m_loaded.size() > 1)
        m_loaded.removeFirst();
}

bool BergamotBackend::validateChain(const QList<PairInfo> &stages,
                                    const QString &requestedSource,
                                    const QString &requestedTarget,
                                    QList<QPair<QString, QString>> *selected,
                                    QString *error)
{
    auto fail = [error](const char *reason) {
        if (error)
            *error = QString::fromLatin1(reason);
        return false;
    };

    if (stages.isEmpty())
        return fail("model_missing");
    if (int(stages.size()) > kMaxLoadedModels)
        return fail("model_incompatible");
    for (const PairInfo &stage : stages) {
        if (stage.invalidRecord || stage.pairs.isEmpty())
            return fail("model_incompatible");
        for (const auto &pair : stage.pairs) {
            if (pair.first.isEmpty() || pair.second.isEmpty())
                return fail("model_incompatible");
        }
    }

    const QString source = requestedSource.trimmed();
    const QString target = requestedTarget.trimmed();
    if (source.isEmpty() || target.isEmpty())
        return fail("unsupported_format");
    if (sameLanguage(source, target))
        return fail("model_incompatible");

    QList<QPair<QString, QString>> chosen;
    auto find = [&stages](int index, const QString &from,
                          const QString &to) -> std::optional<QPair<QString, QString>> {
        for (const auto &pair : stages.at(index).pairs) {
            if (sameLanguage(pair.first, from)
                && sameLanguage(pair.second, to)) {
                return pair;
            }
        }
        return std::nullopt;
    };

    if (stages.size() == 1) {
        const auto pair = find(0, source, target);
        if (!pair)
            return fail("model_incompatible");
        chosen.append(*pair);
    } else {
        if (sameLanguage(source, QStringLiteral("en"))
            || sameLanguage(target, QStringLiteral("en"))) {
            return fail("model_incompatible");
        }
        const auto first = find(0, source, QStringLiteral("en"));
        const auto second = find(1, QStringLiteral("en"), target);
        if (!first || !second)
            return fail("model_incompatible");
        chosen << *first << *second;
    }

    if (chosen.size() == 2) {
        if (!sameLanguage(chosen.at(0).second, chosen.at(1).first)
            || !sameLanguage(chosen.at(0).second, QStringLiteral("en"))) {
            return fail("model_incompatible");
        }
        if (sameLanguage(chosen.at(0).first, chosen.at(1).first)
            && sameLanguage(chosen.at(0).second, chosen.at(1).second)) {
            return fail("model_incompatible");
        }
    }

    if (selected)
        *selected = chosen;
    return true;
}

JobResult BergamotBackend::run(Capability capability,
                               const QJsonObject &params,
                               const QJsonObject &payloadInfo,
                               const QByteArray &payload,
                               const runtime::RunContext &context)
{
    Q_UNUSED(payloadInfo);
    auto fail = [capability](ErrorCode error) {
        return boundedError(capability, error);
    };
    if (capability != Capability::Translation)
        return fail(ErrorCode::UnsupportedFormat);
    if (context.cancelled.load())
        return fail(ErrorCode::Cancelled);

    QStringList requested;
    bool modelsPresent = false;
    QString paramError;
    if (!parseRequestedModels(params, &requested, &modelsPresent, &paramError))
        return fail(errorFor(paramError, ErrorCode::UnsupportedFormat));
    const QString requestedSource =
        params.value(QStringLiteral("source")).toString().trimmed();
    const QString requestedTarget =
        params.value(QStringLiteral("target")).toString().trimmed();
    if (requestedSource.isEmpty() || requestedTarget.isEmpty())
        return fail(ErrorCode::UnsupportedFormat);
    if (sameLanguage(requestedSource, requestedTarget))
        return fail(ErrorCode::ModelIncompatible);
    if (int(requested.size()) > kMaxLoadedModels)
        return fail(ErrorCode::ModelIncompatible);
    if (payload.size() > kMaxTranslationChars * 4)
        return fail(ErrorCode::InputTooLarge);
    const QString text = QString::fromUtf8(payload);
    if (characterCount(text) > kMaxTranslationChars)
        return fail(ErrorCode::InputTooLarge);

    QStringList desired;
    if (modelsPresent) {
        QSet<QString> seen;
        for (const QString &path : requested) {
            const QString key =
                QDir::cleanPath(QFileInfo(path).absoluteFilePath());
            if (seen.contains(key))
                return fail(ErrorCode::ModelIncompatible);
            seen.insert(key);
        }
        desired = requested;
    } else {
        std::lock_guard<std::mutex> lock(m_mutex);
        desired = m_selection;
        if (desired.isEmpty())
            desired = m_runSelection;
        if (desired.isEmpty()) {
            for (const LoadedModel &model : m_loaded)
                desired.append(model.path);
        }
    }

    bool sameSet = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        QStringList loadedPaths;
        for (const LoadedModel &model : m_loaded)
            loadedPaths.append(model.path);
        sameSet = !desired.isEmpty() && desired == loadedPaths;
    }
    if (!desired.isEmpty() && !sameSet) {
        QList<PairInfo> records;
        for (const QString &path : desired) {
            if (context.cancelled.load())
                return fail(ErrorCode::Cancelled);
            QString dirError;
            if (!validateModelDir(path, &dirError))
                return fail(errorFor(dirError, ErrorCode::ModelIncompatible));
            const PairInfo record = readPairInfo(path);
            if (record.invalidRecord || record.pairs.isEmpty())
                return fail(ErrorCode::ModelIncompatible);
            records.append(record);
        }
        QString preflightError;
        if (!validateChain(records, requestedSource, requestedTarget,
                           nullptr, &preflightError)) {
            return fail(errorFor(preflightError, ErrorCode::ModelIncompatible));
        }

        QList<LoadedModel> reusable;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (int i = m_loaded.size() - 1; i >= 0; --i) {
                if (!desired.contains(m_loaded.at(i).path))
                    m_loaded.removeAt(i);
            }
            reusable = m_loaded;
            m_loaded.clear();
        }

        QList<LoadedModel> next;
        for (const QString &path : desired) {
            if (context.cancelled.load())
                return fail(ErrorCode::Cancelled);
            std::optional<LoadedModel> reused;
            for (int i = 0; i < reusable.size(); ++i) {
                if (reusable.at(i).path == path) {
                    reused = reusable.takeAt(i);
                    break;
                }
            }
            if (reused) {
                next.append(std::move(*reused));
                continue;
            }
            std::shared_ptr<TranslationEngine> engine;
            PairInfo info;
            QString error;
            if (!loadModel(path, &engine, &info, &error))
                return fail(errorFor(error, ErrorCode::ModelIncompatible));
            next.append({path, engine, info, boundedVersion(engine->version())});
        }

        QList<PairInfo> stages;
        for (const LoadedModel &model : next)
            stages.append(model.pair);
        QList<QPair<QString, QString>> selected;
        QString chainError;
        if (!validateChain(stages, requestedSource, requestedTarget, &selected,
                           &chainError)) {
            return fail(errorFor(chainError, ErrorCode::ModelIncompatible));
        }
        if (context.cancelled.load())
            return fail(ErrorCode::Cancelled);

        std::lock_guard<std::mutex> lock(m_mutex);
        m_loaded = next;
    }

    QList<LoadedModel> active;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        active = m_loaded;
    }

    QList<PairInfo> stages;
    QList<std::shared_ptr<TranslationEngine>> engines;
    QStringList paths;
    for (const LoadedModel &model : active) {
        stages.append(model.pair);
        engines.append(model.engine);
        paths.append(model.path);
    }

    QList<QPair<QString, QString>> selected;
    QString chainError;
    if (!validateChain(stages, requestedSource, requestedTarget, &selected,
                       &chainError)) {
        return fail(errorFor(chainError, ErrorCode::ModelIncompatible));
    }
    if (modelsPresent) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_runSelection = desired;
    }

    struct SettleIdle
    {
        std::function<void()> release;
        ~SettleIdle() { release(); }
    } settle{[this] { retainOneIdle(); }};

    JobResult result;
    result.capability = capability;
    result.engineId = QStringLiteral("bergamot");
    result.engineVersion = active.isEmpty() ? QString() : active.first().version;
    result.modelId = active.last().pair.modelId;
    result.language = selected.isEmpty()
        ? requestedTarget
        : selected.last().second;
    result.extra.insert(QStringLiteral("models"),
                        QJsonArray::fromStringList(paths));

    const QList<TextChunk> chunks = chunkText(text);
    const int chunkCount = int(chunks.size());
    result.extra.insert(QStringLiteral("chunks"), chunkCount);
    if (chunkCount == 0)
        return resultHeaderFits(result) ? result : fail(ErrorCode::InputTooLarge);

    QString assembled;
    for (int i = 0; i < chunkCount; ++i) {
        if (context.cancelled.load())
            return fail(ErrorCode::Cancelled);
        QString translated = chunks.at(i).text;
        for (const std::shared_ptr<TranslationEngine> &engine : engines) {
            if (context.cancelled.load())
                return fail(ErrorCode::Cancelled);
            QString error;
            translated = engine->translate(translated, context.cancelled, &error);
            if (!error.isEmpty()) {
                return fail(context.cancelled.load()
                                ? ErrorCode::Cancelled
                                : errorFor(error, ErrorCode::EngineFailed));
            }
            if (context.cancelled.load())
                return fail(ErrorCode::Cancelled);
            if (!outputFits(translated))
                return fail(ErrorCode::InputTooLarge);
        }
        assembled += translated;
        assembled += chunks.at(i).separator;
        if (assembled.size() > kMaxTranslationOutputChars
            || !outputFits(assembled)) {
            return fail(ErrorCode::InputTooLarge);
        }
        if (context.progress)
            context.progress(double(i + 1) / double(chunkCount));
    }

    result.text = assembled;
    if (!resultHeaderFits(result))
        return fail(ErrorCode::InputTooLarge);
    return result;
}

bool BergamotBackend::validateModelDir(const QString &modelDir, QString *error)
{
    auto fail = [error](const char *reason) {
        if (error)
            *error = QString::fromLatin1(reason);
        return false;
    };

    if (!QFileInfo(modelDir).isDir())
        return fail("model_incompatible");
    const QStringList names =
        QDir(modelDir).entryList(QDir::Files, QDir::Name);
    auto has = [&names](const QRegularExpression &pattern) {
        for (const QString &name : names) {
            if (pattern.match(name).hasMatch())
                return true;
        }
        return false;
    };

    static const QRegularExpression model(
        QStringLiteral("^model(\\..+)?\\.bin$"));
    static const QRegularExpression vocab(
        QStringLiteral("^vocab(\\..+)?\\.spm$"));
    static const QRegularExpression sourceVocab(
        QStringLiteral("^srcvocab(\\..+)?\\.spm$"));
    static const QRegularExpression targetVocab(
        QStringLiteral("^trgvocab(\\..+)?\\.spm$"));
    static const QRegularExpression shortlist(
        QStringLiteral("^lex(\\..+)?\\.s2t\\.bin$"));

    if (!has(model))
        return fail("model_incompatible");
    if (!has(vocab) && !(has(sourceVocab) && has(targetVocab)))
        return fail("model_incompatible");
    if (!has(shortlist))
        return fail("model_incompatible");
    return true;
}

BergamotBackend::PairInfo BergamotBackend::readPairInfo(const QString &modelDir)
{
    PairInfo info;
    QFile file(modelDir + QStringLiteral("/model.json"));
    if (!file.open(QIODevice::ReadOnly)) {
        info.invalidRecord = true;
        return info;
    }
    if (file.size() > kMaxModelRecordBytes) {
        info.invalidRecord = true;
        return info;
    }
    const QByteArray bytes = file.read(kMaxModelRecordBytes + 1);
    if (bytes.size() > kMaxModelRecordBytes) {
        info.invalidRecord = true;
        return info;
    }

    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        info.invalidRecord = true;
        return info;
    }

    const QJsonObject object = document.object();
    info.modelId = object.value(QStringLiteral("id")).toString();
    const QJsonArray languages = object.value(QStringLiteral("languages")).toArray();
    for (const QJsonValue &value : languages) {
        const QString language = value.toString();
        if (!language.isEmpty())
            info.languages.append(language);
    }
    const QJsonArray pairs = object.value(QStringLiteral("languagePairs")).toArray();
    for (const QJsonValue &value : pairs) {
        const QJsonArray pair = value.toArray();
        if (pair.size() != 2) {
            info.invalidRecord = true;
            return info;
        }
        const QString source = pair.at(0).toString().trimmed();
        const QString target = pair.at(1).toString().trimmed();
        if (source.isEmpty() || target.isEmpty()
            || sameLanguage(source, target)) {
            info.invalidRecord = true;
            return info;
        }
        info.pairs.append({source, target});
    }
    if (info.pairs.isEmpty())
        info.invalidRecord = true;
    return info;
}

} // namespace lightning::ai::bergamot
