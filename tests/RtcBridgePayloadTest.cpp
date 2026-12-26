
#include "app/SettingsManager.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include <QDateTime>

#include "calls/CallController.h"
#include "calls/CallMediaBackend.h"
#include "matrix/CallSignal.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RustSdkMatrixClient.h"
#include "matrix_rust.h"
#ifdef HAVE_LIGHTNING_WEBRTC
#include "calls/CallFrameCryptor.h"
#include "calls/SfuMediaEngine.h"
#endif

namespace {
class BridgeRosterClient : public MockMatrixClient
{
public:
    QVariantMap snapshot;
    QString currentUserId() const override { return QStringLiteral("@me:x"); }
    RoomInfo roomInfo(const QString &roomId) const override
    {
        RoomInfo room;
        room.id = roomId;
        room.joinedMemberCount = 2;
        MemberInfo cached;
        cached.userId = QStringLiteral("@cached:x");
        room.members.insert(cached.userId, cached);
        return room;
    }
    quint64 requestRoomMembers(const QString &roomId) override
    {
        const quint64 op = ++m_op;
        if (!snapshot.isEmpty())
            Q_EMIT roomMembersReceived(op, roomId, snapshot);
        return op;
    }
    bool supportsCallSignaling() const override { return true; }
    QString takeCallSessionDescription(const QString &) override
    {
        return QStringLiteral("v=0 offer");
    }
    quint64 callAnswer(const QString &, const QString &, const QString &,
                       const QString &, const QString &,
                       const QString &) override
    {
        ++answers;
        return 7;
    }
    quint64 callReject(const QString &, const QString &,
                       const QString &) override
    {
        ++rejects;
        return 8;
    }
    int answers = 0;
    int rejects = 0;

private:
    quint64 m_op = 100;
};

class BridgeMedia : public CallMediaBackend
{
public:
    void createOffer(const QString &) override {}
    void createAnswer(const QString &, const QString &) override
    {
        ++answerRequests;
    }
    void setRemoteAnswer(const QString &, const QString &) override {}
    void addRemoteCandidate(const QString &, const QString &, const QString &,
                            int) override {}
    void setIceServers(const QStringList &, const QString &,
                       const QString &) override {}
    void close(const QString &) override {}
    int answerRequests = 0;
};
}
#endif

class RtcBridgePayloadTest : public QObject
{
    Q_OBJECT

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    static QJsonObject publishedEvent(const QString &delayId,
                                      const QString &delayedCategory)
    {
        QJsonObject out;
        out.insert(QStringLiteral("type"),
                   QStringLiteral("rtc_membership_published"));
        out.insert(QStringLiteral("op_id"), 7);
        out.insert(QStringLiteral("lifecycle"), 1);
        out.insert(QStringLiteral("room_id"), QStringLiteral("!r:example.org"));
        out.insert(QStringLiteral("ok"), true);
        out.insert(QStringLiteral("indeterminate"), false);
        out.insert(QStringLiteral("category"), QString());
        out.insert(QStringLiteral("event_id"), QStringLiteral("$evt"));
        out.insert(QStringLiteral("delay_id"), delayId);
        out.insert(QStringLiteral("delayed_category"), delayedCategory);
        return out;
    }

    static QJsonObject mediaKeyEnvelope(bool stable, int index,
                                        const QByteArray &raw)
    {
        const QString key = QString::fromLatin1(raw.toBase64());
        QJsonObject out;
        out.insert(QStringLiteral("room_id"),
                   QStringLiteral("!r:example.org"));
        if (stable) {
            out.insert(QStringLiteral("member_id"),
                       QStringLiteral("member-1"));
            QJsonObject entry;
            entry.insert(QStringLiteral("index"), index);
            entry.insert(QStringLiteral("key"), key);
            out.insert(QStringLiteral("media_key"), entry);
        } else {
            QJsonObject keys;
            keys.insert(QStringLiteral("index"), index);
            keys.insert(QStringLiteral("key"), key);
            out.insert(QStringLiteral("keys"), keys);
            QJsonObject member;
            member.insert(QStringLiteral("id"),
                          QStringLiteral("@a:example.org:DEV"));
            member.insert(QStringLiteral("claimed_device_id"),
                          QStringLiteral("DEV"));
            out.insert(QStringLiteral("member"), member);
        }
        return out;
    }

    static QJsonObject rustEnvelopePolicy(const QByteArray &json)
    {
        char *raw = mx_rust_rtc_check_media_key_envelope(json.constData());
        if (!raw)
            return {};
        const QByteArray bytes(raw);
        mx_rust_free_cstring(raw);
        return QJsonDocument::fromJson(bytes).object();
    }

    static QJsonObject takeRustEvent(void *handle)
    {
        char *raw = mx_rust_poll_event(handle);
        if (!raw)
            return {};
        const QByteArray bytes(raw);
        mx_rust_free_cstring(raw);
        return QJsonDocument::fromJson(bytes).object();
    }

    static QJsonObject takeRustCommandEvent(void *handle)
    {
        char *raw = mx_rust_poll_command_event(handle);
        if (!raw)
            return {};
        const QByteArray bytes(raw);
        mx_rust_free_cstring(raw);
        return QJsonDocument::fromJson(bytes).object();
    }

