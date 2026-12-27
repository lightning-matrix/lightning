#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;
class SettingsManager;

// Composer drafts, scoped to (account, room[, thread root]).
//
// Drafts in unencrypted rooms persist (account-scoped QSettings, bounded LRU).
// Drafts in encrypted rooms are memory-only, because encrypted-room plaintext
// is never persisted; a room whose encryption state is unknown counts as
// encrypted. Drafts hold text, mentions, the reply target and its thread root,
// and are never logged.
//
// The most recent replacements of a draft are kept as bounded versions in the
// same account scope, so an accidental overwrite can be undone. History of an
// encrypted-room draft is memory-only for the same reason as the draft.
class DraftStore : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList shelf READ shelf NOTIFY changed)

public:
    explicit DraftStore(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings) { m_settings = settings; }
    void setClient(MatrixClient *client);

    void save(const QString &draftKey, const QString &realRoomId,
              const QVariantMap &draft);
    // Persists a held send only for the still-active account and only when the
    // room is known unencrypted; memory-only drafts are lost with the session.
    // `later` is what was typed there since, or empty to use the stored draft;
    // both texts are kept.
    void saveOnLogout(const QString &draftKey, const QString &realRoomId,
                      const QVariantMap &draft, const QString &accountId,
                      bool persistable, const QVariantMap &later = {});
    // One draft with the text of `first` above that of `later`. The reply
    // target is `later`'s when it has one, unless `first` replies in a thread
    // that `later` is not in.
    static QVariantMap merged(const QVariantMap &first, const QVariantMap &later);
    // Remembers, in memory only, the draft behind a text about to be handed to
    // the client, so that a send the client could not queue comes back as it
    // was written. The answer is the id for its TextSendScope.
    quint64 noteSent(const QString &draftKey, const QString &realRoomId,
                     const QVariantMap &draft);
    // A refused text of an encrypted room is not back in its editor yet; it
    // exists in memory only, so ending the session now loses it.
    bool hasUnsavedReturn() const;
    QVariantMap load(const QString &draftKey);
    void clear(const QString &draftKey);

    // Replaced bodies of this draft, newest first. Each has text, reply target
    // and updatedAt.
    Q_INVOKABLE QVariantList versions(const QString &draftKey);
    Q_INVOKABLE bool restoreVersion(const QString &draftKey, int versionIndex);
    // Restores the selected revision and keeps the live composer text as a
    // version in the same atomic step, so insertion cannot move the target.
    bool restoreVersionPreserving(const QString &draftKey,
                                  const QString &realRoomId,
                                  const QVariantMap &liveDraft,
                                  int versionIndex);
    Q_INVOKABLE void clearVersions(const QString &draftKey);
    // Room and thread drafts with a saved body, most recently edited first.
    QVariantList shelf();

    void clearMemoryDrafts();
    // Drops persisted drafts whose room is now known encrypted or unknown.
    void reconcileEncryption();

    // The same persistence rule save() applies, for callers that must tell
    // the user a draft is temporary.
    bool draftPersistsForRoom(const QString &realRoomId) const
    { return persistAllowed(realRoomId); }

    static bool draftIsEmpty(const QVariantMap &draft);

    static constexpr int kMaxVersions = 5;

Q_SIGNALS:
    void changed();
    // A failed send returns to `draftKey`: an editor on it saves what it holds
    // on the first signal and reloads on the second.
    void aboutToReturnSend(const QString &draftKey);
    void sendReturned(const QString &draftKey);

private:
    void sendFailed(quint64 sendId);
    void returnFailed();
    void saveFailed();
    void saveInternal(const QString &draftKey, const QString &realRoomId,
                      const QVariantMap &draft);
    bool persistAllowed(const QString &realRoomId) const;
    bool roomKnownEncrypted(const QString &realRoomId) const;
    QVariantList loadHistory(const QString &draftKey);
    QVariantList loadHistoryRaw(const QString &draftKey) const;
    QVariantMap loadRaw(const QString &draftKey) const;
    QString keyForHash(const QString &hash) const;
    static QString roomIdForKey(const QString &draftKey,
                                const QVariantMap &stored);
    static QString threadRootForKey(const QString &draftKey);
    void purgeKey(const QString &draftKey);
    void saveHistory(const QString &draftKey, const QString &realRoomId,
                     const QVariantList &history);
    static QVariantMap contentOf(const QVariantMap &draft);
    static QVariantMap versionOf(const QVariantMap &content, qint64 updatedAt);
    static QString historyKey(const QString &draftKey);

    SettingsManager *m_settings = nullptr;
    MatrixClient *m_client = nullptr;
    QHash<QString, QVariantMap> m_memory;
    QHash<QString, QVariantList> m_history;
    QSet<QString> m_knownThreadKeys;
    struct Sent {
        quint64 id = 0;
        QString draftKey;
        QString roomId;
        QVariantMap draft;
        QString accountId;
        bool persistable = false;
    };
    // Backends without a send queue never settle a text.
    static constexpr int kMaxSent = 50;
    QList<Sent> m_sent;
    QList<Sent> m_failed;
};
