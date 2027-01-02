#pragma once

#include "ai/AiTypes.h"
#include "summaries/SummarySource.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantMap>

#include <functional>

class MatrixClient;
class PaginationController;
class RoomListModel;
class ThreadController;
class TimelineModel;

namespace summaries {

struct SummaryEngine {
    std::function<QString()> availability;
    std::function<QString()> modelLabel;
    // Gates an explicit request. availability stays a passive read.
    std::function<bool()> enabled;
    std::function<quint64(const lightning::ai::JobRequest &)> submit;
    std::function<void(quint64)> cancel;
    std::function<void()> openModelSettings;
    // English name of the interface language.
    std::function<QString()> language;
};

class SummaryController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(QString modelLabel READ modelLabel NOTIFY stateChanged)
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap result READ result NOTIFY stateChanged)
    Q_PROPERTY(int revision READ revision NOTIFY stateChanged)

public:
    explicit SummaryController(QObject *parent = nullptr);

    void setEngine(SummaryEngine engine);
    void setClient(MatrixClient *client);
    void setTimelineModel(TimelineModel *model);
    void setThreadController(ThreadController *thread);
    void setPaginationController(PaginationController *pagination);
    void setRoomListModel(RoomListModel *rooms);
    void setCurrentUserId(std::function<QString()> currentUserId);

    bool available() const;
    QString modelLabel() const;
    QString state() const;
    QVariantMap result() const;
    int revision() const;

    Q_INVOKABLE void summarizeSelection(const QString &roomId,
                                        const QStringList &eventIds,
                                        const QString &threadRootId = {});
    Q_INVOKABLE void summarizeFrom(const QString &roomId, const QString &eventId,
                                   const QString &threadRootId = {});
    Q_INVOKABLE void summarizeUnread(const QString &roomId);
    Q_INVOKABLE void summarizeThread(const QString &roomId,
                                     const QString &rootEventId);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void regenerate();
    Q_INVOKABLE void dismiss();
    Q_INVOKABLE QVariantMap citationTarget(int claimIndex,
                                           int citationIndex) const;
    Q_INVOKABLE QString copyText() const;
    Q_INVOKABLE void openModelSettings();

    void onJobResult(const lightning::ai::JobResult &result);
    void resetForAccountChange();
    void onLocked();
    void onRoomLeft(const QString &roomId);

signals:
    void stateChanged();

private:
    struct Request {
        ScopeKind kind = ScopeKind::Selection;
        QString roomId;
        QString threadRootId;
        QStringList eventIds;
        QString eventId;
        QString rootEventId;
    };

    struct StoredCitation {
        int number = 0;
        QString eventId;
    };

    struct StoredClaim {
        QString text;
        QList<StoredCitation> citations;
    };

    bool resolveModel(const Request &request, TimelineModel **model) const;
    SourceSet extract(const Request &request, TimelineModel *model) const;
    void begin(const Request &request);
    void cancelJob();
    void setIdle();
    void fail(const QString &text);
    void invalidate(const QString &notice);
    void publish();
    void applyInvalidation(bool redacted, const QString &eventId);
    bool inSource(const QString &eventId) const;
    void drainEarlyResults();
    void watchSources();
    void checkSource();

    SummaryEngine m_engine;
    MatrixClient *m_client = nullptr;
    TimelineModel *m_timeline = nullptr;
    ThreadController *m_thread = nullptr;
    PaginationController *m_pagination = nullptr;
    RoomListModel *m_rooms = nullptr;
    std::function<QString()> m_currentUserId;
    QList<QMetaObject::Connection> m_clientConnections;
    QList<QMetaObject::Connection> m_sourceConnections;

    Request m_request;
    SourceSet m_source;
    QHash<QString, QString> m_refToEventId;
    QHash<QString, QString> m_permalinks;
    QSet<QString> m_sourceEventIds;
    QSet<QString> m_resultSourceEventIds;
    QSet<QString> m_redactedEventIds;
    QList<StoredClaim> m_claims;
    QList<lightning::ai::JobResult> m_earlyResults;

    QVariantMap m_result;
    QString m_state = QStringLiteral("idle");
    QString m_notice;
    QString m_error;
    QString m_modelLabel;
    QString m_coverageText;
    QString m_resultRoomId;
    QString m_resultThreadRootId;
    ScopeKind m_resultScopeKind = ScopeKind::Selection;
    int m_hiddenUncited = 0;
    int m_revision = 0;
    bool m_stale = false;
    bool m_submitting = false;
    quint64 m_jobId = 0;
    quint64 m_generation = 0;
    quint64 m_submitGeneration = 0;
    QString m_submitAccountId;
};

} // namespace summaries