    static quint64 admitRoomRead(RustSdkMatrixClient &client, quint64 opId,
                                 const QString &kind)
    {
        return client.admitOperationForTest(
            opId, matrix::operations::Family::Rooms, kind,
            QStringLiteral("!r:example.org"));
    }
#endif

private slots:
    void aNamelessPickerReactionReachesRustValidation_data()
    {
        QTest::addColumn<QString>("emoji");
        QTest::newRow("generic-fox") << QString::fromUtf8("🦊");
        QTest::newRow("preset-thumbsup") << QString::fromUtf8("👍");
    }

    void aNamelessPickerReactionReachesRustValidation()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        QFETCH(QString, emoji);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        const auto before = client.m_opCounter;
        QCOMPARE(client.rtcSendCallReaction(QStringLiteral("!r:example.org"),
                                           QStringLiteral("$membership"),
                                           emoji, QString()), 0ULL);
        QCOMPARE(client.m_opCounter, before + 1);
        client.rtcSendCallReaction(QStringLiteral("!r:example.org"),
                                   QStringLiteral("$membership"),
                                   QString(), QString());
        QCOMPARE(client.m_opCounter, before + 1);
#endif
    }

    void anUnknownCallPermissionIsNotReportedAsRefused()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(admitRoomRead(client, 9, QStringLiteral("room_members")), 9ull);
        QJsonObject event;
        event.insert(QStringLiteral("type"), QStringLiteral("room_members"));
        event.insert(QStringLiteral("op_id"), 9);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("ok"), true);
        event.insert(QStringLiteral("partial"), true);
        event.insert(QStringLiteral("own_can_publish_rtc_membership"),
                     QJsonValue(QJsonValue::Null));
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        QVariantMap snapshot = spy.takeFirst().at(2).toMap();
        QVERIFY2(!snapshot.contains(QStringLiteral("canPublishCallMembership")),
                 "an unknown permission crossed the bridge as a refusal");

        event.insert(QStringLiteral("own_can_publish_rtc_membership"), false);
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        snapshot = spy.takeFirst().at(2).toMap();
        QCOMPARE(snapshot.value(QStringLiteral("canPublishCallMembership")),
                 QVariant(false));
        event.insert(QStringLiteral("own_can_publish_rtc_membership"), true);
        client.handleRustEventForTest(event);
        snapshot = spy.takeFirst().at(2).toMap();
        QCOMPARE(snapshot.value(QStringLiteral("canPublishCallMembership")),
                 QVariant(true));
#endif
    }

    void rtcSessionRowsCarryTheirProtocolMemberId()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::rtcSessionReceived);
        QCOMPARE(client.admitOperationForTest(
                     21, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!r:example.org")),
                 21ULL);
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QJsonObject member;
        member.insert(QStringLiteral("user_id"),
                      QStringLiteral("@me:example.org"));
        member.insert(QStringLiteral("device_id"), QStringLiteral("PHONE"));
        member.insert(QStringLiteral("rtc_identity"),
                      QStringLiteral("@me:example.org:PHONE"));
        member.insert(QStringLiteral("kind"), QStringLiteral("session"));
        member.insert(QStringLiteral("protocol_member_id"),
                      QStringLiteral("member-phone-1"));
        member.insert(QStringLiteral("created_ts"), now - 60000);
        member.insert(QStringLiteral("expires_at_ms"), now + 3600000);
        member.insert(QStringLiteral("event_id"), QStringLiteral("$ev1"));
        QJsonObject event;
        event.insert(QStringLiteral("type"), QStringLiteral("rtc_session"));
        event.insert(QStringLiteral("op_id"), 21);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("source"), QStringLiteral("server"));
        event.insert(QStringLiteral("raw_count"), 1);
        event.insert(QStringLiteral("members"), QJsonArray{member});
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        const RtcSessionData session =
            spy.takeFirst().at(1).value<RtcSessionData>();
        QCOMPARE(session.participants.size(), 1);
        QCOMPARE(session.participants.first().protocolMemberId,
                 QStringLiteral("member-phone-1"));
        QCOMPARE(session.participants.first().deviceId,
                 QStringLiteral("PHONE"));
        QCOMPARE(session.participants.first().wireFormat,
                 QStringLiteral("session"));
