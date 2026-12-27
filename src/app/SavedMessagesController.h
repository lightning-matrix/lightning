#pragma once

#include "profile/PersonalNameLookup.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVector>

class MatrixClient;

// Account-scoped saved message references. The account-data event contains
// ONLY room/event/root ids and saved time. Resolved bodies are memory-only and
// discarded on account switch, redaction and reload.
class SavedMessagesController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList entries READ entries NOTIFY changed)
    Q_PROPERTY(QVariantList rooms READ rooms NOTIFY changed)
    Q_PROPERTY(QVariantList links READ links NOTIFY changed)
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(QString capacityNotice READ capacityNotice NOTIFY changed)
    Q_PROPERTY(bool loaded READ loaded NOTIFY changed)
    Q_PROPERTY(bool supported READ supported NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool undoAvailable READ undoAvailable NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY changed)
    Q_PROPERTY(QString roomFilter READ roomFilter WRITE setRoomFilter NOTIFY changed)
    Q_PROPERTY(QString typeFilter READ typeFilter WRITE setTypeFilter NOTIFY changed)
    Q_PROPERTY(QStringList collectionNames READ collectionNames NOTIFY changed)
    Q_PROPERTY(QString collectionFilter READ collectionFilter
                   WRITE setCollectionFilter NOTIFY changed)
    Q_PROPERTY(QString metaError READ metaError NOTIFY changed)
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(int unsearchedCount READ unsearchedCount NOTIFY changed)
    Q_PROPERTY(bool searchLoading READ searchLoading NOTIFY changed)
    Q_PROPERTY(bool searchPaused READ searchPaused WRITE setSearchPaused NOTIFY changed)
public:
    static const QString &eventType();
    explicit SavedMessagesController(QObject *parent = nullptr);
    void setClient(MatrixClient *client);
    // Search only: entries keep the public names.
    void setPersonalNames(PersonalNameLookup lookup);
    void personalNamesChanged();
    QVariantList entries() const;
    QVariantList rooms() const;
    QVariantList links() const;
    int count() const { return m_refs.size(); }
    QString capacityNotice() const;
    bool loaded() const { return m_loaded; }
    bool supported() const;
    bool busy() const { return m_busy; }
    bool undoAvailable() const { return m_undoValid && !m_busy; }
    QString error() const { return m_error; }
    QString query() const { return m_query; }
    void setQuery(const QString &value);
    QString roomFilter() const { return m_roomFilter; }
    void setRoomFilter(const QString &value);
    QString typeFilter() const { return m_typeFilter; }
    void setTypeFilter(const QString &value);
    void openMetaStore(const QString &path);
    void closeMetaStore();
    QString metaStorePath() const { return m_metaPath; }
    QStringList collectionNames() const;
    QString collectionFilter() const { return m_collectionFilter; }
    void setCollectionFilter(const QString &value);
    QString metaError() const { return m_metaError; }
    Q_INVOKABLE QStringList collectionsFor(const QString &roomId,
                                           const QString &eventId) const;
    Q_INVOKABLE QString noteFor(const QString &roomId,
                                const QString &eventId) const;
    Q_INVOKABLE bool setCollectionsFor(const QString &roomId,
                                       const QString &eventId,
                                       const QStringList &values);
    Q_INVOKABLE bool setNoteFor(const QString &roomId, const QString &eventId,
                                const QString &note);
    int revision() const { return m_revision; }
    int unsearchedCount() const;
    bool searchLoading() const;
    bool searchPaused() const { return m_searchPaused; }
    void setSearchPaused(bool paused);

    Q_INVOKABLE bool isSaved(const QString &roomId, const QString &eventId) const;
    Q_INVOKABLE void save(const QString &roomId, const QString &eventId,
                          const QString &threadRootId);
    Q_INVOKABLE void remove(const QString &roomId, const QString &eventId);
    Q_INVOKABLE void undoRemove();
    Q_INVOKABLE void refresh();
    // Fetches previews for the rows the view shows plus a prefetch margin; a
    // text or type filter widens it to every reference in the room filter.
    Q_INVOKABLE void resolveVisible(int first = 0, int last = 0);
    Q_INVOKABLE void pauseResolving();
    // Re-reads every preview, keeping the shown text until each answer lands.
    Q_INVOKABLE void refreshPreviews();
    Q_INVOKABLE void retryPreview(const QString &roomId, const QString &eventId);
    Q_INVOKABLE void clearFilters();
    Q_INVOKABLE void open(const QString &roomId, const QString &eventId);
    Q_INVOKABLE void openRoot(const QString &roomId, const QString &eventId);
    Q_INVOKABLE void openRoom(const QString &roomId);
    // Read state is local to this device: the account file holds ids and
    // a time, never a URL or any message text.
    void setReadStatePath(const QString &path);
    QString readStatePath() const { return m_readStatePath; }
    Q_INVOKABLE bool linkRead(const QString &roomId, const QString &eventId) const;
    Q_INVOKABLE void setLinkRead(const QString &roomId, const QString &eventId,
                                 bool read);
    Q_INVOKABLE bool openLink(const QString &roomId, const QString &eventId);

