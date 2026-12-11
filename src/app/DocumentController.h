#pragma once

#include "app/DocumentVersionsModel.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

class MatrixClient;

// Owns one account-bound editor. Identity (account, room, root) is captured
// at open/create and never follows pane focus or later account changes; a
// retired scope clears its text. The root becomes editable only after the
// SDK reports its server event id, and edit status comes from the durable
// queue rather than from a local cache.
class DocumentController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString accountId READ accountId NOTIFY scopeChanged)
    Q_PROPERTY(QString roomId READ roomId NOTIFY scopeChanged)
    Q_PROPERTY(QString documentId READ documentId NOTIFY scopeChanged)
    Q_PROPERTY(QString text READ text NOTIFY textChanged)
    Q_PROPERTY(int selectionStart READ selectionStart NOTIFY textChanged)
    Q_PROPERTY(int selectionEnd READ selectionEnd NOTIFY textChanged)
    Q_PROPERTY(QStringList heads READ heads NOTIFY textChanged)
    Q_PROPERTY(int pendingLocalEdits READ pendingLocalEdits NOTIFY textChanged)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(bool canEdit READ canEdit NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(int pendingBatches READ pendingBatches NOTIFY changed)
    Q_PROPERTY(DocumentVersionsModel *versions READ versions CONSTANT)
    Q_PROPERTY(QString versionText READ versionText NOTIFY versionChanged)
    Q_PROPERTY(QString versionId READ versionId NOTIFY versionChanged)
    Q_PROPERTY(QString versionLabel READ versionLabel NOTIFY versionChanged)
    Q_PROPERTY(QString versionSender READ versionSender NOTIFY versionChanged)
    Q_PROPERTY(qint64 versionTimestampMs READ versionTimestampMs NOTIFY versionChanged)
    Q_PROPERTY(bool viewingVersion READ viewingVersion NOTIFY versionChanged)
    Q_PROPERTY(QString versionError READ versionError NOTIFY versionChanged)
    Q_PROPERTY(bool hasRestorePreview READ hasRestorePreview NOTIFY restoreChanged)
    Q_PROPERTY(QString restoreVersionId READ restoreVersionId NOTIFY restoreChanged)
    Q_PROPERTY(QString restoreVersionLabel READ restoreVersionLabel NOTIFY restoreChanged)
    Q_PROPERTY(QString restoreCurrentText READ restoreCurrentText NOTIFY restoreChanged)
    Q_PROPERTY(QString restoreVersionText READ restoreVersionText NOTIFY restoreChanged)
    Q_PROPERTY(QStringList restoreExpectedHeads READ restoreExpectedHeads NOTIFY restoreChanged)
    Q_PROPERTY(bool restoreStale READ restoreStale NOTIFY restoreChanged)
    Q_PROPERTY(QString restoreError READ restoreError NOTIFY restoreChanged)

public:
    explicit DocumentController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);

    QString accountId() const { return m_accountId; }
    QString roomId() const { return m_roomId; }
    QString documentId() const { return m_documentId; }
    QString text() const { return m_text; }
    int selectionStart() const { return m_selectionStart; }
    int selectionEnd() const { return m_selectionEnd; }
    QStringList heads() const { return m_heads; }
    int pendingLocalEdits() const { return int(m_pendingSpans); }
    QString status() const { return m_status; }
    bool canEdit() const;
    QString error() const { return m_error; }
    int pendingBatches() const { return int(m_batches.size()); }
    quint64 viewGeneration() const { return m_viewGeneration; }
    DocumentVersionsModel *versions() const { return m_versions; }
    QString versionText() const { return m_versionText; }
    QString versionId() const { return m_versionId; }
    QString versionLabel() const { return m_versionLabel; }
    QString versionSender() const { return m_versionSender; }
    qint64 versionTimestampMs() const { return m_versionTimestampMs; }
    bool viewingVersion() const { return !m_versionId.isEmpty(); }
    QString versionError() const { return m_versionError; }
    bool hasRestorePreview() const { return m_hasRestorePreview; }
    QString restoreVersionId() const { return m_restoreVersionId; }
    QString restoreVersionLabel() const { return m_restoreVersionLabel; }
    QString restoreCurrentText() const { return m_restoreCurrentText; }
    QString restoreVersionText() const { return m_restoreVersionText; }
    QStringList restoreExpectedHeads() const { return m_restoreExpectedHeads; }
    bool restoreStale() const { return m_restoreStale; }
    QString restoreError() const { return m_restoreError; }

    Q_INVOKABLE bool createDocument(const QString &roomId,
                                    const QString &title,
                                    const QString &initChangeBase64);
    // Captures account/room/root for one existing document and subscribes to
    // its product events. Text arrives through applyRemotePatch; until the
    // first patch the editor stays in "loading" and cannot edit.
    Q_INVOKABLE bool openDocument(const QString &accountId,
                                  const QString &roomId,
                                  const QString &rootEventId,
                                  const QString &docUuid,
                                  const QString &actorNonce);
    Q_INVOKABLE bool appendEdits(const QStringList &base64Changes);
    // Applies one local UTF-16 edit span to the mirror text. The span is
    // handed to the CRDT layer through localEditRequested; it is never
    // emitted for remote patches.
    Q_INVOKABLE bool applyLocalEdit(int startUtf16, int deleteCountUtf16,
                                    const QString &insertedText);
    Q_INVOKABLE void setSelection(int startUtf16, int endUtf16);
    Q_INVOKABLE void flush();
    Q_INVOKABLE void close();
    // Sends one named checkpoint for the current known heads. The entry
    // joins the model only on the SDK sent confirmation.
    Q_INVOKABLE bool saveVersion(const QString &label);
    // Opens the immutable historical view for one stored version. Never
    // touches the current text, heads or send queue; missing history is
    // reported through versionError instead of falling back to current text.
    Q_INVOKABLE bool selectVersion(const QString &eventId);
    Q_INVOKABLE void closeVersionView();
    Q_INVOKABLE void refreshVersions();
    // Captures the current heads beside the selected version text. Nothing is
    // queued or mutated; a later head change marks the preview stale.
    Q_INVOKABLE bool prepareRestore(const QString &versionEventId);
    // Revalidates permission and the captured heads. Stale heads refresh the
    // preview and refuse; refreshed heads must be confirmed again.
    Q_INVOKABLE bool confirmRestore(const QString &checkpointLabel = QString());
    Q_INVOKABLE void cancelRestore();

    // Applies a remote CRDT patch result (full current text + heads) under
    // the echo-suppression guard: no localEditRequested, no send. Stale
    // generations and foreign scopes are ignored.
    bool applyRemotePatch(const QString &newText, const QStringList &newHeads,
                          quint64 viewGeneration);
    // Admits one SDK-delivered version event under the captured scope.
    // Foreign roots, malformed labels/heads and duplicate event ids are
    // ignored without touching current editor state.
    bool handleVersionEvent(const QString &roomId, const QString &documentId,
                            const QString &eventId, const QString &senderId,
                            const QVariantMap &content,
                            quint64 viewGeneration);
    void handleRoomLeft();
    void handleAccountRetired();

