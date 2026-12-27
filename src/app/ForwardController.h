#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

class MatrixClient;
class MediaBridge;
struct RoomInfo;

// Forwards a message by sending its content as a new, unrelated event; Matrix
// has no forward primitive.
//
// - Media is re-uploaded, never mxc-copied: the target room's members may not
//   be entitled to the source mxc, and an encrypted source's `file` block
//   carries keys that must not reach another room. The normal attachment path
//   re-encrypts for the target.
// - Text carries the plain body and sanitized composer-subset formatted_body
//   (mx-reply fallback, mention pills and room-id permalinks stripped).
// - The source's relation (reply, m.thread) is never carried over.
// - forwarded() fires only once the send is dispatched. Failures before
//   dispatch set `error`; a send refused afterwards is reported through
//   forwardFailed(), since the picker has already closed.
// - A selection pair counts as sent only on the backend's acknowledgement:
//   roomSendFinished for text, the room's send queue taking the file for an
//   attachment. progressDone counts settled pairs: sent, failed, or
//   unconfirmed. An unconfirmed copy may have been sent, so it is never
//   offered for retry.
// - A selection is dispatched strictly in order, one message at a time: the
//   backend keeps a room's sends in call order, so a text after an attachment
//   waits for its download. Each attachment is downloaded once for all targets.
// - Redacted, local-echo and undecryptable content is refused in begin(), and
//   per message in a selection, where the rest still goes.
//
// begin() takes an immutable snapshot of the activated row instead of
// re-resolving it later, because the model can change before a target is
// picked. Media bytes are still fetched fresh through MediaBridge.
class ForwardController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active NOTIFY changed)
    Q_PROPERTY(QString sourceRoomId READ sourceRoomId NOTIFY changed)
    Q_PROPERTY(QString sourceEventId READ sourceEventId NOTIFY changed)
    Q_PROPERTY(QString previewText READ previewText NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(bool selectionActive READ selectionActive NOTIFY changed)
    Q_PROPERTY(int progressDone READ progressDone NOTIFY changed)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY changed)
    Q_PROPERTY(int failureCount READ failureCount NOTIFY changed)
    Q_PROPERTY(int unconfirmedCount READ unconfirmedCount NOTIFY changed)
    // Failed copies that retryFailures() would send again.
    Q_PROPERTY(int retryableCount READ retryableCount NOTIFY changed)
    // { roomId, eventId, message, preview, retryable } per failed copy.
    Q_PROPERTY(QVariantList failures READ failures NOTIFY changed)
    // { eventId, preview, message } per selected message that cannot be
    // forwarded at all, so it can be shown before sending.
    Q_PROPERTY(QVariantList blockedMessages READ blockedMessages NOTIFY changed)
    Q_PROPERTY(QString forwardMode READ forwardMode NOTIFY changed)
    Q_PROPERTY(bool sourceAllowsLink READ sourceAllowsLink NOTIFY changed)
    Q_PROPERTY(bool selecting READ selecting NOTIFY changed)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY changed)

public:
    explicit ForwardController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setMediaBridge(MediaBridge *bridge);

    bool active() const { return m_active; }
    QString sourceRoomId() const { return m_sourceRoomId; }
    QString sourceEventId() const { return m_sourceEventId; }
    QString previewText() const { return m_previewText; }
    bool busy() const { return m_busy; }
    QString error() const { return m_error; }

    Q_INVOKABLE void begin(const QString &sourceRoomId,
                          const QString &sourceEventId,
                          const QVariantMap &snapshot);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void forwardTo(const QString &targetRoomId);

    Q_INVOKABLE void beginSelecting(const QString &sourceRoomId);
    Q_INVOKABLE void cancelSelecting();
    Q_INVOKABLE void toggleSelected(const QString &eventId,
                                    const QVariantMap &snapshot);
    Q_INVOKABLE bool isSelected(const QString &eventId) const;
    // A selection of exactly one attachment opens the single-message forward,
    // which can carry it. False: nothing was started, use the selection dialog.
    Q_INVOKABLE bool forwardSelectedAttachment();
    Q_INVOKABLE QStringList selectedEventIds() const { return m_selectedIds; }

    Q_INVOKABLE void beginSelection(const QString &sourceRoomId,
                                    const QVariantList &snapshots);
    Q_INVOKABLE void setForwardMode(const QString &mode);
    Q_INVOKABLE void sendSelection(const QVariantList &targets);
    Q_INVOKABLE void retryFailures();
    // Stops a running selection. Copies already handed over still settle; the
    // rest are reported as failed and can be retried.
    Q_INVOKABLE void cancelSending();
    // The dialog went away before everything settled: the rest continues
    // unwatched, and what fails is reported once through notice().
    Q_INVOKABLE void settleInBackground();

    // A serial (models/SendSerial.h) per confirmed forward the backend has not
    // stored yet; ending the session now would lose it. Text counts only until
    // it is handed over, since the backend stores it before it shuts down.
    QSet<quint64> unstoredSends() const;

    bool selectionActive() const { return m_selectionActive; }
    int progressDone() const { return m_progressDone; }
    int progressTotal() const { return m_progressTotal; }
    int failureCount() const { return int(m_failures.size()); }
    int unconfirmedCount() const { return m_unconfirmed; }
    int retryableCount() const { return int(m_failedPairs.size()); }
    QVariantList failures() const { return m_failures; }
    QVariantList blockedMessages() const;
    QString forwardMode() const { return m_mode; }
    bool sourceAllowsLink() const;
    static bool sourceRoomAllowsLink(const RoomInfo &room);
    bool selecting() const { return m_selecting; }
    int selectedCount() const { return int(m_selectionSnapshots.size()); }

