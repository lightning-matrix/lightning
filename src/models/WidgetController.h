#pragma once

#include <QAbstractListModel>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <functional>

#include "matrix/PendingOps.h"

class MatrixClient;

class WidgetController : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString roomId READ roomId WRITE setRoomId NOTIFY roomIdChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY stateChanged)
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool supported READ supported NOTIFY stateChanged)
    Q_PROPERTY(bool canManage READ canManage NOTIFY stateChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY stateChanged)
    Q_PROPERTY(QString lastWriteError READ lastWriteError NOTIFY lastWriteErrorChanged)
    /// How long a widget read may stay unanswered before it stops loading.
    Q_PROPERTY(int readDeadlineMs READ readDeadlineMs WRITE setReadDeadlineMs
                   NOTIFY stateChanged)

public:
    enum Roles {
        WidgetIdRole = Qt::UserRole + 1,
        CreatorRole,
        KindRole,
        NameRole,
        RefusalRole,
        DisclosesRole,
        OpenableRole,
        StateKeyRole,
        RemovableRole,
        AdaptedRole,
        OriginalOriginRole,
    };
    Q_ENUM(Roles)

    explicit WidgetController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setPresentation(const QString &themeName, const QString &language);

    QString roomId() const { return m_roomId; }
    void setRoomId(const QString &roomId);
    QString state() const { return m_state; }
    bool supported() const;
    int readDeadlineMs() const { return m_readDeadlineMs; }
    void setReadDeadlineMs(int ms);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE void refresh();

    Q_INVOKABLE bool urlIsAcceptable(const QString &text) const;
    Q_INVOKABLE void addWidget(const QString &kind, const QString &name,
                               const QString &url);
    Q_INVOKABLE void removeWidget(int row);
    bool canManage() const { return m_canManage; }
    bool writing() const { return m_writeOp != 0; }
    QString lastWriteError() const { return m_lastWriteError; }

    static QJsonObject widgetContent(const QString &kind, const QString &name,
                                     const QString &url,
                                     const QString &creatorUserId);
    /// Review one widget's resolved address and disclosures before opening it.
    /// QML holds only the opaque ticket; the full URL never leaves this class.
    Q_INVOKABLE QVariantMap prepareOpen(int row);
    /// The changed-target preview for the last reviewed snapshot; no ticket is
    /// armed, and it is empty once that room or generation has moved on.
    Q_INVOKABLE QVariantMap previewOpen();
    /// Re-review the widget last prepared, by stable id, after it changed.
    /// Arms a ticket only when the replacement is actually openable.
    Q_INVOKABLE QVariantMap reprepareOpen();
    /// Open the record a ticket names, but only if the room, session, stable
    /// widget id, resolved URL and disclosures still match what was reviewed.
    /// Returns "opened", "stale", "changed", "gone", "refused" or
    /// "launch_failed".
    Q_INVOKABLE QString confirmOpen(const QString &ticket);
    Q_INVOKABLE void cancelOpen();
    Q_INVOKABLE QString openOutcomeText(const QString &category) const;
    QVariantMap rowAt(int row) const;
    Q_INVOKABLE QString disclosureText(const QString &key) const;
    Q_INVOKABLE QString refusalText(const QString &reason) const;

    using Opener = std::function<bool(const QUrl &)>;
    void setOpenerForTest(Opener opener);

Q_SIGNALS:
    void roomIdChanged();
    void stateChanged();
    void writeFinished(bool ok, const QString &category);
    void lastWriteErrorChanged();

private:
    struct PendingOpen {
        quint64 ticket = 0;
        QString roomId;
        quint64 generation = 0;
        QString stateKey;
        QString url;
        QStringList discloses;
        QString terminal;
    };

    void setState(const QString &state);
    void clear();
    void checkReadDeadline();
    void retireReads(bool newBridge);
    void invalidatePending();
    void notePendingAgainstSnapshot();
    QVariantMap buildReview(int row, bool armTicket, bool requireOpenable);

    MatrixClient *m_client = nullptr;
    QString m_themeName;
    QString m_language;
    QString m_roomId;
    QString m_state = QStringLiteral("idle");
    QList<QVariantMap> m_rows;
    quint64 m_pendingOp = 0;
    quint64 m_writeOp = 0;
    QString m_lastWriteError;
    bool m_canManage = false;
    matrix::pending::PendingTracker m_reads;
    QTimer m_readDeadline;
    quint64 m_lifecycle = 1;
    int m_readDeadlineMs = matrix::pending::kReadDefaultMs;
    Opener m_opener;
    PendingOpen m_pending;
    QString m_lastReviewKey;
    QString m_lastReviewRoomId;
    quint64 m_lastReviewGeneration = 0;
    quint64 m_nextTicket = 1;
    quint64 m_generation = 0;
};