#endif
    }

    void aFocusWithOnlyAnSfuUrlCrossesTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const QString sfu = QStringLiteral("wss://sfu.example.org");
        const QJsonObject focus{
            { QStringLiteral("type"), QStringLiteral("livekit") },
            { QStringLiteral("url"), sfu } };

        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QCOMPARE(client.admitOperationForTest(
                     22, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!r:example.org")),
                 22ULL);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("rtc_transports") },
            { QStringLiteral("op_id"), 22 },
            { QStringLiteral("room_id"), QStringLiteral("!r:example.org") },
            { QStringLiteral("server_answered"), true },
            { QStringLiteral("category"), QString() },
            { QStringLiteral("server_transports"), QJsonArray{focus} },
            { QStringLiteral("participant_focus"), focus } });
        QCOMPARE(transports.count(), 1);
        QCOMPARE(transports.first().at(3).toStringList(), QStringList{sfu});
        QCOMPARE(transports.first().at(4).toString(), sfu);

        QSignalSpy sessions(&client, &MatrixClient::rtcSessionReceived);
        QCOMPARE(client.admitOperationForTest(
                     23, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!r:example.org")),
                 23ULL);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("rtc_session") },
            { QStringLiteral("op_id"), 23 },
            { QStringLiteral("room_id"), QStringLiteral("!r:example.org") },
            { QStringLiteral("focus"), focus },
            { QStringLiteral("members"), QJsonArray{QJsonObject{
                { QStringLiteral("user_id"), QStringLiteral("@a:example.org") },
                { QStringLiteral("device_id"), QStringLiteral("DEV") },
                { QStringLiteral("foci"), QJsonArray{focus} } }} } });
        QCOMPARE(sessions.count(), 1);
        const RtcSessionData session =
            sessions.first().at(1).value<RtcSessionData>();
        QCOMPARE(session.focusServiceUrl, sfu);
        QCOMPARE(session.participants.first().focusServiceUrl, sfu);
#endif
    }

    void widgetRowsKeepTheirStateKeyAcrossTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::roomWidgetsReceived);
        QJsonArray discloses{ QStringLiteral("connection") };
        QJsonObject first;
        first.insert(QStringLiteral("id"), QStringLiteral("bounded-id"));
        first.insert(QStringLiteral("stateKey"), QStringLiteral("state-key-one"));
        first.insert(QStringLiteral("creator"), QStringLiteral("@a:example.org"));
        first.insert(QStringLiteral("kind"), QStringLiteral("jitsi"));
        first.insert(QStringLiteral("name"), QStringLiteral("Standup"));
        first.insert(QStringLiteral("url"), QStringLiteral("https://ok.example/a"));
        first.insert(QStringLiteral("refusal"), QString());
        first.insert(QStringLiteral("discloses"), discloses);
        QJsonObject second = first;
        second.insert(QStringLiteral("stateKey"), QStringLiteral("state-key-two"));
        QJsonArray widgets;
        widgets.append(first);
        widgets.append(second);
        QJsonObject event;
        event.insert(QStringLiteral("type"), QStringLiteral("room_widgets"));
        event.insert(QStringLiteral("op_id"), 13);
        event.insert(QStringLiteral("room_id"), QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("ok"), true);
        event.insert(QStringLiteral("can_manage"), true);
        event.insert(QStringLiteral("widgets"), widgets);
        QCOMPARE(client.admitOperationForTest(
                     13, matrix::operations::Family::RoomWidgets,
                     QStringLiteral("widget_read"), QStringLiteral("!r:example.org")),
                 13ULL);
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(0).toULongLong(), 13ULL);
        QCOMPARE(args.at(1).toString(), QStringLiteral("!r:example.org"));
        QCOMPARE(args.at(2).toBool(), true);
        QCOMPARE(args.at(3).toBool(), true);
        const QVariantList rows = args.at(4).toList();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("id")).toString(),
                 QStringLiteral("bounded-id"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("id")).toString(),
                 QStringLiteral("bounded-id"));
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("stateKey")).toString(),
                 QStringLiteral("state-key-one"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("stateKey")).toString(),
                 QStringLiteral("state-key-two"));
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://ok.example/a"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://ok.example/a"));
        QCOMPARE(rows.at(0).toMap().value(QStringLiteral("discloses")).toStringList(),
                 QStringList{ QStringLiteral("connection") });
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("discloses")).toStringList(),
                 QStringList{ QStringLiteral("connection") });
#endif
    }

    void theSendRedactAndMembershipAnswersSurviveTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(admitRoomRead(client, 11, QStringLiteral("room_members")), 11ull);
        QJsonObject event;
        event.insert(QStringLiteral("type"), QStringLiteral("room_members"));
        event.insert(QStringLiteral("op_id"), 11);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("ok"), true);
        event.insert(QStringLiteral("partial"), true);
        event.insert(QStringLiteral("own_can_send_message"),
                     QJsonValue(QJsonValue::Null));
        event.insert(QStringLiteral("own_can_redact_other"),
                     QJsonValue(QJsonValue::Null));
        event.insert(QStringLiteral("own_membership"), QStringLiteral("joined"));
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        QVariantMap snapshot = spy.takeFirst().at(2).toMap();
        QVERIFY2(!snapshot.contains(QStringLiteral("canSendMessages")),
                 "an unknown send permission crossed as an answer");
        QVERIFY2(!snapshot.contains(QStringLiteral("canRedactOthers")),
                 "an unknown redaction permission crossed as an answer");
        QCOMPARE(snapshot.value(QStringLiteral("ownMembership")).toString(),
                 QStringLiteral("joined"));

        event.insert(QStringLiteral("own_can_send_message"), false);
        event.insert(QStringLiteral("own_can_redact_other"), true);
        client.handleRustEventForTest(event);
        snapshot = spy.takeFirst().at(2).toMap();
        QCOMPARE(snapshot.value(QStringLiteral("canSendMessages")), QVariant(false));
        QCOMPARE(snapshot.value(QStringLiteral("canRedactOthers")), QVariant(true));

        QJsonObject notJoined;
        notJoined.insert(QStringLiteral("type"), QStringLiteral("room_members"));
        notJoined.insert(QStringLiteral("op_id"), 12);
        notJoined.insert(QStringLiteral("room_id"),
                         QStringLiteral("!r:example.org"));
        notJoined.insert(QStringLiteral("ok"), false);
        notJoined.insert(QStringLiteral("category"), QStringLiteral("not_joined"));
        notJoined.insert(QStringLiteral("own_membership"), QStringLiteral("invited"));
        QCOMPARE(admitRoomRead(client, 12, QStringLiteral("room_members")), 12ull);
        client.handleRustEventForTest(notJoined);
        snapshot = spy.takeFirst().at(2).toMap();
        QCOMPARE(snapshot.value(QStringLiteral("ok")), QVariant(false));
        QCOMPARE(snapshot.value(QStringLiteral("ownMembership")).toString(),
                 QStringLiteral("invited"));
