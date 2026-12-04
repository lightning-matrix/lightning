#pragma once

#include "ai/AiTypes.h"
#include "summaries/SummarySource.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantMap>

#include <functional>
#include <optional>

namespace summaries {

// The explicit pane/thread the caller asked to summarise. It is resolved once
// per request; no later focus change can retarget it.
struct SummaryQuery {
    ScopeKind kind = ScopeKind::Selection;
    QString roomId;
    QString threadRootId;
    QString eventId;
    QStringList eventIds;
};

struct SummarySource {
    SourceSet set;
    QString paneId;
    QString accountId;
    quint64 sessionGeneration = 0;
    QHash<QString, QString> permalinks;
};

// Thin seam over app.ai so tests need no runtime process. availability and
// modelLabel are passive reads and must not construct the AI controller;
// enabled gates an explicit request and may.
struct SummaryEngine {
    std::function<QString()> availability;
    std::function<QString()> modelLabel;
    std::function<bool()> enabled;
    std::function<quint64(const lightning::ai::JobRequest &)> submit;
    std::function<void(quint64)> cancel;
    std::function<void()> openModelSettings;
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
    void setSourceProvider(
        std::function<std::optional<SummarySource>(const SummaryQuery &)> provider);

    bool available() const;
    QString modelLabel() const;
    QString state() const;
    QVariantMap result() const;
    int revision() const { return m_revision; }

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
    void refreshAvailability();
    void resetForAccountChange();
    void invalidateSource(const QString &roomId, const QString &eventId,
                          bool redacted);
    void clearForRoom(const QString &roomId);

signals:
    void stateChanged();

private:
    struct Citation {
        int number = 0;
        QString eventId;
        QString permalink;
    };

    void summarize(const SummaryQuery &query);
    void fail(const QString &error);
    void transition(const QString &state, const QVariantMap &result);
    bool inSource(const QString &eventId) const;
    static QByteArray combinedHash(const SourceSet &set);

    SummaryEngine m_engine;
    std::function<std::optional<SummarySource>(const SummaryQuery &)> m_provider;
    QString m_state = QStringLiteral("idle");
    QVariantMap m_result;
    int m_revision = 0;
    quint64 m_jobId = 0;
    SummaryQuery m_request;
    SummarySource m_source;
    QSet<QString> m_redactedIds;
    QList<Citation> m_citations;
    bool m_hasRequest = false;
    bool m_haveCachedAvailability = false;
    bool m_cachedAvailable = false;
    QString m_cachedModelLabel;
};

} // namespace summaries
