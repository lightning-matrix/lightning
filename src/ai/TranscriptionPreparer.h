#pragma once

#include "ai/AiController.h"
#include "ai/AiPreparers.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class TimelineModel;

namespace lightning::ai {

class TranscriptionPreparer : public QObject, public SourcePreparer
{
    Q_OBJECT

public:
    explicit TranscriptionPreparer(PreparerContext context,
                                   QObject *parent = nullptr);
    ~TranscriptionPreparer() override;

    bool accepts(const QString &roomId, const QString &eventId) const override;
    static QString sourceRevision(TimelineModel *model, const QString &accountId,
                                  const QString &roomId, const QString &eventId);
    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    bool acceptsCapturedSource() const override { return true; }
    void prepareForSource(const SourceScope &source, const QString &roomId,
                          const QString &eventId, const QVariantMap &params,
                          std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;
#endif

private:
    struct RowInfo
    {
        QString eventId;
        QString mediaKey;
        QString threadRootId;
        QString mimetype;
        qint64 durationMs = 0;
        qint64 size = 0;
        qint64 timestampMs = 0;
        int status = 0;
        bool audio = false;
        bool redacted = false;
        bool undecryptable = false;
        bool localEcho = false;
        bool sourceAvailable = false;
        bool spoiler = false;
        bool edited = false;

        bool usable() const;
    };

    struct Pending
    {
        QString roomId;
        QString eventId;
        QString mediaKey;
        QString revision;
        QString accountId;
        QVariantMap params;
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        SourceScope scope;
#endif
        std::function<void(std::optional<JobRequest>, ErrorCode)> done;
    };

    struct State
    {
        std::atomic_bool cancelled{false};
    };

    TimelineModel *modelFor(const Pending &pending) const;
    static bool readRow(TimelineModel *model, const QString &eventId, RowInfo *info);
    static QString revisionFor(const RowInfo &info, const QString &accountId,
                               const QString &roomId);
    QString currentAccount() const;
    void beginFetch(Pending pending);
    void onMediaBytes(const QString &mediaKey, bool ok, const QByteArray &bytes,
                      const QString &category);
    void beginDecode(const Pending &pending, const QByteArray &bytes);
    void finishDecode(const Pending &pending, const QByteArray &pcm,
                      const QByteArray &contentHash, ErrorCode error);

    PreparerContext m_context;
    QHash<QString, QList<Pending>> m_pending;
    std::shared_ptr<State> m_state;
};

std::unique_ptr<SourcePreparer> createTranscriptionPreparer(const PreparerContext &context);

} // namespace lightning::ai
