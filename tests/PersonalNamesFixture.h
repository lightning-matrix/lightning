#pragma once

#include "matrix/MatrixClient.h"

#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVariantMap>

// A client whose account data, roster and rooms are plain test values.
class PersonalNamesClient : public MatrixClient
{
public:
    using MatrixClient::MatrixClient;

    QString user = QStringLiteral("@me:example.org");
    bool prefs = true;
    int reads = 0;
    QList<QVariantMap> writes;
    QStringList otherTypes;
    QList<RoomInfo> roomRows;
    QList<TimelineEvent> events;
    QHash<QString, QString> names;
    QStringList typing;
    QStringList searches;
    QStringList profileRequests;
    QStringList sent;
    quint64 membersOp = 0;

    void signIn(const QString &id)
    {
        user = id;
        Q_EMIT loginSucceeded(id);
    }
    void answer(const QString &type, bool present, const QVariantMap &content = {})
    {
        Q_EMIT accountPrefRead(type, present, content);
    }

    bool supportsAccountPrefs() const override { return prefs; }
    void readAccountPref(const QString &type) override
    {
        ++reads;
        otherTypes.append(type);
    }
    void writeAccountPref(const QString &type, const QVariantMap &content) override
    {
        otherTypes.append(type);
        writes.append(content);
    }
    bool isLoggedIn() const override { return !user.isEmpty(); }
    QString currentUserId() const override { return user; }
    QString homeserverUrl() const override { return {}; }
    bool supportsRoomManagement() const override { return true; }
    quint64 searchUsers(const QString &query, int) override
    {
        searches.append(query);
        return quint64(searches.size());
    }
    quint64 fetchUserProfile(const QString &userId) override
    {
        profileRequests.append(userId);
        return 1000 + quint64(profileRequests.size());
    }
    quint64 requestRoomMembers(const QString &) override { return ++membersOp; }
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override
    {
        user.clear();
        Q_EMIT loggedOut();
    }
    bool restoreSession() override { return false; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return roomRows; }
    QList<TimelineEvent> timeline(const QString &) const override { return events; }
    RoomInfo roomInfo(const QString &roomId) const override
    {
        for (const RoomInfo &room : roomRows)
            if (room.id == roomId)
                return room;
        return {};
    }
    QString displayNameFor(const QString &, const QString &id) const override
    { return names.value(id, id); }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return typing; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &body) override
    { sent.append(body); }
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};