#endif
    }

    void theOpenRoomFactsSurviveTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(admitRoomRead(client, 21,
                               QStringLiteral("room_own_permissions")),
                 21ull);
        QJsonObject event;
        event.insert(QStringLiteral("type"),
                     QStringLiteral("room_own_permissions"));
        event.insert(QStringLiteral("op_id"), 21);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("own_membership"), QStringLiteral("joined"));
        event.insert(QStringLiteral("own_can_send_message"),
                     QJsonValue(QJsonValue::Null));
        event.insert(QStringLiteral("own_can_redact_other"),
                     QJsonValue(QJsonValue::Null));
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(0).toULongLong(), 21ULL);
        QCOMPARE(args.at(1).toString(), QStringLiteral("!r:example.org"));
        QVariantMap facts = args.at(2).toMap();
        QVERIFY2(!facts.contains(QStringLiteral("canSendMessages")),
                 "an unknown send permission crossed as an answer");
        QVERIFY2(!facts.contains(QStringLiteral("canRedactOthers")),
                 "an unknown redaction permission crossed as an answer");
        QCOMPARE(facts.value(QStringLiteral("ownMembership")).toString(),
                 QStringLiteral("joined"));

        event.insert(QStringLiteral("op_id"), 22);
        event.insert(QStringLiteral("own_can_send_message"), false);
        event.insert(QStringLiteral("own_can_redact_other"), true);
        QCOMPARE(admitRoomRead(client, 22,
                               QStringLiteral("room_own_permissions")),
                 22ull);
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        facts = spy.takeFirst().at(2).toMap();
        QCOMPARE(facts.value(QStringLiteral("canSendMessages")), QVariant(false));
        QCOMPARE(facts.value(QStringLiteral("canRedactOthers")), QVariant(true));

        event.insert(QStringLiteral("op_id"), 23);
        event.insert(QStringLiteral("own_membership"), QStringLiteral("left"));
        event.insert(QStringLiteral("own_can_send_message"),
                     QJsonValue(QJsonValue::Null));
        event.insert(QStringLiteral("own_can_redact_other"),
                     QJsonValue(QJsonValue::Null));
        QCOMPARE(admitRoomRead(client, 23,
                               QStringLiteral("room_own_permissions")),
                 23ull);
        client.handleRustEventForTest(event);
        facts = spy.takeFirst().at(2).toMap();
        QCOMPARE(facts.value(QStringLiteral("ownMembership")).toString(),
                 QStringLiteral("left"));
        QVERIFY(!facts.contains(QStringLiteral("canSendMessages")));
#endif
    }

    void theOpenRoomModerationFactsSurviveTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(admitRoomRead(client, 31,
                               QStringLiteral("room_own_permissions")),
                 31ull);
        QJsonObject event;
        event.insert(QStringLiteral("type"),
                     QStringLiteral("room_own_permissions"));
        event.insert(QStringLiteral("op_id"), 31);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!r:example.org"));
        event.insert(QStringLiteral("own_membership"), QStringLiteral("joined"));
        const QStringList keys = {"canKick",      "canBan",       "canUnban",
                                  "canInvite",    "canEditTopic", "canEditName"};
        const QStringList wire = {"own_can_kick",       "own_can_ban",
                                  "own_can_unban",      "own_can_invite",
                                  "own_can_edit_topic", "own_can_edit_name"};
        const QList<bool> values = {true, false, true, false, true, false};
        for (int i = 0; i < wire.size(); ++i)
            event.insert(wire.at(i), values.at(i));
        client.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        QVariantMap facts = spy.takeFirst().at(2).toMap();
        for (int i = 0; i < keys.size(); ++i)
            QCOMPARE(facts.value(keys.at(i)), QVariant(values.at(i)));

        for (const QString &w : wire)
            event.insert(w, QJsonValue(QJsonValue::Null));
        event.insert(QStringLiteral("op_id"), 32);
        QCOMPARE(admitRoomRead(client, 32,
                               QStringLiteral("room_own_permissions")),
                 32ull);
        client.handleRustEventForTest(event);
        facts = spy.takeFirst().at(2).toMap();
        for (const QString &key : keys)
            QVERIFY2(!facts.contains(key),
                     "an unknown moderation fact crossed as an answer");

        for (const QString &w : wire)
            event.remove(w);
        event.insert(QStringLiteral("op_id"), 33);
        QCOMPARE(admitRoomRead(client, 33,
                               QStringLiteral("room_own_permissions")),
                 33ull);
        client.handleRustEventForTest(event);
        facts = spy.takeFirst().at(2).toMap();
        for (const QString &key : keys)
            QVERIFY(!facts.contains(key));
