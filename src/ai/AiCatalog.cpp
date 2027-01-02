#include "ai/AiCatalog.h"

#include "ai/AiLog.h"
#include "ai/runtimes/bergamot/BergamotFiles.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

#include <limits>

namespace lightning::ai {

namespace {

constexpr char kCatalogDir[] = ":/ai/catalog";
constexpr char kMockCatalog[] = ":/ai/catalog/catalog-mock.json";

bool isValidSha256(const QString &value)
{
    static const QRegularExpression pattern(QStringLiteral("^[0-9a-fA-F]{64}$"));
    return pattern.match(value).hasMatch();
}

bool isImmutableRevision(const QString &value)
{
    static const QRegularExpression commit(
        QStringLiteral("^(?:[0-9a-fA-F]{40}|[0-9a-fA-F]{64})$"));
    static const QRegularExpression release(
        QStringLiteral("^v?[0-9]+(\\.[0-9]+){0,3}$"));
    return commit.match(value).hasMatch() || release.match(value).hasMatch();
}

bool hasImmutableRevision(const QUrl &url)
{
    static const QSet<QString> revisionTokens = {
        QStringLiteral("resolve"), QStringLiteral("blob"), QStringLiteral("raw"),
    };
    const QStringList segments =
        url.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const QString host = url.host();
    if (host == QLatin1String("raw.githubusercontent.com")) {
        if (segments.value(2) == QLatin1String("refs")
            && segments.value(3) == QLatin1String("tags"))
            return segments.size() >= 6 && isImmutableRevision(segments.at(4));
        return segments.size() >= 4 && isImmutableRevision(segments.at(2));
    }
    if (host == QLatin1String("github.com")
        && segments.value(2) == QLatin1String("releases")) {
        return segments.size() >= 6 && segments.at(3) == QLatin1String("download")
            && isImmutableRevision(segments.at(4));
    }
    for (int i = 0; i + 1 < segments.size(); ++i) {
        if (segments.at(i) == QLatin1String("refs")
            && (segments.at(i + 1) == QLatin1String("heads")
                || segments.at(i + 1) == QLatin1String("remotes")))
            return false;
        if (!revisionTokens.contains(segments.at(i).toLower()))
            continue;
        if (!isImmutableRevision(segments.at(i + 1)))
            return false;
    }
    return true;
}

bool hostAllowed(const QUrl &url, const QStringList &allowedHosts)
{
    const QString host = url.host().toLower();
    if (host.isEmpty())
        return false;
    for (const QString &allowed : allowedHosts) {
        if (allowed.trimmed().toLower() == host)
            return true;
    }
    return false;
}

QStringList stringList(const QJsonValue &value)
{
    QStringList result;
    const QJsonArray array = value.toArray();
    for (const QJsonValue &entry : array) {
        const QString text = entry.toString();
        if (!text.isEmpty())
            result.append(text);
    }
    return result;
}

} // namespace

AiCatalog::AiCatalog()
{
    QSet<QString> seen;
    const bool allowMock =
        qEnvironmentVariable("LIGHTNING_AI_ALLOW_MOCK") == QLatin1String("1");

    QString directory = QString::fromLatin1(kCatalogDir);
    QStringList files = QDir(directory)
                            .entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
#ifdef LIGHTNING_AI_TEST_CATALOG_DIR
    if (files.isEmpty()) {
        directory = QStringLiteral(LIGHTNING_AI_TEST_CATALOG_DIR);
        files = QDir(directory)
                    .entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    }
#endif
    QString mockPath = QString::fromLatin1(kMockCatalog);
#ifdef LIGHTNING_AI_TEST_MOCK_CATALOG
    if (!QFile::exists(mockPath))
        mockPath = QStringLiteral(LIGHTNING_AI_TEST_MOCK_CATALOG);
#endif
    QStringList scan = files;
    if (allowMock && !scan.contains(QStringLiteral("catalog-mock.json"))
        && QFile::exists(mockPath)) {
        scan.append(QStringLiteral("catalog-mock.json"));
    }

    for (const QString &name : scan) {
        if (name == QLatin1String("catalog-mock.json") && !allowMock)
            continue;

        const QString path = (name == QLatin1String("catalog-mock.json")
                              && !files.contains(name))
            ? mockPath
            : directory + QLatin1Char('/') + name;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            qCWarning(lightningAi) << "catalog file unreadable";
            continue;
        }
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            qCWarning(lightningAi) << "catalog file malformed";
            continue;
        }
        const QJsonArray models = document.object().value(QStringLiteral("models")).toArray();
        for (const QJsonValue &value : models) {
            if (!value.isObject()) {
                ++m_skipped;
                continue;
            }
            QString reason;
            auto entry = parseEntry(value.toObject(), &reason);
            if (!entry) {
                ++m_skipped;
                qCWarning(lightningAi).noquote()
                    << "skipped catalog entry id="
                    << value.toObject().value(QStringLiteral("id")).toString()
                    << "reason=" << reason;
                continue;
            }
            if (seen.contains(entry->id))
                continue;
            seen.insert(entry->id);
            m_entries.append(*entry);
        }
    }
}

QList<CatalogEntry> AiCatalog::entries(Capability capability) const
{
    QList<CatalogEntry> result;
    for (const CatalogEntry &entry : m_entries) {
        if (entry.capabilities.contains(capability))
            result.append(entry);
    }
    return result;
}

