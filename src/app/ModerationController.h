#pragma once

#include "app/ReportEvidence.h"

#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <functional>

class MatrixClient;

class ModerationController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool supported READ supported NOTIFY stateChanged)
    Q_PROPERTY(bool reportSupported READ reportSupported NOTIFY stateChanged)
    Q_PROPERTY(bool roomReportSupported READ roomReportSupported NOTIFY stateChanged)
    Q_PROPERTY(bool userReportSupported READ userReportSupported NOTIFY stateChanged)
    Q_PROPERTY(QStringList ignoredUsers READ ignoredUsers NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(int revision READ revision NOTIFY stateChanged)
    Q_PROPERTY(bool reportPromptActive READ reportPromptActive NOTIFY reportPromptChanged)
    Q_PROPERTY(QVariantMap reportDraft READ reportDraft NOTIFY reportDraftChanged)

public:
    using ReportEvidenceSource = std::function<QList<ReportEvidenceItem>(
        const QString &roomId, const QString &eventId)>;

    explicit ModerationController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setEvidenceSource(ReportEvidenceSource source);
    void setRoomEncryptedLookup(std::function<bool(const QString &roomId)> lookup);

    bool supported() const;
    bool reportSupported() const;
    bool roomReportSupported() const;
    bool userReportSupported() const;
    QStringList ignoredUsers() const;
    bool busy() const { return m_ignoreOp != 0 || m_reportOp != 0; }
    int revision() const { return m_revision; }
    bool reportPromptActive() const;
    QVariantMap reportDraft() const;

    Q_INVOKABLE bool isIgnored(const QString &userId) const
    { return m_ignored.contains(userId); }
    Q_INVOKABLE void ignoreUser(const QString &userId);
    Q_INVOKABLE void unignoreUser(const QString &userId);
    Q_INVOKABLE void refreshIgnoredUsers();

    Q_INVOKABLE void beginReport(const QString &roomId, const QString &eventId);
    Q_INVOKABLE void beginMessageReport(const QString &roomId,
                                        const QString &eventId);
    Q_INVOKABLE void beginRoomReport(const QString &roomId,
                                     const QString &eventId = QString());
    Q_INVOKABLE void beginUserReport(const QString &userId,
                                     const QString &roomId = QString(),
                                     const QString &eventId = QString());
    Q_INVOKABLE void setCategory(const QString &category);
    Q_INVOKABLE void setEvidence(const QStringList &extraEventIds);
    Q_INVOKABLE void setIncludeText(bool on);
    Q_INVOKABLE void setNote(const QString &note);
    Q_INVOKABLE void submitReportDraft();
    Q_INVOKABLE void submitReport(const QString &reason);
    Q_INVOKABLE void reportMessageInstead();
    Q_INVOKABLE void clearForLock();
    Q_INVOKABLE void cancelReport();

    /// Forget everything account-scoped without a sign-out. Needed by the
    /// add-account path, which never signs the previous account out: the
    /// ignore list gates notifications and call ringing.
    void resetForAccountChange() { onLoggedOut(); }

Q_SIGNALS:
    void stateChanged();
    void reportPromptChanged();
    void reportDraftChanged();
    void ignoreActionFinished(const QString &userId, bool ignored, bool ok,
                              const QString &message);
    void reportFinished(bool ok, const QString &message);

private Q_SLOTS:
    void onIgnoreFinished(quint64 opId, const QString &userId, bool ignored,
                          bool ok, const QString &category);
    void onIgnoredUsersReceived(quint64 opId, bool ok,
                                const QStringList &users);
    void onIgnoredUsersChanged(const QStringList &users);
    void onReportFinished(quint64 opId, const QString &roomId,
                          const QString &eventId, bool ok,
                          const QString &category);
    void onReportRoomFinished(quint64 opId, const QString &roomId, bool ok,
                              const QString &category);
    void onReportUserFinished(quint64 opId, const QString &userId, bool ok,
                              const QString &category);
    void onInitialSyncDoneChanged();
    void onLoggedOut();
    void onEventRedacted(const QString &roomId, const QString &eventId);

private:
    struct Draft {
        QString kind;
        QString roomId;
        QString eventId;
        QString userId;
        QString ignoreUserId;
        QString category;
        QString note;
        QString state;
        QString error;
        QString failCategory;
        QString fallbackRoomId;
        QString fallbackEventId;
        bool includeText = false;
        bool encrypted = false;
        QString submittedReason;
        QList<ReportEvidenceItem> evidence;
        QStringList selectedIds;
    };

    void applyIgnoredList(const QStringList &users);
    static QString describeCategory(const QString &category);
    static QString describeUnsupported(const QString &kind);
    QString recipientServer() const;
    QString reportedEventId() const;
    QVariantMap draftMap() const;
    void beginDraft(Draft draft);
    void refreshDraft();
    void clearDraft();
    void submitDraft();
    void finishDraft(bool ok, const QString &category);
    void markDraftEdited();
    bool revalidateEvidence();
    void applyRedactions();
    QString composeCurrentReason(QString *problem = nullptr) const;
    QString currentReason() const;
    QList<ReportEvidenceItem> selectedEvidence() const;

    MatrixClient *m_client = nullptr;
    ReportEvidenceSource m_evidenceSource;
    std::function<bool(const QString &roomId)> m_roomEncryptedLookup;
    QSet<QString> m_ignored;
    // Redactions are session state: a new draft must not resurrect old text.
    QSet<QString> m_redactedEvents;
    QStringList m_ignoredOrdered;
    int m_revision = 0;
    quint64 m_ignoreOp = 0;
    quint64 m_listOp = 0;
    quint64 m_reportOp = 0;
    bool m_initialListLoaded = false;

    Draft m_draft;
};