#endif
    }

    void aTypingSetNobodyRefreshesExpires()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_typingExpiryMs = 300;
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("Room"));
        QJsonObject rooms;
        rooms.insert(QStringLiteral("type"), QStringLiteral("rooms"));
        rooms.insert(QStringLiteral("rooms"), QJsonArray{listed});
        client.handleRustEventForTest(rooms);
        QJsonObject who;
        who.insert(QStringLiteral("user_id"), QStringLiteral("@alice:example.org"));
        QJsonObject typing;
        typing.insert(QStringLiteral("type"), QStringLiteral("typing_update"));
        typing.insert(QStringLiteral("room_id"), room);
        typing.insert(QStringLiteral("users"), QJsonArray{who});
        QSignalSpy changed(&client, &MatrixClient::typingChanged);

        client.handleRustEventForTest(typing);
        QCOMPARE(client.typingUsersFor(room).size(), 1);
        QTest::qWait(200);
        client.handleRustEventForTest(typing);
        QTest::qWait(200);
        QCOMPARE(client.typingUsersFor(room).size(), 1);
        const int before = changed.size();
        QTRY_VERIFY_WITH_TIMEOUT(client.typingUsersFor(room).isEmpty(), 2000);
        QVERIFY(changed.size() > before);
        typing.insert(QStringLiteral("users"), QJsonArray{});
        client.handleRustEventForTest(typing);
        QVERIFY(client.typingUsersFor(room).isEmpty());
#endif
    }

    void aFullRosterDropsTypistsWhoAreNoLongerJoined()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("Room"));
        QJsonObject rooms;
        rooms.insert(QStringLiteral("type"), QStringLiteral("rooms"));
        rooms.insert(QStringLiteral("rooms"), QJsonArray{listed});
        client.handleRustEventForTest(rooms);

        auto user = [](const QString &id) {
            QJsonObject o;
            o.insert(QStringLiteral("user_id"), id);
            return o;
        };
        QJsonObject typing;
        typing.insert(QStringLiteral("type"), QStringLiteral("typing_update"));
        typing.insert(QStringLiteral("room_id"), room);
        typing.insert(QStringLiteral("users"),
                      QJsonArray{user(QStringLiteral("@alice:example.org")),
                                 user(QStringLiteral("@bob:example.org"))});
        client.handleRustEventForTest(typing);
        QCOMPARE(client.typingUsersFor(room).size(), 2);

        auto row = [](const QString &id, const QString &membership) {
            QJsonObject o;
            o.insert(QStringLiteral("user_id"), id);
            o.insert(QStringLiteral("membership"), membership);
            return o;
        };
        QJsonObject roster;
        roster.insert(QStringLiteral("type"), QStringLiteral("room_members"));
        roster.insert(QStringLiteral("op_id"), 21);
        roster.insert(QStringLiteral("room_id"), room);
        roster.insert(QStringLiteral("ok"), true);
        roster.insert(QStringLiteral("members"),
                      QJsonArray{row(QStringLiteral("@alice:example.org"),
                                     QStringLiteral("joined")),
                                 row(QStringLiteral("@bob:example.org"),
                                     QStringLiteral("banned"))});
        QSignalSpy typingSpy(&client, &MatrixClient::typingChanged);
        QCOMPARE(admitRoomRead(client, 21, QStringLiteral("room_members")),
                 21ull);

        roster.insert(QStringLiteral("partial"), true);
        client.handleRustEventForTest(roster);
        QCOMPARE(client.typingUsersFor(room).size(), 2);
        roster.insert(QStringLiteral("partial"), false);
        roster.insert(QStringLiteral("truncated"), true);
        client.handleRustEventForTest(roster);
        QCOMPARE(client.typingUsersFor(room).size(), 2);
        QCOMPARE(typingSpy.count(), 0);

        roster.insert(QStringLiteral("op_id"), 22);
        roster.insert(QStringLiteral("truncated"), false);
        QCOMPARE(admitRoomRead(client, 22, QStringLiteral("room_members")),
                 22ull);
        client.handleRustEventForTest(roster);
        QCOMPARE(client.typingUsersFor(room),
                 QStringList{QStringLiteral("@alice:example.org")});
        QCOMPARE(typingSpy.count(), 1);
#endif
    }

    void theJoinedCountAndJoinRuleReachTheRoom()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("member_count"), 1);
        listed.insert(QStringLiteral("active_member_count"), 2);
        listed.insert(QStringLiteral("join_rule"), QStringLiteral("invite"));
        QJsonObject rooms;
        rooms.insert(QStringLiteral("type"), QStringLiteral("rooms"));
        rooms.insert(QStringLiteral("rooms"), QJsonArray{listed});
        client.handleRustEventForTest(rooms);
        const QList<RoomInfo> all = client.rooms();
        QCOMPARE(all.size(), 1);
        QCOMPARE(all.first().joinedMemberCount, 1);
        QCOMPARE(all.first().activeMemberCount, 2);
        QCOMPARE(all.first().joinRule, QStringLiteral("invite"));
