#pragma once

#include "ai/AiTypes.h"

#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <optional>

namespace lightning::ai {

struct GzipIntegrity
{
    qint64 size = 0;
    QString sha256;
};

struct CatalogFile
{
    QString name;
    QString url;
    qint64 size = 0;
    QString sha256;
    std::optional<GzipIntegrity> gzip;

    qint64 installedSize() const { return gzip ? gzip->size : size; }
    const QString &installedSha256() const { return gzip ? gzip->sha256 : sha256; }
};

struct CatalogEntry
{
    QString id;
    QString engine;
    QString format;
    QString displayName;
    QString publisher;
    QString license;
    QString licenseUrl;
    QString homepage;
    QList<Capability> capabilities;
    QList<CatalogFile> files;
    QStringList allowedHosts;
    QStringList languages;
    QList<QPair<QString, QString>> languagePairs;
    QString minEngineVersion;
    bool recommended = false;
};

class AiCatalog
{
public:
    AiCatalog();

    QList<CatalogEntry> entries(Capability capability) const;
    QList<CatalogEntry> allEntries() const { return m_entries; }
    std::optional<CatalogEntry> entry(const QString &id) const;
    int skippedForTest() const { return m_skipped; }

    // Validates one catalog entry; reason is non-empty when it is rejected.
    static std::optional<CatalogEntry> parseEntry(const QJsonObject &object,
                                                  QString *reason = nullptr);

private:
    QList<CatalogEntry> m_entries;
    int m_skipped = 0;
};

} // namespace lightning::ai
