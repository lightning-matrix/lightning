#pragma once

#include "ai/AiController.h"
#include "ai/AiModelManager.h"
#include "ai/AiPreparers.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>

class TimelineModel;

namespace lightning::ai {

class TranslationPreparer final : public SourcePreparer
{
public:
    explicit TranslationPreparer(PreparerContext context);

    bool accepts(const QString &roomId, const QString &eventId) const override;
    bool acceptsCapturedSource() const override { return true; }
    bool acceptsSource(const SourceScope &source,
                       const QString &eventId) const override;
    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;
    void prepareForSource(
        const SourceScope &source, const QString &roomId, const QString &eventId,
        const QVariantMap &params,
        std::function<void(std::optional<JobRequest>, ErrorCode)> done) override;
    bool sourceCurrent(const JobSource &source) const override;

private:
    struct RowInfo
    {
        QString eventId;
        QString threadRootId;
        int type = 0;
        int status = 0;
        qint64 timestampMs = 0;
        bool redacted = false;
        bool undecryptable = false;
        bool localEcho = false;
        bool edited = false;

        bool usable() const;
    };

    using Done = std::function<void(std::optional<JobRequest>, ErrorCode)>;

    static bool readRow(TimelineModel *model, const QString &eventId,
                        RowInfo *info);
    static bool carriesTranslatableText(const RowInfo &info);
    static QString revisionFor(const RowInfo &info, const QString &accountId,
                               const QString &roomId, const SourceScope &scope);
    static QString normalizedText(const QString &text);
    static QByteArray contentHashFor(const QString &text,
                                     const QString &revision);

    TimelineModel *modelFor(const SourceScope &scope, const QString &roomId,
                            const QString &eventId) const;
    QString currentAccount() const;
    QList<ModelInfo> installedModels() const;
    QString defaultTarget() const;
    QString firstInstalledSource(const QList<ModelInfo> &installed,
                                 const QString &target) const;
    QString chooseSource(const QString &accountId, const QString &roomId,
                         const QString &requested, const QString &target,
                         const QList<ModelInfo> &installed) const;
    void prepareInternal(const SourceScope &scope, const QString &roomId,
                         const QString &eventId, const QVariantMap &params,
                         Done done);

    PreparerContext m_context;
    QHash<QString, QString> m_roomSource;
    mutable QHash<QString, SourceScope> m_scopes;
};

std::unique_ptr<SourcePreparer> createTranslationPreparer(const PreparerContext &context);

} // namespace lightning::ai