#endif
    }

    void aCurrentRosterReachesTheCallGate()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient rust(&settings);
        QJsonObject event;
        event.insert(QStringLiteral("type"),
                     QStringLiteral("room_members"));
        event.insert(QStringLiteral("op_id"), 1);
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!bridge:example.org"));
        event.insert(QStringLiteral("ok"), true);
        event.insert(QStringLiteral("partial"), false);
        event.insert(QStringLiteral("truncated"), false);
        event.insert(QStringLiteral("current"), true);
        event.insert(QStringLiteral("joined_count"), 2);
        QJsonObject self;
        self.insert(QStringLiteral("user_id"), QStringLiteral("@me:x"));
        self.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        QJsonObject peer;
        peer.insert(QStringLiteral("user_id"), QStringLiteral("@other:x"));
        peer.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        event.insert(QStringLiteral("members"),
                     QJsonArray{self, peer});
        QSignalSpy spy(&rust, &MatrixClient::roomMembersReceived);
        QCOMPARE(rust.admitOperationForTest(
                     1, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"), QStringLiteral("!bridge:example.org")),
                 1ULL);
        rust.handleRustEventForTest(event);
        QCOMPARE(spy.count(), 1);
        const QVariantMap current = spy.takeFirst().at(2).toMap();
        QCOMPARE(current.value(QStringLiteral("current")).toBool(), true);
        QCOMPARE(current.value(QStringLiteral("joinedCount")).toInt(), 2);

        const auto run = [](const QVariantMap &snapshot) {
            BridgeRosterClient client;
            client.snapshot = snapshot;
            BridgeMedia media;
            CallController calls;
            calls.setClient(&client);
            calls.setMediaBackend(&media);
            calls.setOwnUserId(QStringLiteral("@me:x"));
            CallSignal invite;
            invite.kind = CallSignal::Kind::Invite;
            invite.roomId = QStringLiteral("!bridge:example.org");
            invite.eventId = QStringLiteral("$invite-bridge");
            invite.sender = QStringLiteral("@other:x");
            invite.callId = QStringLiteral("call-bridge");
            invite.partyId = QStringLiteral("peer-party");
            invite.lifetimeMs = 60000;
            invite.originServerTs = QDateTime::currentMSecsSinceEpoch();
            QSignalSpy started(&calls, &CallController::incomingCallStarted);
            client.emitCallSignalForTest(invite);
            if (snapshot.value(QStringLiteral("current")).toBool()) {
                QCOMPARE(calls.state(), CallController::State::Ringing);
                QCOMPARE(started.size(), 1);
                QVERIFY(calls.answer());
                QCOMPARE(media.answerRequests, 1);
                QCOMPARE(client.answers, 0);
            } else {
                QCOMPARE(started.size(), 0);
                QCOMPARE(calls.state(), CallController::State::Idle);
                QVERIFY(!calls.answer());
                QCOMPARE(media.answerRequests, 0);
                QCOMPARE(client.rejects, 0);
            }
        };
        run(current);
        QVariantMap stale = current;
        stale.insert(QStringLiteral("current"), false);
        run(stale);
        QVariantMap missing = current;
        missing.remove(QStringLiteral("current"));
        run(missing);
#endif
    }

    void theDelayedRefusalReasonSurvivesTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     7, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!r:example.org")),
                 7ull);
        QSignalSpy spy(&client, &MatrixClient::rtcMembershipPublished);
        client.handleRustEventForTest(
            publishedEvent(QString(), QStringLiteral("unrecognized")));
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(1).toBool(), true);
        QCOMPARE(args.at(3).toString(), QStringLiteral("$evt"));
        QVERIFY(args.at(4).toString().isEmpty());
        QCOMPARE(args.at(5).toString(), QStringLiteral("unrecognized"));
#endif
    }

    void theInconclusiveCountSurvivesTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &RustSdkMatrixClient::cryptoBootstrapEvent);

        QJsonObject out;
        out.insert(QStringLiteral("type"),
                   QStringLiteral("crypto_bootstrap"));
        out.insert(QStringLiteral("kind"),
                   QStringLiteral("auto_key_recovery"));
        out.insert(QStringLiteral("state"), QStringLiteral("ok"));
        out.insert(QStringLiteral("count"), 1);
        out.insert(QStringLiteral("inconclusive"), 31);
        client.handleRustEventForTest(out);

        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(0).toString(), QStringLiteral("auto_key_recovery"));
        QCOMPARE(args.at(1).toString(), QStringLiteral("ok"));
        QCOMPARE(args.at(2).toULongLong(), 1ULL);
        QCOMPARE(args.at(3).toULongLong(), 31ULL);
