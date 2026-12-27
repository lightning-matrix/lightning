#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;
class RoomInfoController;

class InviteWithdrawController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY rowsChanged)
    Q_PROPERTY(bool hasRows READ hasRows NOTIFY rowsChanged)
    Q_PROPERTY(int revision READ revision NOTIFY rowsChanged)
    Q_PROPERTY(int selectionRevision READ selectionRevision NOTIFY selectionChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)
    Q_PROPERTY(bool running READ running NOTIFY runChanged)
    Q_PROPERTY(bool stopping READ stopping NOTIFY runChanged)
    Q_PROPERTY(int done READ done NOTIFY runChanged)
    Q_PROPERTY(int total READ total NOTIFY runChanged)
    Q_PROPERTY(QString outcome READ outcome NOTIFY runChanged)
    Q_PROPERTY(int withdrawnCount READ withdrawnCount NOTIFY runChanged)
    Q_PROPERTY(int skippedCount READ skippedCount NOTIFY runChanged)
    Q_PROPERTY(int uncertainCount READ uncertainCount NOTIFY runChanged)
    Q_PROPERTY(int untriedCount READ untriedCount NOTIFY runChanged)
    Q_PROPERTY(int failedCount READ failedCount NOTIFY runChanged)
    Q_PROPERTY(int retryCount READ retryCount NOTIFY runChanged)

public:
    explicit InviteWithdrawController(RoomInfoController *roomInfo,
                                      QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void resetForAccountChange();

    bool available() const { return !m_withdrawable.isEmpty(); }
    bool hasRows() const { return !m_rows.isEmpty(); }
    int revision() const { return m_revision; }
    int selectionRevision() const { return m_selectionRevision; }
    int selectedCount() const { return int(m_selected.size()); }
    bool running() const { return m_op != 0; }
    bool stopping() const { return m_stopping; }
    int done() const { return m_done; }
    int total() const { return m_total; }
    QString outcome() const { return m_outcome; }
    int withdrawnCount() const { return m_withdrawn; }
    int skippedCount() const { return m_skipped; }
    int uncertainCount() const { return int(m_uncertain.size()); }
    int untriedCount() const { return int(m_untried.size()); }
    int failedCount() const { return int(m_failed.size()); }
    int retryCount() const { return int(m_retryable.size()); }

    Q_INVOKABLE QVariantList rows(const QString &needle) const;
    Q_INVOKABLE bool isSelected(const QString &userId) const
    { return m_selected.contains(userId); }
    Q_INVOKABLE void toggle(const QString &userId);
    Q_INVOKABLE bool allSelected(const QString &needle) const;
    Q_INVOKABLE void selectAll(const QString &needle, bool selected);
    // The withdrawable invites sent at least `days` ago; an invite without a
    // date is never one of them.
    Q_INVOKABLE int olderCount(const QString &needle, int days) const
    { return int(olderThan(needle, days).size()); }
    // Selects exactly those.
    Q_INVOKABLE void selectOlder(const QString &needle, int days);
    Q_INVOKABLE void withdrawSelected();
    Q_INVOKABLE void retryFailed();
    Q_INVOKABLE void stop();

Q_SIGNALS:
    void rowsChanged();
    void selectionChanged();
    void runChanged();

private:
    void reset();
    void onRowsReplaced();
    QStringList olderThan(const QString &needle, int days) const;
    void start(const QStringList &userIds);
    void onProgress(quint64 opId, const QString &roomId, int done, int total);
    void onFinished(quint64 opId, const QString &roomId,
                    const QVariantMap &result);

    MatrixClient *m_client = nullptr;
    RoomInfoController *m_roomInfo;
    QVariantList m_rows;
    QHash<QString, QString> m_withdrawable;
    QHash<QString, QString> m_selected;
    QHash<QString, QString> m_targets;
    // Hide the processed invite event until the roster observes its removal or replacement.
    QHash<QString, QString> m_gone;
    QStringList m_uncertain;
    QStringList m_untried;
    QStringList m_failed;
    QStringList m_retryable;
    QString m_outcome;
    quint64 m_clientGeneration = 0;
    quint64 m_op = 0;
    int m_done = 0;
    int m_total = 0;
    int m_withdrawn = 0;
    int m_skipped = 0;
    int m_revision = 0;
    int m_selectionRevision = 0;
    bool m_stopping = false;
};
