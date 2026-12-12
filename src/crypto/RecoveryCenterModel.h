#pragma once

#include <QAbstractListModel>
#include <QDateTime>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

class BackupController;
class CryptoBootstrapModel;
class CryptoHealthModel;

// Read-only presentation of the recovery facts the SDK already reports. Each
// row is one dimension (trust, backup availability, backup usability, progress,
// setup, credentials); there is no aggregate "all good" row, and a secret or a
// raw SDK error never reaches a role.
class RecoveryCenterModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("RecoveryCenterModel is exposed via app.recoveryCenter")
    Q_PROPERTY(QString accountUserId READ accountUserId
                   NOTIFY accountUserIdChanged)
    Q_PROPERTY(quint64 generation READ generation NOTIFY generationChanged)
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)
    Q_PROPERTY(bool refreshing READ refreshing NOTIFY refreshingChanged)
    // Observation only. SavedKeyChecked (not implemented) and
    // FreshDeviceRestoreExercised (only from the parked acc-13 harness) are
    // separate result types; this app never publishes either.
    Q_PROPERTY(QVariantMap readiness READ readiness NOTIFY readinessChanged)
    Q_PROPERTY(QString readinessResultType READ readinessResultType
                   NOTIFY readinessChanged)

public:
    enum Role {
        IssueIdRole = Qt::UserRole + 1,
        SeverityRole,
        KnowledgeRole,
        LabelRole,
        ExplanationRole,
        ActionIdRole,
        ObservedAtRole
    };

    explicit RecoveryCenterModel(QObject *parent = nullptr);

    void setSources(CryptoHealthModel *health, CryptoBootstrapModel *bootstrap,
                    BackupController *backup);
    void setAccountUserId(const QString &userId);
    void resetForAccount(const QString &userId);
    void setCredentialsUnavailable(bool unavailable);
    void setHealthRefresh(std::function<void()> refresh);
    void setClockForTest(std::function<QDateTime()> clock);
    void setRefreshTimeoutMsForTest(int ms);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString accountUserId() const { return m_accountUserId; }
    quint64 generation() const { return m_generation; }
    int revision() const { return m_revision; }
    bool refreshing() const { return m_refreshing; }
    QVariantMap readiness() const { return m_readiness; }
    QString readinessResultType() const
    {
        return QStringLiteral("readinessObserved");
    }

    Q_INVOKABLE void refresh();
    void setSessionDevices(bool loaded, const QVariantList &devices);

Q_SIGNALS:
    void accountUserIdChanged();
    void generationChanged();
    void revisionChanged();
    void refreshingChanged();
    void readinessChanged();

private:
    enum class Severity { Info, Warning, Critical };
    enum class Knowledge { Checking, Known, Unknown, Unsupported };

    struct Row {
        QString issueId;
        Severity severity = Severity::Info;
        Knowledge knowledge = Knowledge::Known;
        QString label;
        QString explanation;
        QString actionId;
        QDateTime observedAt;
    };

    static Row row(const QString &issueId, Severity severity,
                   Knowledge knowledge, const QString &label,
                   const QString &explanation, const QString &actionId,
                   const QDateTime &observedAt);
    static QString severityName(Severity severity);
    static QString knowledgeName(Knowledge knowledge);

    void rebuild();
    void appendSetupRows(QVector<Row> &rows, const QDateTime &healthObserved,
                         const QDateTime &progressObserved) const;
    void publish(const QVector<Row> &rows);
    QVariantMap buildReadiness() const;
    static QVariantMap emptyReadiness();
    void abortRefresh();
    void onHealthChanged();
    void onProgressChanged();
    void onBackupChanged();
    void bindBackupContext();
    bool backupContextCurrent() const;
    QDateTime now() const;

    CryptoHealthModel *m_health = nullptr;
    CryptoBootstrapModel *m_bootstrap = nullptr;
    BackupController *m_backup = nullptr;
    std::function<void()> m_healthRefresh;
    std::function<QDateTime()> m_clock;

    QVector<Row> m_rows;
    QVariantMap m_readiness;
    QVariantList m_sessionDevices;
    bool m_devicesLoaded = false;
    QDateTime m_devicesObservedAt;
    bool m_uploadAccepted = false;
    qint64 m_uploadBackedUp = 0;
    qint64 m_uploadTotal = 0;
    bool m_uploadCountsObserved = false;
    QDateTime m_progressObservedAt;
    QString m_accountUserId;
    quint64 m_generation = 0;
    quint64 m_backupGeneration = 0;
    quint64 m_backupHealthGeneration = 0;
    int m_revision = 0;
    bool m_refreshing = false;
    bool m_progressOutstanding = false;
    bool m_credentialsUnavailable = false;
    QString m_pendingAccountUserId;
    quint64 m_pendingGeneration = 0;
    QDateTime m_refreshStartedAt;
    QTimer m_refreshTimer;
    int m_refreshTimeoutMs = 5000;
};