public:
    static QString sanitizedForwardFilename(const QString &raw);

Q_SIGNALS:
    // Before `selecting` flips: views still show the rows as they were.
    void selectingAboutToChange();
    void changed();
    void forwarded(const QString &targetRoomId);
    void forwardFailed(const QString &targetRoomId, const QString &message);
    void notice(const QString &message);

private Q_SLOTS:
    void onAttachmentQueueFinished(quint64 opId, const QString &roomId,
                                   bool ok, const QString &category);
    void onRoomSendFinished(quint64 opId, const QString &roomId, bool ok,
                            const QString &category);
    void onMediaBytesForStar(const QString &mediaKey, bool ok,
                             const QByteArray &bytes, const QString &category);

private:
    void setSelecting(bool selecting);
    void resetToIdle();
    void setError(const QString &message);
    static bool snapshotIsMedia(const QVariantMap &snapshot);
    static bool snapshotHasTextSpoiler(const QVariantMap &snapshot);
    static QString buildPreview(const QVariantMap &snapshot);
    static QString mediaFileName(const QVariantMap &snapshot);
    static QString mediaCaption(const QVariantMap &snapshot);
    struct ContextAttribution {
        QString line;
        QString permalink;
        bool isEmpty() const { return line.isEmpty() && permalink.isEmpty(); }
        QString plainPrefix() const;
        QString htmlHeader() const;
    };
    struct TextPayload {
        QString body;
        QVariantMap bodySpec;
    };
    static QString bodyWithLinks(QString body, const QString &html);
    static TextPayload prepareTextPayload(
        const QVariantMap &snapshot,
        const ContextAttribution &attribution = {});
    static bool captionHasSpoiler(const QVariantMap &snapshot);
    static QString refusalFor(const QVariantMap &snapshot);

    struct PreparedMedia {
        QString key;
        QByteArray bytes;
        QString filename;
        QString mime;
        int width = 0;
        int height = 0;
        QString error;
        bool retryable = true;
    };
    static PreparedMedia prepareMedia(const QVariantMap &snapshot, bool ok,
                                      const QByteArray &bytes,
                                      const QString &category);
    QString mediaSendRefusal(const QVariantMap &snapshot,
                             const QString &threadRootId,
                             const QString &caption) const;
    quint64 sendMedia(const QVariantMap &snapshot, const PreparedMedia &media,
                      const QString &roomId, const QString &threadRootId,
                      const QString &caption);

    MatrixClient *m_client = nullptr;
    MediaBridge *m_mediaBridge = nullptr;

    bool m_active = false;
    bool m_busy = false;
    QString m_error;

    QString m_sourceRoomId;
    QString m_sourceEventId;
    QString m_previewText;

    // Frozen at begin() — never re-read from a live model.
    QVariantMap m_snapshot;

    struct Pending {
        QVariantMap snapshot;
        QString eventId;
        QString targetRoomId;
        QString threadRootId;
        ContextAttribution attribution;
        int index = 0;
        qint64 bytes = 0;
    };
    void pumpQueue();
    bool pumpMedia();
    void sendTextPair(const Pending &pair);
    bool batchRunning() const { return !m_queue.isEmpty() || !m_inFlight.isEmpty(); }
    void dropBatch();
    void abandonQueue(const QString &message, bool unseen);
    bool refuseWhileQueued();
    void detachBatch();
    void reportDetached();
    bool settleDetached(quint64 opId, bool ok, bool unconfirmed);
    void onSessionGone();
    Pending takeInFlight(quint64 opId);
    void notePairResult(const Pending &pair, bool ok, const QString &message,
                        bool retryable = true, bool unseen = true);
    void addFailure(const Pending &pair, const QString &message,
                    bool retryable, bool unseen);
    void noteUnconfirmed(int pairs);
    void settleInFlightAsUnconfirmed();
    RoomInfo sourceRoomInfo() const;
    QString sourcePermalinkFor(const QString &eventId) const;
    ContextAttribution contextAttributionFor(const QVariantMap &snapshot) const;

    bool m_selectionActive = false;
    bool m_selecting = false;
    QStringList m_selectedIds;
    QString m_mode = QStringLiteral("content");
    QVariantList m_selectionSnapshots;
    QList<Pending> m_queue;
    // Op ids are per client: cleared on sign-out, client change and new batch.
    QHash<quint64, Pending> m_inFlight;
    QList<Pending> m_failedPairs;
    QVariantList m_failures;
    int m_progressDone = 0;
    int m_unconfirmed = 0;
    int m_progressTotal = 0;
    bool m_pumpBusy = false;
    QString m_batchFetchKey;
    PreparedMedia m_batchMedia;
    qint64 m_inFlightBytes = 0;
    // Spoiler media joins the room's send order only after its upload, so
    // nothing else is dispatched until it settles.
    quint64 m_barrierOp = 0;
    quint64 m_batchSerial = 0;
    // Failures the user neither caused with Stop nor was told of beforehand.
    int m_unseenFailures = 0;
    bool m_background = false;

    // Copies of finished-with batches still awaiting an answer: op -> serial,
    // 0 for text.
    QHash<quint64, quint64> m_detachedOps;
    int m_detachedFailed = 0;
    int m_detachedUnconfirmed = 0;

    quint64 m_generation = 0;
    quint64 m_pendingGeneration = 0;
    QString m_pendingMediaKey;
    quint64 m_pendingSerial = 0;
    struct Dispatched {
        QString roomId;
        quint64 serial = 0;
    };
    QHash<quint64, Dispatched> m_dispatchedSends;
    QString m_pendingTargetRoomId;
};
