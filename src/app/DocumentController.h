#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

class MatrixClient;

// Owns the publish state of one open document: the root becomes editable only
// after the SDK reports its server event id, and edit status comes from the
// durable queue rather than from a local cache.
class DocumentController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString documentId READ documentId NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(bool canEdit READ canEdit NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(int pendingBatches READ pendingBatches NOTIFY changed)

public:
    explicit DocumentController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);

    QString documentId() const { return m_documentId; }
    QString status() const { return m_status; }
    bool canEdit() const;
    QString error() const { return m_error; }
    int pendingBatches() const;

    Q_INVOKABLE bool createDocument(const QString &roomId,
                                    const QString &title,
                                    const QString &initChangeBase64);
    Q_INVOKABLE bool appendEdits(const QStringList &base64Changes);
    Q_INVOKABLE void flush();
    Q_INVOKABLE void close();

Q_SIGNALS:
    void changed();

private:
    enum class BatchKind { Root, Change };
    enum class BatchState { Saving, SavedLocally, Shared, Failed };

    struct Batch {
        BatchKind kind = BatchKind::Change;
        BatchState state = BatchState::Saving;
        QStringList changes;
        bool admitted = false;
        quint64 seq = 0;
    };

    static constexpr int kMaxBatchChanges = 8;
    static constexpr int kMaxBatchBytes = 32 * 1024;
    static constexpr int kMaxBufferedChanges = 1024;
    // Well below the SDK queue's 512-request cap.
    static constexpr int kMaxInFlightBatches = 32;

    void onProductEventFinished(quint64 opId, int kind,
                                const QString &roomId,
                                const QString &documentId,
                                const QString &sessionId,
                                quint64 viewGeneration, bool ok,
                                bool shared, const QString &stage,
                                const QString &eventId,
                                const QString &category);
    void flushBuffered();
    void resetState();
    int bufferedBatchCount() const;
    void updateStatus();
    void setStatus(const QString &status, const QString &error = QString());
    static bool splitBatches(const QStringList &changes,
                             QVector<QStringList> *batches);

    MatrixClient *m_client = nullptr;
    QString m_roomId;
    QString m_docUuid;
    QString m_actorNonce;
    QString m_documentId;
    QString m_status = QStringLiteral("unavailable");
    QString m_error;
    quint64 m_rootOp = 0;
    QHash<quint64, Batch> m_batches;
    QStringList m_buffer;
    bool m_bufferFailed = false;
    quint64 m_nextSeq = 0;
    QTimer m_idleTimer;
    QTimer m_maxTimer;
    QMetaObject::Connection m_finished;

    friend class DocumentControllerTest;
};
