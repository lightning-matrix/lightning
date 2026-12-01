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

class OcrPreparer : public QObject, public SourcePreparer
{
    Q_OBJECT

public:
    explicit OcrPreparer(PreparerContext context, QObject *parent = nullptr);
    ~OcrPreparer() override;

    bool accepts(const QString &roomId, const QString &eventId) const override;
    bool acceptsCapturedSource() const override { return true; }
    bool acceptsSource(const SourceScope &source, const QString &eventId) const override;
    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;
    void prepareForSource(
        const SourceScope &source, const QString &roomId, const QString &eventId,
        const QVariantMap &params,
        std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;

private:
    struct RowInfo
    {
        QString eventId;
        QString mediaKey;
        QString threadRootId;
        QString mimetype;
        qint64 size = 0;
        qint64 timestampMs = 0;
        bool image = false;
        bool file = false;
        bool statusSent = false;
        bool redacted = false;
        bool undecryptable = false;
        bool localEcho = false;
        bool sourceAvailable = false;
        bool spoiler = false;
        bool edited = false;

        bool usable() const;
        QString visibilityKey() const
        {
            return mediaKey.isEmpty() ? eventId : mediaKey;
        }
    };

    struct Pending
    {
        QString roomId;
        QString eventId;
        QString mediaKey;
        QString revision;
        QString accountId;
        int page = 0;
        QVariantMap params;
        SourceScope scope;
        std::function<void(std::optional<JobRequest>, ErrorCode)> done;
    };

    struct State
    {
        std::atomic_bool cancelled{false};
    };

    TimelineModel *modelFor(const Pending &pending) const;
    bool readRow(TimelineModel *model, const QString &eventId,
                 RowInfo *info) const;
    bool rowAllowed(const RowInfo &info) const;
    QString revisionFor(const RowInfo &info, const QString &accountId,
                        const QString &roomId) const;
    QString currentAccount() const;
    void beginFetch(Pending pending);
    void onMediaBytes(const QString &mediaKey, bool ok, const QByteArray &bytes,
                      const QString &category);
    void beginDecode(const Pending &pending, const QByteArray &bytes,
                     const QByteArray &format);
    void finishDecode(const Pending &pending, const QByteArray &gray8, int width,
                      int height, int stride, int pages,
                      const QByteArray &contentHash, ErrorCode error);

    PreparerContext m_context;
    QHash<QString, QList<Pending>> m_pending;
    std::shared_ptr<State> m_state;
};

std::unique_ptr<SourcePreparer> createOcrPreparer(const PreparerContext &context);

} // namespace lightning::ai
