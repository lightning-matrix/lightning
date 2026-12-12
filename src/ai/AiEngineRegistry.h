#pragma once

#include "ai/AiRuntimeClient.h"
#include "ai/AiTypes.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QObject>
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
    bool verified = false;
    bool helloAttempted = false;

    bool operator==(const EngineInfo &) const = default;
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
    void setApplicationDirForTest(const QString &directory);
    void setHelloTimeoutForTest(int milliseconds);

    static QStringList directoriesForApplicationDir(const QString &appDir,
                                                    const QString &runtimeDir);

signals:
    void enginesChanged();
    void runtimeRestarted(const QString &engineId);

private:
    struct CacheEntry {
        QString path;
        qint64 size = 0;
        QDateTime modified;
        bool helloDone = false;
        EngineInfo answer;
    };

    struct InFlightHello {
        quint64 serial = 0;
        quint64 request = 0;
        QString path;
        qint64 size = 0;
        QDateTime modified;
        bool retried = false;
    };

    QStringList searchDirectories() const;
    void startHello(const QString &engineId, bool retried = false);
    void finishHello(const QString &engineId, quint64 serial, quint64 request, bool ok,
                     const QJsonObject &hello);
    void runtimeDestroyed(const QString &engineId, quint64 serial);
    void settlePending(const QString &engineId);
    void clearHelloConnections(const QString &engineId);
    void discardPublishedAnswer(const QString &engineId);

    AiRuntimeFactory *m_factory = nullptr;
    QMap<QString, EngineInfo> m_engines;
    QHash<QString, CacheEntry> m_cache;
    QHash<QString, QMetaObject::Connection> m_helloConnections;
    QHash<QString, QMetaObject::Connection> m_runtimeConnections;
    QHash<QString, InFlightHello> m_inFlight;
    QHash<QString, QList<std::function<void(const EngineInfo &)>>> m_pending;
    quint64 m_helloSerial = 0;
    QStringList m_searchOverride;
    bool m_searchOverrideSet = false;
    QString m_appDirOverride;
    bool m_appDirOverrideSet = false;
    int m_spawnCount = 0;
    int m_helloTimeoutMs = 5000;
};

} // namespace lightning::ai
