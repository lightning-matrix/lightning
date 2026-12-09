#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

class MatrixClient;

// Local decision register and curated knowledge pages for the signed-in
// account. Records hold ids, annotations and revision history; a source
// message's own text is never copied into the file. Nothing is sent to a room
// without an explicit publish action, and a shared declaration only labels a
// page for a later design.
class RoomKnowledgeController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(bool loaded READ loaded NOTIFY changed)
    Q_PROPERTY(QString filePath READ filePath NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)

public:
    static constexpr int kMaxDecisions = 200;
    static constexpr int kMaxPages = 100;
    static constexpr int kMaxEntriesPerPage = 50;
    static constexpr int kMaxRevisions = 20;

    explicit RoomKnowledgeController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void openFor(const QString &path);
    void close();
    QString filePath() const { return m_path; }
    int revision() const { return m_revision; }
    bool loaded() const { return m_loaded; }
    QString error() const { return m_error; }

    Q_INVOKABLE QVariantList decisionsFor(const QString &roomId) const;
    Q_INVOKABLE QVariantMap decision(const QString &id) const;
    Q_INVOKABLE QVariantList decisionRevisions(const QString &id) const;
    Q_INVOKABLE QString captureDecision(const QString &roomId,
                                        const QString &sourceEventId,
                                        const QString &title,
                                        const QString &owner,
                                        qint64 decidedAtMs,
                                        const QString &supersedesEventId = {});
    Q_INVOKABLE bool reviseDecision(const QString &id, const QString &title,
                                    const QString &owner, qint64 decidedAtMs,
                                    const QString &supersedesEventId = {});
    Q_INVOKABLE bool removeDecision(const QString &id);
    Q_INVOKABLE bool publishDecision(const QString &id);
    Q_INVOKABLE QString decisionMessageText(const QString &id) const;

    Q_INVOKABLE QVariantList pagesFor(const QString &roomId) const;
    Q_INVOKABLE QVariantMap page(const QString &id) const;
    Q_INVOKABLE QVariantList pageRevisions(const QString &id) const;
    Q_INVOKABLE QString createPage(const QString &roomId, const QString &title,
                                   const QString &visibility =
                                       QStringLiteral("local"));
    Q_INVOKABLE bool removePage(const QString &id);
    Q_INVOKABLE bool setPageVisibility(const QString &id,
                                       const QString &visibility);
    Q_INVOKABLE bool addPageEntry(const QString &pageId,
                                  const QString &sourceEventId,
                                  const QString &note);
    Q_INVOKABLE QVariantList pageEntryRevisions(const QString &pageId,
                                                const QString &entryId) const;
    Q_INVOKABLE bool revisePageEntry(const QString &pageId,
                                     const QString &entryId,
                                     const QString &note);
    Q_INVOKABLE bool removePageEntry(const QString &pageId,
                                     const QString &entryId);
    Q_INVOKABLE QString pageText(const QString &id) const;

    // What the loaded timeline says about a referenced event right now.
    Q_INVOKABLE QVariantMap sourceState(const QString &roomId,
                                        const QString &eventId) const;

Q_SIGNALS:
    void changed();
    void actionFailed(const QString &message);

private:
    struct Revision {
        qint64 atMs = 0;
        QString title;
        QString owner;
        qint64 decidedAtMs = 0;
        QString supersedesEventId;
        QString visibility;
        QString note;
    };
    struct Decision {
        QString id;
        QString roomId;
        QString sourceEventId;
        QString title;
        QString owner;
        qint64 decidedAtMs = 0;
        QString supersedesEventId;
        bool published = false;
        qint64 publishedAtMs = 0;
        qint64 createdAtMs = 0;
        qint64 updatedAtMs = 0;
        QVector<Revision> revisions;
    };
    struct PageEntry {
        QString id;
        QString sourceEventId;
        QString note;
        qint64 createdAtMs = 0;
        QVector<Revision> revisions;
    };
    struct Page {
        QString id;
        QString roomId;
        QString title;
        QString visibility;
        qint64 createdAtMs = 0;
        qint64 updatedAtMs = 0;
        QVector<Revision> revisions;
        QVector<PageEntry> entries;
    };

    static bool validRoomId(const QString &roomId);
    static bool validEventId(const QString &eventId);
    static QString permalink(const QString &roomId, const QString &eventId);
    static QString newId(const QString &prefix);
    static QString isoDate(qint64 ms);
    static QString cleanText(const QString &text, int limit);
    static QString visibilityName(const QString &visibility);

    Decision *findDecision(const QString &id);
    const Decision *findDecision(const QString &id) const;
    Page *findPage(const QString &id);
    const Page *findPage(const QString &id) const;
    PageEntry *findEntry(Page &page, const QString &entryId);
    void appendRevision(Decision &decision);
    void appendRevision(Page &page);
    void appendRevision(PageEntry &entry);
    QString decisionText(const Decision &decision) const;
    void load();
    void write();
    void bump();
    void fail(const QString &message);
    QVariantMap decisionMap(const Decision &decision) const;
    QVariantMap pageMap(const Page &page) const;

    MatrixClient *m_client = nullptr;
    QString m_path;
    QString m_error;
    bool m_loaded = false;
    int m_revision = 0;
    QVector<Decision> m_decisions;
    QVector<Page> m_pages;
};