#endif
    }

    void anEventWithoutTheCountReportsZero()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy spy(&client, &RustSdkMatrixClient::cryptoBootstrapEvent);

        QJsonObject out;
        out.insert(QStringLiteral("type"),
                   QStringLiteral("crypto_bootstrap"));
        out.insert(QStringLiteral("kind"), QStringLiteral("backup_state"));
        out.insert(QStringLiteral("state"), QStringLiteral("enabled"));
        client.handleRustEventForTest(out);

        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(2).toULongLong(), 0ULL);
        QCOMPARE(args.at(3).toULongLong(), 0ULL);
#endif
    }

    void anArmedDelayedRetractionCarriesNoReason()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     7, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!r:example.org")),
                 7ull);
        QSignalSpy spy(&client, &MatrixClient::rtcMembershipPublished);
        client.handleRustEventForTest(
            publishedEvent(QStringLiteral("delay-1"), QString()));
        QCOMPARE(spy.count(), 1);
        const QList<QVariant> args = spy.takeFirst();
        QCOMPARE(args.at(4).toString(), QStringLiteral("delay-1"));
        QVERIFY(args.at(5).toString().isEmpty());
#endif
    }

    void mediaKeyEnvelopePolicyAndTheReceivePathAgree()
    {
#if !defined(ENABLE_RUST_SDK_BACKEND) || !defined(HAVE_LIGHTNING_WEBRTC)
        QSKIP("needs the Rust backend and WebRTC");
#else
        struct Case {
            const char *name;
            bool stable;
            int index;
            int bytes;
            bool accepted;
        };
        const Case cases[] = {
            { "stable-33-index-255", true, 255, 33, true },
            { "stable-64-index-255", true, 255, 64, true },
            { "legacy-16-index-15", false, 15, 16, true },
            { "legacy-33-index-0", false, 0, 33, false },
        };
        SfuMediaEngine engine;
        for (const Case &c : cases) {
            const QByteArray raw(c.bytes, char('a' + c.index % 26));
            const QByteArray json =
                QJsonDocument(mediaKeyEnvelope(c.stable, c.index, raw))
                    .toJson(QJsonDocument::Compact);
            const QJsonObject decision = rustEnvelopePolicy(json);
            QVERIFY2(!decision.isEmpty(), c.name);
            QCOMPARE(decision.value(QStringLiteral("ok")).toBool(),
                     c.accepted);
            const auto protocol = c.stable
                ? CallFrameCryptor::MediaKeyProtocol::Stable
                : CallFrameCryptor::MediaKeyProtocol::Legacy;
            const QString ring =
                QStringLiteral("@%1:example.org/DEV")
                    .arg(QString::fromLatin1(c.name));
            if (!c.accepted) {
                QVERIFY2(!engine.setInboundKeyForProtocol(ring, c.index, raw,
                                                          protocol),
                         c.name);
                QVERIFY2(!engine.recvCryptorFor(ring)->hasKey(c.index),
                         c.name);
                continue;
            }
            QCOMPARE(decision.value(QStringLiteral("protocol")).toString(),
                     c.stable ? QStringLiteral("stable4143")
                              : QStringLiteral("legacy3401"));
            QCOMPARE(decision.value(QStringLiteral("index")).toInt(),
                     c.index);
            QVERIFY2(engine.setInboundKeyForProtocol(ring, c.index, raw,
                                                      protocol),
                     c.name);
            QVERIFY2(engine.recvCryptorFor(ring)->hasKey(c.index), c.name);

            // The production overload carries no protocol; Rust's gate is
            // what lets a stable 33/64-byte key reach its union bound.
            const QString prodRing = ring + QStringLiteral("/prod");
            engine.setInboundKey(prodRing, c.index, raw);
            QVERIFY2(engine.recvCryptorFor(prodRing)->hasKey(c.index),
                     c.name);

            CallFrameCryptor sender;
            QVERIFY(sender.setKeyForProtocol(c.index, raw, protocol));
            sender.setCurrentKeyIndex(c.index);
            const QByteArray payload =
                QByteArray("\x01") + QByteArray(c.name);
            const QByteArray wire = sender.encryptFrame(
                payload, CallFrameCryptor::FrameKind::Audio, 9,
                1000 + c.index);
            QCOMPARE(engine.recvCryptorFor(ring)->decryptFrame(
                         wire, CallFrameCryptor::FrameKind::Audio),
                     payload);
            QCOMPARE(engine.recvCryptorFor(prodRing)->decryptFrame(
                         wire, CallFrameCryptor::FrameKind::Audio),
                     payload);
        }
#endif
    }

    void anUnsupportedProtocolIsRefusedOnceWithItsOperation()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy outcome(&client, &MatrixClient::rtcMembershipPublishOutcome);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);

        const QString room = QStringLiteral("!r:example.org");
        const quint64 op = client.rtcPublishMembership(
            room, QString(), QStringLiteral("audio"), false, false,
            QStringLiteral("nonsense"));
        QVERIFY2(op != 0, "a refused start must still return the op it settles");

        QList<QJsonObject> reserved;
        for (int i = 0; i < 64; ++i) {
            const QJsonObject next =
                takeRustCommandEvent(client.m_rustHandle);
            if (next.isEmpty())
                break;
            if (next.value(QStringLiteral("type")).toString()
                == QLatin1String("rtc_membership_published"))
                reserved.append(next);
        }
        QCOMPARE(reserved.size(), 1);
        QList<QJsonObject> ordinary;
        for (int i = 0; i < 64; ++i) {
            const QJsonObject next = takeRustEvent(client.m_rustHandle);
            if (next.isEmpty())
                break;
            if (next.value(QStringLiteral("type")).toString()
                == QLatin1String("rtc_membership_published"))
                ordinary.append(next);
        }
        QCOMPARE(ordinary.size(), 0);
        const QJsonObject event = reserved.first();
        QCOMPARE(static_cast<quint64>(
                     event.value(QStringLiteral("op_id")).toDouble()),
                 op);
        QVERIFY(event.contains(QStringLiteral("lifecycle")));
        QCOMPARE(event.value(QStringLiteral("room_id")).toString(), room);
        QCOMPARE(event.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(event.value(QStringLiteral("category")).toString(),
                 QStringLiteral("unsupported_protocol"));
        QCOMPARE(event.value(QStringLiteral("indeterminate")).toBool(), false);

        const quint64 lifecycle = static_cast<quint64>(
            event.value(QStringLiteral("lifecycle")).toDouble());
        client.handleRustEventForTest(event);
        QCOMPARE(outcome.count(), 1);
        const QList<QVariant> outcomeArgs = outcome.takeFirst();
        QCOMPARE(outcomeArgs.at(0).toULongLong(), op);
        QCOMPARE(outcomeArgs.at(1).toULongLong(), lifecycle);
        QCOMPARE(outcomeArgs.at(2).toBool(), false);
        QCOMPARE(outcomeArgs.at(3).toBool(), false);
        QCOMPARE(outcomeArgs.at(4).toString(),
                 QStringLiteral("unsupported_protocol"));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.takeFirst().at(0).toULongLong(), op);
