#pragma once

#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QStringList>

#include <functional>
#include <optional>

namespace lightning::ai {

struct EngineInfo {
    QString id;
    QString path;
    QString version;
    QList<Capability> capabilities;
    QStringList modelFormats;
    bool installed = false;
};

class AiEngineRegistry : public QObject
{
    Q_OBJECT

public:
    explicit AiEngineRegistry(AiRuntimeFactory *factory, QObject *parent = nullptr);

    QList<EngineInfo> engines(Capability capability) const;
    QList<EngineInfo> allEngines() const { return m_engines.values(); }
    std::optional<EngineInfo> engine(const QString &id) const;
    void refresh();
    void ensureHello(const QString &engineId,
                     std::function<void(const EngineInfo &)> callback);
    int spawnCountForTest() const { return m_spawnCount; }

    void setSearchDirectoriesForTest(const QStringList &directories);

signals:
    void enginesChanged();

private:
    struct CacheEntry {
        QString path;
        qint64 size = 0;
        QDateTime modified;
        bool helloDone = false;
        EngineInfo answer;
    };

    QStringList searchDirectories() const;
    void applyHello(const QString &engineId, bool ok, const QJsonObject &hello);
    void finishHello(const QString &engineId, bool ok, const QJsonObject &hello);

    AiRuntimeFactory *m_factory = nullptr;
    QMap<QString, EngineInfo> m_engines;
    QHash<QString, CacheEntry> m_cache;
    QHash<QString, AiRuntime *> m_connected;
    QHash<QString, QList<std::function<void(const EngineInfo &)>>> m_pending;
    QSet<QString> m_inFlight;
    QStringList m_searchOverride;
    bool m_searchOverrideSet = false;
    int m_spawnCount = 0;
};

} // namespace lightning::ai
