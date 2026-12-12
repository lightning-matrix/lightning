#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>

class QSemaphore;
class QTemporaryDir;

struct ArchiveOpenJob
{
    quint64 opId = 0;
    quint64 hookGeneration = 0;
    std::shared_ptr<std::atomic_bool> cancelled;
    std::shared_ptr<QSemaphore> done;
    QString scratchPath;
};

// Opens one encrypted offline archive into an ephemeral encrypted index.
// The passphrase and the index key live only for the open operation; the
// scratch directory is removed once the worker has actually finished.
class ArchiveOpenController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool opened READ opened NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString generation READ generation NOTIFY changed)
    Q_PROPERTY(QString archiveId READ archiveId NOTIFY changed)
    Q_PROPERTY(QVariantList rooms READ rooms NOTIFY changed)
    Q_PROPERTY(QVariantMap coverage READ coverage NOTIFY changed)
public:
    explicit ArchiveOpenController(QObject *parent = nullptr);
    ~ArchiveOpenController() override;

    bool busy() const { return m_busy; }
    bool opened() const { return m_handle != 0; }
    QString error() const { return m_error; }
    QString generation() const { return m_generation; }
    QString archiveId() const { return m_archiveId; }
    QVariantList rooms() const { return m_rooms; }
    QVariantMap coverage() const { return m_coverage; }
    quint64 handle() const { return m_handle; }
    QString scratchPath() const;

    Q_INVOKABLE void openArchive(const QString &path, const QString &passphrase);
    Q_INVOKABLE void cancelOpen();
    Q_INVOKABLE void closeArchive();

    QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit);
    QVariantList search(const QString &query, qint64 offset, qint64 limit);
    QByteArray media(qint64 ordinal);
    qint64 mediaSize(qint64 ordinal);
    bool hasMedia(qint64 ordinal);

    // Test seam: deterministic index-key hex from the worker's random words.
    static QByteArray keyHexForWords(quint64 w0, quint64 w1, quint64 w2, quint64 w3);

    // Test seam: runs instead of the Rust open when set (worker thread).
    void setOpenHookForTest(
        std::function<bool(const QString &, const QString &,
                           const std::shared_ptr<std::atomic_bool> &)> hook)
    {
        m_openHook = std::move(hook);
    }

Q_SIGNALS:
    void changed();
    void archiveOpened();
    void failed(const QString &error);
    void openCancelled();

private:
    void finishOpen(const std::shared_ptr<ArchiveOpenJob> &job, quint64 handle,
                    const QVariantMap &info, const QString &errorCode);
    void removeScratch();

    quint64 m_handle = 0;
    quint64 m_nextHookGeneration = 1;
    bool m_busy = false;
    QString m_error;
    QString m_generation;
    QString m_archiveId;
    QVariantList m_rooms;
    QVariantMap m_coverage;
    std::shared_ptr<ArchiveOpenJob> m_job;
    std::unique_ptr<QTemporaryDir> m_scratch;
    std::function<bool(const QString &, const QString &,
                       const std::shared_ptr<std::atomic_bool> &)> m_openHook;
};