#endif
    }

    void aBackendCompletionCarriesOneCorrelatedOutcome()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     7, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!r:example.org")),
                 7ull);
        QSignalSpy outcome(&client, &MatrixClient::rtcMembershipPublishOutcome);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);

        QJsonObject event = publishedEvent(QString(), QString());
        event.insert(QStringLiteral("ok"), false);
        event.insert(QStringLiteral("category"), QStringLiteral("network"));
        event.insert(QStringLiteral("indeterminate"), true);
        client.handleRustEventForTest(event);

        QCOMPARE(outcome.count(), 1);
        const QList<QVariant> outcomeArgs = outcome.takeFirst();
        QCOMPARE(outcomeArgs.at(0).toULongLong(), 7ULL);
        QCOMPARE(outcomeArgs.at(1).toULongLong(), 1ULL);
        QCOMPARE(outcomeArgs.at(2).toBool(), false);
        QCOMPARE(outcomeArgs.at(3).toBool(), true);
        QCOMPARE(outcomeArgs.at(4).toString(), QStringLiteral("network"));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.takeFirst().at(0).toULongLong(), 7ULL);
#endif
    }

    void sfuConnectKeepsItsSessionIdentityAndRejectsStaleReports()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy states(&client, &MatrixClient::sfuStateChanged);
        QSignalSpy joined(&client, &MatrixClient::sfuJoined);
        QSignalSpy participants(&client,
                                &MatrixClient::sfuParticipantsChanged);

        QCOMPARE(client.sfuConnect(QStringLiteral("https://focus.example.org"),
                                   QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.m_sfuConnectOp, 0ull);

        client.m_sfuConnectOp = 31;
        QJsonObject signal;
        signal.insert(QStringLiteral("type"), QStringLiteral("sfu_state"));
        signal.insert(QStringLiteral("op_id"), 31);
        signal.insert(QStringLiteral("generation"), 7);
        signal.insert(QStringLiteral("state"), QStringLiteral("signalling"));
        client.handleRustEventForTest(signal);
        QCOMPARE(states.count(), 1);
        QCOMPARE(client.m_sfuSessionGeneration, 7ull);

        QJsonObject abandoned = signal;
        abandoned.insert(QStringLiteral("op_id"), 30);
        client.handleRustEventForTest(abandoned);
        QCOMPARE(states.count(), 1);

        QJsonObject join;
        join.insert(QStringLiteral("type"), QStringLiteral("sfu_joined"));
        join.insert(QStringLiteral("generation"), 6);
        join.insert(QStringLiteral("identity"), QStringLiteral("local"));
        client.handleRustEventForTest(join);
        QCOMPARE(joined.count(), 0);
        join.insert(QStringLiteral("generation"), 7);
        client.handleRustEventForTest(join);
        QCOMPARE(joined.count(), 1);

        QJsonObject roster;
        roster.insert(QStringLiteral("type"),
                      QStringLiteral("sfu_participants"));
        roster.insert(QStringLiteral("generation"), 6);
        roster.insert(QStringLiteral("participants"), QJsonArray{});
        client.handleRustEventForTest(roster);
        QCOMPARE(participants.count(), 0);
        roster.insert(QStringLiteral("generation"), 7);
        client.handleRustEventForTest(roster);
        QCOMPARE(participants.count(), 1);
#endif
    }
};

QTEST_MAIN(RtcBridgePayloadTest)
#include "RtcBridgePayloadTest.moc"