std::optional<CatalogEntry> AiCatalog::entry(const QString &id) const
{
    for (const CatalogEntry &entry : m_entries) {
        if (entry.id == id)
            return entry;
    }
    return std::nullopt;
}

std::optional<CatalogEntry> AiCatalog::parseEntry(const QJsonObject &object,
                                                  QString *reason)
{
    auto reject = [reason](const char *why) -> std::optional<CatalogEntry> {
        if (reason)
            *reason = QString::fromLatin1(why);
        return std::nullopt;
    };

    CatalogEntry entry;
    entry.id = object.value(QStringLiteral("id")).toString();
    entry.engine = object.value(QStringLiteral("engine")).toString();
    entry.format = object.value(QStringLiteral("format")).toString();
    entry.displayName = object.value(QStringLiteral("displayName")).toString();
    entry.publisher = object.value(QStringLiteral("publisher")).toString();
    entry.license = object.value(QStringLiteral("license")).toString();
    entry.licenseUrl = object.value(QStringLiteral("licenseUrl")).toString();
    entry.homepage = object.value(QStringLiteral("homepage")).toString();
    entry.allowedHosts = stringList(object.value(QStringLiteral("allowedHosts")));
    entry.languages = stringList(object.value(QStringLiteral("languages")));
    entry.minEngineVersion = object.value(QStringLiteral("minEngineVersion")).toString();
    entry.recommended = object.value(QStringLiteral("recommended")).toBool();

    if (entry.id.isEmpty())
        return reject("missing id");
    if (!isSafePathComponent(entry.id))
        return reject("unsafe id");
    if (entry.engine.isEmpty())
        return reject("missing engine");
    if (!isSafePathComponent(entry.engine))
        return reject("unsafe engine");
    if (entry.format.isEmpty())
        return reject("missing format");
    if (entry.publisher.isEmpty())
        return reject("missing publisher");
    if (entry.license.isEmpty())
        return reject("missing license");

    const QJsonArray capabilities = object.value(QStringLiteral("capabilities")).toArray();
    for (const QJsonValue &value : capabilities) {
        if (const auto capability = capabilityFromId(value.toString()))
            entry.capabilities.append(*capability);
    }
    if (entry.capabilities.isEmpty())
        return reject("no capabilities");

    if (entry.allowedHosts.isEmpty())
        return reject("no allowed hosts");

    const QJsonArray files = object.value(QStringLiteral("files")).toArray();
    if (files.isEmpty())
        return reject("no files");
    QStringList names;
    qint64 storageBytes = 0;
    for (const QJsonValue &value : files) {
        const QJsonObject fileObject = value.toObject();
        CatalogFile file;
        file.name = fileObject.value(QStringLiteral("name")).toString();
        file.url = fileObject.value(QStringLiteral("url")).toString();
        file.size = fileObject.value(QStringLiteral("size")).toInteger();
        file.sha256 = fileObject.value(QStringLiteral("sha256")).toString();

        const QUrl url(file.url);
        if (file.url.isEmpty() || url.scheme() != QLatin1String("https"))
            return reject("insecure url");
        if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty()
            || url.port(-1) != -1 || !url.query().isEmpty()
            || !url.fragment().isEmpty())
            return reject("mutable url");
        if (!hasImmutableRevision(url))
            return reject("mutable revision");
        if (file.size <= 0)
            return reject("missing size");
        if (!isValidSha256(file.sha256))
            return reject("missing sha256");
        if (!hostAllowed(url, entry.allowedHosts))
            return reject("host not allowed");
        if (file.name.isEmpty())
            return reject("missing file name");
        if (!isSafePathComponent(file.name))
            return reject("unsafe file name");
        if (names.contains(file.name, Qt::CaseInsensitive))
            return reject("duplicate file name");
        const QJsonValue compression = fileObject.value(QStringLiteral("compression"));
        const QJsonValue unpackedSize = fileObject.value(QStringLiteral("unpackedSize"));
        const QJsonValue unpackedHash = fileObject.value(QStringLiteral("unpackedSha256"));
        if (!compression.isUndefined()) {
            if (compression.toString() != QLatin1String("gzip"))
                return reject("unsupported compression");
            file.gzip = GzipIntegrity{unpackedSize.toInteger(), unpackedHash.toString()};
            if (file.gzip->size <= 0 || !isValidSha256(file.gzip->sha256))
                return reject("invalid unpacked integrity");
        } else if (!unpackedSize.isUndefined() || !unpackedHash.isUndefined()) {
            return reject("missing compression");
        }
        for (const qint64 size : {file.size, file.gzip ? file.gzip->size : 0}) {
            if (size > std::numeric_limits<qint64>::max() - storageBytes)
                return reject("files too large");
            storageBytes += size;
        }
        names.append(file.name);
        entry.files.append(file);
    }

    const QJsonArray pairs = object.value(QStringLiteral("languagePairs")).toArray();
    for (const QJsonValue &value : pairs) {
        const QJsonArray pair = value.toArray();
        if (pair.size() != 2)
            continue;
        entry.languagePairs.append({pair.at(0).toString(), pair.at(1).toString()});
    }
    if (entry.format == QLatin1String("bergamot")) {
        const bergamot::BergamotFiles bundle(names);
        if (!bundle.missingFile().isEmpty())
            return reject("incomplete Bergamot bundle");
        if (entry.languagePairs.isEmpty()
            || entry.languagePairs.first().first.isEmpty()
            || entry.languagePairs.first().second.isEmpty())
            return reject("missing translation direction");
    }

    return entry;
}

} // namespace lightning::ai
