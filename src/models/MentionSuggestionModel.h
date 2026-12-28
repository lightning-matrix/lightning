#pragma once

#include "matrix/MemberRoster.h"
#include "profile/PersonalNameLookup.h"

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

class MatrixClient;

class MentionSuggestionModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString roomId READ roomId WRITE setRoomId NOTIFY roomIdChanged)
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool membersLoaded READ membersLoaded NOTIFY membersLoadedChanged)
    Q_PROPERTY(bool roomMentionAllowed READ roomMentionAllowed
                   WRITE setRoomMentionAllowed
                   NOTIFY roomMentionAllowedChanged)

public:
    enum Roles {
        UserIdRole = Qt::UserRole + 1,
        DisplayNameRole,
        AvatarMxcRole,
        AmbiguousRole,
        // Power-level role from the member snapshot ("creator"/"administrator"/
        // "moderator"/"user" on Rust, "default" on the mock). QML maps it to a
        // chip.
        RoleRole,
        IsRoomRole,
        // For the popup only. DisplayNameRole is what a mention inserts, and
        // that goes to the room.
        ShownNameRole,
    };

    explicit MentionSuggestionModel(QObject *parent = nullptr);

    bool membersLoaded() const { return m_membersLoaded; }

    void setClient(MatrixClient *client);
    void setPersonalNames(PersonalNameLookup lookup);
    void personalNamesChanged();

    QString roomId() const { return m_roomId; }
    void setRoomId(const QString &roomId);
    QString query() const { return m_query; }
    void setQuery(const QString &query);
    void setRoomMentionAllowed(bool allowed);
    bool roomMentionAllowed() const { return m_roomMentionAllowed; }
    int count() const { return int(m_results.size()); }

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QVariantMap get(int row) const;

    static int matchScore(const QString &query, const QString &displayName,
                          const QString &userId);

Q_SIGNALS:
    void roomIdChanged();
    void queryChanged();
    void countChanged();
    void roomMentionAllowedChanged();
    void membersLoadedChanged();

private Q_SLOTS:
    void onRoomMembersReceived(quint64 opId, const QString &roomId,
                               const QVariantMap &snapshot);
    void onMembersChanged(const QString &roomId);
    void onLoggedOut();

private:
    struct Member {
        QString userId;
        QString displayName;
        QString rawDisplayName;
        QString avatarMxc;
        QString role;
        bool ambiguous = false;
        bool isRoom = false;
        // Case-folded forms cached at load; a keystroke must not re-fold the
        // whole member list.
        QString foldedName;
        QString foldedLocalpart;
        QString foldedUserId;
        QString personalName;
        QString foldedPersonalName;
    };

    // The best kMaxResults members for a folded query. Runs on a worker.
    static QList<Member> bestInRoster(const matrix::MemberRoster &roster,
                                      const QHash<QString, QString> &personalNames,
                                      const QString &foldedQuery);
    void requestMembers();
    void clearRoster();
    void readRosterNames();
    void requestRoster();
    void onRosterReceived(quint64 opId, const QString &roomId,
                          const matrix::MemberRosterPtr &roster);
    void searchRoster();
    void showResults(const QList<Member> &found);
    void setMembersLoaded(bool loaded);
    void rebuild();
    void clearResults();
    void applyPersonalName(Member &member) const;

    static constexpr int kMaxResults = 8;

    MatrixClient *m_client = nullptr;
    PersonalNameLookup m_personalNames;
    QString m_roomId;
    QString m_query;
    // Defaults to offered: the server enforces the real rule, and the caller
    // narrows this only when it knows the account cannot. Defaulting to false
    // would hide @room whenever no room-info snapshot was loaded.
    bool m_roomMentionAllowed = true;
    quint64 m_membersOp = 0;
    bool m_membersRequestOwed = false;
    bool m_membersLoaded = false;
    // At most the first 500 members; m_roster has everyone in a larger room.
    QList<Member> m_all;
    bool m_cut = false;
    matrix::MemberRosterPtr m_roster;
    QHash<QString, QString> m_rosterNames;
    bool m_rosterOwed = false;
    quint64 m_rosterOp = 0;
    QElapsedTimer m_rosterAge;
    QTimer m_rosterRefresh;
    quint64 m_rosterRevision = 0;
    bool m_searching = false;
    // The folded query whose whole-room matches are on screen.
    QString m_rosterResultsFor;
    QList<Member> m_results;
};
