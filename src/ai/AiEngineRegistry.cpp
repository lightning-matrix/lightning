#include "ai/AiEngineRegistry.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QTimer>

namespace lightning::ai {

namespace {

constexpr char kRuntimePrefix[] = "lightning-ai-";

std::optional<QList<Capability>> contractCapabilities(const QString &engineId)
{
    if (engineId == QLatin1String("whisper"))
        return QList<Capability>{Capability::Transcription, Capability::Dictation};
    if (engineId == QLatin1String("tesseract"))
        return QList<Capability>{Capability::Ocr};
    if (engineId == QLatin1String("bergamot"))
        return QList<Capability>{Capability::Translation};
    if (engineId == QLatin1String("llama"))
        return QList<Capability>{Capability::Summarization};
    return std::nullopt;
}

bool advertisedCapabilitiesMatchContract(const QString &engineId, const QJsonArray &caps)
{
    const std::optional<QList<Capability>> contract = contractCapabilities(engineId);
    if (!contract)
        return true;
    for (const QJsonValue &value : caps) {
        const std::optional<Capability> capability = capabilityFromId(value.toString());
        if (!capability || !contract->contains(*capability))
            return false;
    }
    return true;
}

void applyHelloFields(EngineInfo &info, const QJsonObject &hello)
{
    info.version = hello.value(QStringLiteral("engineVersion")).toString();
    info.installed = true;
    info.verified = true;

    QList<Capability> capabilities;
    const QJsonArray caps = hello.value(QStringLiteral("capabilities")).toArray();
    for (const QJsonValue &value : caps) {
        if (const auto capability = capabilityFromId(value.toString()))
            capabilities.append(*capability);
    }
    info.capabilities = capabilities;

    QStringList formats;
    const QJsonArray modelFormats = hello.value(QStringLiteral("modelFormats")).toArray();
    for (const QJsonValue &value : modelFormats)
        formats.append(value.toString());
    info.modelFormats = formats;
}

} // namespace

AiEngineRegistry::AiEngineRegistry(AiRuntimeFactory *factory, QObject *parent)
    : QObject(parent)
    , m_factory(factory)
{
}

void AiEngineRegistry::setSearchDirectoriesForTest(const QStringList &directories)
{
    m_searchOverride = directories;
    m_searchOverrideSet = true;
}

void AiEngineRegistry::setApplicationDirForTest(const QString &directory)
{
    m_appDirOverride = directory;
    m_appDirOverrideSet = true;
}

void AiEngineRegistry::setHelloTimeoutForTest(int milliseconds)
{
    m_helloTimeoutMs = milliseconds;
}

QStringList AiEngineRegistry::directoriesForApplicationDir(const QString &appDir,
                                                           const QString &runtimeDir)
{
    QStringList directories;
    if (!runtimeDir.isEmpty())
        directories.append(runtimeDir);
    if (appDir.isEmpty())
        return directories;

    directories.append(appDir + QStringLiteral("/ai-runtimes"));
    directories.append(QDir::cleanPath(appDir + QStringLiteral("/../libexec/lightning")));
    directories.append(appDir);
    return directories;
}

QStringList AiEngineRegistry::searchDirectories() const
{
    if (m_searchOverrideSet)
        return m_searchOverride;

    const QString appDir = m_appDirOverrideSet
        ? m_appDirOverride
        : QCoreApplication::applicationDirPath();
    return directoriesForApplicationDir(
        appDir, qEnvironmentVariable("LIGHTNING_AI_RUNTIME_DIR"));
}

void AiEngineRegistry::refresh()
{
    static const QRegularExpression pattern(
        QStringLiteral("^lightning-ai-[a-z0-9]+(\\.exe)?$"));
    const bool allowMock = qEnvironmentVariable("LIGHTNING_AI_ALLOW_MOCK") == QLatin1String("1");
    const qsizetype prefixLength = qsizetype(sizeof(kRuntimePrefix) - 1);

    QMap<QString, EngineInfo> found;
    for (const QString &directoryPath : searchDirectories()) {
        QDir directory(directoryPath);
        if (!directory.exists())
            continue;

        const QFileInfoList files = directory.entryInfoList(
            QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &file : files) {
            const QString name = file.fileName();
            if (!pattern.match(name).hasMatch())
                continue;

            QString id = name.mid(prefixLength);
            if (id.endsWith(QLatin1String(".exe")))
                id.chop(4);
            if (id == QLatin1String("mock") && !allowMock)
                continue;
            if (found.contains(id))
                continue;

            EngineInfo info;
            info.id = id;
            info.path = file.absoluteFilePath();
            info.installed = true;
            if (const auto previous = m_engines.constFind(id);
                previous != m_engines.constEnd()
                && previous->path == info.path) {
                info.helloAttempted = previous->helloAttempted;
            }

            const CacheEntry cached = m_cache.value(id);
            if (cached.helloDone && cached.path == info.path
                && cached.size == file.size()
                && cached.modified == file.lastModified()) {
                info = cached.answer;
                info.id = id;
                info.path = file.absoluteFilePath();
            }
            found.insert(id, info);
        }
    }

    bool changed = m_engines.size() != found.size();
    if (!changed) {
        for (auto it = found.constBegin(); it != found.constEnd(); ++it) {
            const auto current = m_engines.constFind(it.key());
            if (current == m_engines.constEnd() || !(current.value() == it.value())) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        m_engines = found;
        emit enginesChanged();
    }
}

QList<EngineInfo> AiEngineRegistry::engines(Capability capability) const
{
    QList<EngineInfo> result;
    for (const EngineInfo &info : m_engines) {
        if (info.verified) {
            if (info.capabilities.contains(capability))
                result.append(info);
            continue;
        }
        // Before the first hello, the engine's name tells us which capabilities
        // it can serve. Once it has been probed, only its answer counts.
        if (!info.installed || info.helloAttempted)
            continue;
        const std::optional<QList<Capability>> contract =
            contractCapabilities(info.id);
        if (!contract || contract->contains(capability))
            result.append(info);
    }
    return result;
}

std::optional<EngineInfo> AiEngineRegistry::engine(const QString &id) const
{
    auto it = m_engines.constFind(id);
    if (it == m_engines.constEnd())
        return std::nullopt;
    return it.value();
}

void AiEngineRegistry::ensureHello(const QString &engineId,
                                   std::function<void(const EngineInfo &)> callback)
{
    auto it = m_engines.find(engineId);
    if (it == m_engines.end()) {
        if (callback)
            callback(EngineInfo{});
        return;
    }

    const QFileInfo file(it->path);
    const CacheEntry cached = m_cache.value(engineId);
    if (cached.helloDone && cached.path == it->path && cached.size == file.size()
        && cached.modified == file.lastModified()) {
        if (callback)
            callback(cached.answer);
        return;
    }
    if (cached.helloDone)
        discardPublishedAnswer(engineId);

    m_pending[engineId].append(std::move(callback));
    if (m_inFlight.value(engineId).serial != 0)
        return;

    startHello(engineId);
}

void AiEngineRegistry::clearHelloConnections(const QString &engineId)
{
    if (const QMetaObject::Connection connection = m_helloConnections.take(engineId))
        QObject::disconnect(connection);
    if (const QMetaObject::Connection connection = m_runtimeConnections.take(engineId))
        QObject::disconnect(connection);
}

void AiEngineRegistry::discardPublishedAnswer(const QString &engineId)
{
    m_cache.remove(engineId);
    auto it = m_engines.find(engineId);
    if (it == m_engines.end())
        return;
    const bool published = it->verified || !it->version.isEmpty()
        || !it->capabilities.isEmpty() || !it->modelFormats.isEmpty();
    if (!published)
        return;
    it->verified = false;
    it->version.clear();
    it->capabilities.clear();
    it->modelFormats.clear();
    emit enginesChanged();
}

void AiEngineRegistry::settlePending(const QString &engineId)
{
    const auto callbacks = m_pending.take(engineId);
    if (callbacks.isEmpty())
        return;
    EngineInfo answer;
    if (const auto it = m_engines.constFind(engineId); it != m_engines.constEnd())
        answer = it.value();
    for (const auto &callback : callbacks) {
        if (callback)
            callback(answer);
    }
}

void AiEngineRegistry::startHello(const QString &engineId, bool retried)
{
    auto it = m_engines.find(engineId);
    if (it == m_engines.end())
        return;

    it->helloAttempted = true;
    const QFileInfo file(it->path);
    const CacheEntry cached = m_cache.value(engineId);
    const bool matchesCache = cached.helloDone && cached.path == it->path
        && cached.size == file.size() && cached.modified == file.lastModified();
    if (!matchesCache) {
        it->version.clear();
        it->capabilities.clear();
        it->modelFormats.clear();
        it->installed = true;
        it->verified = false;
    }

    const quint64 serial = ++m_helloSerial;
    clearHelloConnections(engineId);
    m_inFlight.insert(engineId, InFlightHello{serial, 0, it->path, file.size(),
                                              file.lastModified(), retried});
    ++m_spawnCount;
    AiRuntime *runtime = m_factory ? m_factory->runtimeFor(engineId, it->path) : nullptr;
    if (!runtime) {
        finishHello(engineId, serial, 0, false, {});
        return;
    }

    m_helloConnections.insert(
        engineId, connect(runtime, &AiRuntime::helloFinished, this,
                          [this, engineId, serial](quint64 request, bool ok,
                                                   const QJsonObject &hello) {
                              finishHello(engineId, serial, request, ok, hello);
                          }));
    m_runtimeConnections.insert(
        engineId, connect(runtime, &QObject::destroyed, this,
                          [this, engineId, serial] {
                              runtimeDestroyed(engineId, serial);
                          }));
    QTimer::singleShot(m_helloTimeoutMs, this, [this, engineId, serial] {
        finishHello(engineId, serial, 0, false, {});
    });

    Q_EMIT runtimeRestarted(engineId);
    runtime->restart();
    if (m_inFlight.value(engineId).serial == serial) {
        const quint64 request = runtime->hello();
        auto current = m_inFlight.find(engineId);
        if (current != m_inFlight.end() && current->serial == serial)
            current->request = request;
    }
}

void AiEngineRegistry::finishHello(const QString &engineId, quint64 serial,
                                   quint64 request, bool ok, const QJsonObject &hello)
{
    const InFlightHello inFlight = m_inFlight.value(engineId);
    if (serial == 0 || inFlight.serial != serial)
        return;
    if (request != 0 && inFlight.request != 0 && request != inFlight.request)
        return;

    auto it = m_engines.find(engineId);
    if (it == m_engines.end()) {
        m_inFlight.remove(engineId);
        clearHelloConnections(engineId);
        settlePending(engineId);
        return;
    }

    const QFileInfo file(it->path);
    if (inFlight.path != it->path || inFlight.size != file.size()
        || inFlight.modified != file.lastModified()) {
        discardPublishedAnswer(engineId);
        startHello(engineId, inFlight.retried);
        return;
    }

    if (!ok) {
        const bool retried = inFlight.retried;
        m_inFlight.remove(engineId);
        clearHelloConnections(engineId);
        if (!retried) {
            startHello(engineId, true);
            return;
        }
        settlePending(engineId);
        emit enginesChanged();
        return;
    }

    m_inFlight.remove(engineId);
    clearHelloConnections(engineId);
    const bool accepted =
        hello.value(QStringLiteral("protocol")).toInt() == 1
        && hello.value(QStringLiteral("engine")).toString() == engineId
        && advertisedCapabilitiesMatchContract(
            engineId, hello.value(QStringLiteral("capabilities")).toArray());
    if (accepted) {
        applyHelloFields(*it, hello);
    } else {
        it->installed = false;
        it->verified = false;
        it->version.clear();
        it->capabilities.clear();
        it->modelFormats.clear();
    }

    CacheEntry cache;
    cache.path = it->path;
    cache.size = file.size();
    cache.modified = file.lastModified();
    cache.helloDone = true;
    cache.answer = it.value();
    m_cache.insert(engineId, cache);

    settlePending(engineId);
    emit enginesChanged();
}

void AiEngineRegistry::runtimeDestroyed(const QString &engineId, quint64 serial)
{
    const InFlightHello inFlight = m_inFlight.value(engineId);
    if (serial == 0 || inFlight.serial != serial)
        return;
    m_inFlight.remove(engineId);
    clearHelloConnections(engineId);
    if (auto it = m_engines.find(engineId); it != m_engines.end()) {
        it->verified = false;
        it->version.clear();
        it->capabilities.clear();
        it->modelFormats.clear();
    }
    settlePending(engineId);
    emit enginesChanged();
}

} // namespace lightning::ai