Q_SIGNALS:
    void changed();
    void actionFailed(const QString &message);
    void saveSucceeded();
    void openRequested(const QString &roomId, const QString &eventId,
                       const QString &threadRootId);

private:
    struct Ref {
        QString roomId;
        QString eventId;
        QString rootId;
        qint64 savedAtMs = 0;
        QString sender;
        QString preview;
        QString kind;
        QString linkUrl;
        bool resolved = false;
        bool available = false;
        bool failed = false;
        quint64 op = 0;
        qint64 deadlineMs = 0;
        QString timelineBody;
    };
    static bool validRef(const Ref &ref);
    static QString key(const QString &roomId, const QString &eventId);
    int indexOf(const QString &roomId, const QString &eventId) const;
    void reset();
    void emitChanged();
    void write();
    void sendWrite(const QVector<Ref> &remote);
    QVariantMap referenceContent() const;
    bool parseRefs(const QVariantMap &content, bool present, QVector<Ref> &refs) const;
    void failWrite(const QString &message);
    void pumpResolve();
    bool searching() const;
    QString roomNameOf(const Ref &ref) const;
    bool shown(const Ref &ref, const QString &roomName) const;
    void armResolveTimer();
    void expireResolves();
    void invalidatePreview(const QString &roomId, const QString &eventId);
    struct LocalMeta {
        QStringList collections;
        QString note;
        qint64 updatedMs = 0;
    };
    void loadMeta();
    bool writeMeta();
    QString metaKey(const QString &roomId, const QString &eventId) const;
    QStringList sanitizedCollections(const QStringList &values) const;
    bool setMeta(const QString &roomId, const QString &eventId,
                 const LocalMeta &meta);
    void loadReadState();
    void saveReadState();
    void forgetReadState(const QString &roomId, const QString &eventId);
    qint64 nowMs() const;
    void receive(const QVariantMap &content, bool present);
    void receiveSource(const QString &roomId, const QString &eventId,
                       bool ok, const QString &json, const QVariantMap &meta);

    MatrixClient *m_client = nullptr;
    PersonalNameLookup m_personalNames;
    QString m_userId;
    QVector<Ref> m_refs;
    QVector<Ref> m_beforeWrite;
    QVector<Ref> m_desiredBeforeMerge;
    bool m_staleRetried = false;
    QList<QPair<QString, qint64>> m_removed;
    Ref m_undo;
    bool m_undoValid = false;
    bool m_loaded = false;
    bool m_busy = false;
    bool m_saving = false;
    bool m_fetchingForWrite = false;
    int m_pendingReads = 0;
    bool m_reloadOwed = false;
    QString m_error;
    QString m_query;
    QString m_roomFilter;
    QString m_typeFilter;
    QString m_collectionFilter;
    QHash<QString, LocalMeta> m_meta;
    QString m_metaPath;
    QString m_metaUser;
    QString m_metaError;
    bool m_metaLoaded = false;
    int m_revision = 0;
    QSet<QString> m_resolving;
    QSet<QString> m_attempted;
    QSet<QString> m_redacted;
    QTimer m_resolveTimeout;
    QElapsedTimer m_clock;
    QString m_readStatePath;
    QSet<QString> m_read;
    bool m_readStateLoaded = false;
    qint64 m_nowForTest = -1;
    bool m_active = false;
    bool m_searchPaused = false;
    int m_visibleFirst = 0;
    int m_visibleLast = 0;

private Q_SLOTS:
    void setNowForTest(qint64 ms);
};
