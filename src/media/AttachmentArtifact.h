#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>
#include <memory>

class QIODevice;
class QTemporaryDir;
class QThread;
class AttachmentArtifactWorker;

using AttachmentArtifactChunkHook = std::function<void(qint64 chunkBytes)>;

struct AttachmentArtifactControl
{
    mutable QMutex mutex;
    QSet<quint64> cancelled;
    AttachmentArtifactChunkHook chunkHook;
    qint64 shortReadAfter = -1;
};

struct AttachmentArtifactJob
{
    quint64 serial = 0;
    QString id;
    quint64 revision = 0;
    QString displayName;
    QString sourcePath;
    QByteArray bytes;
    QString destPath;
    qint64 expectedSize = 0;
    quint64 generation = 0;
};

// Session-scoped owner of immutable attachment bytes. One instance per
// account: an id is meaningful only inside the store that created it.
class AttachmentArtifactStore : public QObject
{
    Q_OBJECT

public:
    explicit AttachmentArtifactStore(QObject *parent = nullptr);
    ~AttachmentArtifactStore() override;

    // Asynchronous; returns an opaque id, or "" when the copy queue is full.
    QString beginFromFile(const QString &path, const QString &mime,
                          const QString &displayName = {});
    QString beginFromBytes(const QByteArray &bytes, const QString &mime,
                           const QString &displayName = {});
    // Synchronous bounded copy for small inputs the caller needs at once.
    // Returns "" on failure and sets *category when given.
    QString beginFromFileNow(const QString &path, const QString &mime,
                             const QString &displayName = {},
                             QString *category = nullptr);
    QString beginFromBytesNow(const QByteArray &bytes, const QString &mime,
                              const QString &displayName = {},
                              QString *category = nullptr);

    // Returns the new revision number, or 0 for an unknown id.
    quint64 newRevision(const QString &id, const QByteArray &bytes);
    quint64 newRevisionFromFile(const QString &id, const QString &path);

    // Read-only view of the owned copy. The old revision stays readable until
    // its last reader is closed; later revisions do not replace its bytes.
    std::unique_ptr<QIODevice> openReader(const QString &id, quint64 revision);
    QString pathFor(const QString &id, quint64 revision) const;

    bool release(const QString &id);
    void cancel(const QString &id);
    void clearAccount();

    static constexpr qint64 kChunkBytes = 64 * 1024;
    static constexpr int kMaxPendingCopies = 16;

    void setChunkHookForTest(AttachmentArtifactChunkHook hook);
    void setShortReadAfterForTest(qint64 bytes);

    QString scratchDirForTest() const;
    int ownedFileCountForTest() const;

Q_SIGNALS:
    void ready(const QString &id, quint64 revision, qint64 byteLength,
               const QByteArray &sha256);
    void failed(const QString &id, const QString &category);

private:
    friend class AttachmentArtifactWorker;

    struct Revision
    {
        QString path;
        qint64 length = 0;
        QByteArray sha256;
        int readers = 0;
        bool superseded = false;
    };
    struct Entry
    {
        QString mime;
        quint64 nextRevision = 1;
        quint64 currentRevision = 0;
        bool released = false;
        QHash<quint64, Revision> revisions;
    };

    void enqueueJob(const QString &id, quint64 revision,
                    const QString &sourcePath, const QByteArray &bytes,
                    qint64 expectedSize, quint64 generation,
                    const QString &displayName);
    QString destinationPath(const QString &id, quint64 revision,
                            const QString &displayName) const;
    bool storeRevision(const QString &id, quint64 revision, const QString &path,
                       qint64 byteLength, const QByteArray &sha256);
    void onCopyFinished(quint64 serial, const QString &id, quint64 revision,
                        bool ok, const QString &path, qint64 byteLength,
                        const QByteArray &sha256, const QString &category,
                        quint64 generation);
    void closeReader(const QString &id, quint64 revision);
    bool discardEntry(const QString &id);
    static QString newId();

    QHash<QString, Entry> m_entries;
    QHash<quint64, QString> m_liveTasks;
    quint64 m_nextSerial = 1;
    quint64 m_generation = 0;
    std::unique_ptr<QTemporaryDir> m_dir;
    std::shared_ptr<AttachmentArtifactControl> m_control;
    QThread *m_thread = nullptr;
    AttachmentArtifactWorker *m_worker = nullptr;
};


// Owns an artifact until the backend generation that could still read it has
// retired. The shared store reference keeps the copy alive after a composer is
// destroyed; retire() removes it on the GUI thread.
class AttachmentRetirementOwner : public QObject
{
    Q_OBJECT
public:
    static AttachmentRetirementOwner &instance();

    void hold(quint64 generation,
              const std::shared_ptr<AttachmentArtifactStore> &store,
              const QString &id);
    void retire(quint64 generation);

    int heldCountForTest() const;
    void clearForTest();

private:
    explicit AttachmentRetirementOwner(QObject *parent = nullptr);

    struct Held
    {
        std::shared_ptr<AttachmentArtifactStore> store;
        QString id;
    };
    mutable QMutex m_mutex;
    QHash<quint64, QList<Held>> m_held;
};

// Declared here because the build has no per-translation-unit moc.
class AttachmentArtifactWorker : public QObject
{
    Q_OBJECT

public:
    explicit AttachmentArtifactWorker(
        std::shared_ptr<AttachmentArtifactControl> control,
        QObject *parent = nullptr);

    void copy(const AttachmentArtifactJob &job);

Q_SIGNALS:
    void copyFinished(quint64 serial, const QString &id, quint64 revision,
                      bool ok, const QString &path, qint64 byteLength,
                      const QByteArray &sha256, const QString &category,
                      quint64 generation);

private:
    bool cancelled(quint64 serial) const;
    void retire(quint64 serial);
    void runChunkHook(qint64 chunkBytes) const;
    qint64 shortReadAfter() const;

    std::shared_ptr<AttachmentArtifactControl> m_control;
};
