#pragma once

#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <memory>

class SettingsManager;
class SoundSourceSnapshot;

// Resolves each bundled sound event to a file the player can open: the user's
// converted copy when one is set and readable, otherwise the bundled WAV.
// Custom files live in the install's data directory; settings keeps only the
// file name.
class SoundRegistry : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY changed)

public:
    enum class ImportError {
        None,
        UnknownEvent,
        Unreadable,
        TooLarge,
        TooLong,
        Undecodable,
        StoreFailed,
    };

    explicit SoundRegistry(SettingsManager *settings,
                           QObject *parent = nullptr);
    SoundRegistry(SettingsManager *settings, const QString &dataDir,
                  QObject *parent = nullptr);
    ~SoundRegistry() override;

    static const QStringList &events();
    static QString builtinPath(const QString &event);
    // Elements the importer needs to decode every advertised format.
    static QStringList decoderElements();
    static QStringList missingDecoderElements();
    static void setFallbackDecodeForTest(bool on);
    static void setImportDelayForTest(int ms);

    QString dataDir() const { return m_dataDir; }
    std::shared_ptr<const SoundSourceSnapshot> sourceSnapshot() const
    { return m_sources; }
    QString sourcePath(const QString &event) const;
    QUrl sourceUrl(const QString &event) const;
    QString customFileName(const QString &event) const;
    Q_INVOKABLE bool hasCustom(const QString &event) const;

    ImportError importFile(const QString &event, const QUrl &source);
    static ImportError decodeProbe(const QByteArray &bytes, int maxMs,
                                   qint64 *pcmBytes = nullptr);
    static QString errorText(ImportError error);

    Q_INVOKABLE int importSound(const QString &event, const QUrl &source);
    Q_INVOKABLE void resetSound(const QString &event);
    Q_INVOKABLE bool hasCustomSound(const QString &event) const;
    Q_INVOKABLE QUrl soundUrl(const QString &event) const;

    int revision() const { return m_revision; }

Q_SIGNALS:
    void changed();
    void importFinished(int requestId, const QString &event,
                        const QString &errorText);

private:
    struct ImportGate
    {
        QMutex mutex;
        QObject *target = nullptr;
    };

    void reload();
    void publish();
    void updateSources();
    ImportError store(const QString &event, const QByteArray &wav);
    void finishImport(int requestId, const QString &event,
                      ImportError error, const QByteArray &wav);
    void reportImport(int requestId, const QString &event, ImportError error);

    SettingsManager *m_settings = nullptr;
    QString m_dataDir;
    mutable QMutex m_mutex;
    QHash<QString, QString> m_custom;
    std::shared_ptr<SoundSourceSnapshot> m_sources;
    QHash<QString, quint64> m_latestImport;
    std::shared_ptr<ImportGate> m_importGate;
    quint64 m_nextImport = 0;
    int m_revision = 0;
};