Q_SIGNALS:
    void changed();
    void scopeChanged();
    void textChanged();
    void versionChanged();
    void restoreChanged();
    void localEditRequested(int startUtf16, int deleteCountUtf16,
                            const QString &insertedText);

private:
    enum class BatchKind { Root, Change, Version };
    enum class BatchState { Saving, SavedLocally, Shared, Failed };

    struct Batch {
        BatchKind kind = BatchKind::Change;
        BatchState state = BatchState::Saving;
        QString label;
        QStringList heads;
    };

    static constexpr int kMaxBatchChanges = 8;
    static constexpr int kMaxBatchBytes = 32 * 1024;
    static constexpr int kMaxBufferedChanges = 1024;
    static constexpr int kMaxPendingSpans = 1024;
    static constexpr int kMaxTextUtf8Bytes = 64 * 1024;
    static constexpr int kMaxHeads = 256;

    void onProductEventFinished(quint64 opId, int kind,
                                const QString &roomId,
                                const QString &documentId,
                                const QString &sessionId,
                                quint64 viewGeneration, bool ok,
                                bool shared, const QString &stage,
                                const QString &eventId,
                                const QString &category);
    void flushBuffered();
    void updateStatus();
    void setStatus(const QString &status, const QString &error = QString());
    void clearScope();
    void retireScope(const QString &error);
    void subscribeToCaptured();
    void unsubscribeCaptured();
    void clearVersionView();
    void setVersionError(const QString &error);
    void clearRestorePreview();
    void setRestoreError(const QString &error);
    static bool headsEqual(const QStringList &left, const QStringList &right);
    static bool spanBetween(const QString &before, const QString &after,
                            int *start, int *deleteCount, QString *inserted);
    static int scalarCount(const QString &text);
    static bool validHeads(const QStringList &heads);
    static bool dedupHeads(QStringList *heads);
    static bool splitBatches(const QStringList &changes,
                             QVector<QStringList> *batches);
    static bool isUtf16Boundary(const QString &text, int pos);
    static int snapToBoundary(const QString &text, int pos);
    static bool hasUnpairedSurrogate(const QString &text);
    static int mapPositionAcrossPatch(int pos, int oldLength, int prefix,
                                      int suffix, int newLength);

    MatrixClient *m_client = nullptr;
    QString m_accountId;
    QString m_roomId;
    QString m_docUuid;
    QString m_actorNonce;
    QString m_documentId;
    QString m_text;
    int m_selectionStart = 0;
    int m_selectionEnd = 0;
    QStringList m_heads;
    int m_pendingSpans = 0;
    bool m_applyingRemote = false;
    QString m_status = QStringLiteral("unavailable");
    QString m_error;
    quint64 m_rootOp = 0;
    quint64 m_viewGeneration = 0;
    DocumentVersionsModel *m_versions = nullptr;
    QString m_versionText;
    QString m_versionId;
    QString m_versionLabel;
    QString m_versionSender;
    qint64 m_versionTimestampMs = -1;
    QString m_versionError;
    quint64 m_versionSelection = 0;
    bool m_hasRestorePreview = false;
    QString m_restoreVersionId;
    QString m_restoreVersionLabel;
    QString m_restoreCurrentText;
    QString m_restoreVersionText;
    QStringList m_restoreExpectedHeads;
    bool m_restoreStale = false;
    QString m_restoreError;
    quint64 m_restoreGeneration = 0;
    QString m_pendingRestoreCheckpoint;
    QString m_pendingRestoreText;
    QStringList m_pendingRestoreHeads;
    QHash<quint64, Batch> m_batches;
    QStringList m_buffer;
    QTimer m_idleTimer;
    QTimer m_maxTimer;
    QMetaObject::Connection m_finished;

    friend class DocumentControllerTest;
};
