#include "calls/CallFrameCryptor.h"
#include "calls/RtcController.h"
#include "calls/ScreenCastPortal.h"
#include "calls/SfuCallController.h"
#include "calls/SfuMediaEngine.h"
#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RtcSession.h"

#include <QLoggingCategory>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <atomic>
#include <utility>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <gst/gst.h>

namespace {
class DeclaringClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    void sfuAddTrackFor(quint64, int, const QString &cid, const QString &name,
                        int, int, int, bool, bool) override
    {
        if (name == QLatin1String("screen"))
            calls << QStringLiteral("add:") + cid;
        else if (name == QLatin1String("camera"))
            cameras << cid;
    }
    void sfuAddShareWithBackupFor(quint64, const QString &cid,
                                  const QString &backupCid, int, int,
                                  bool) override
    {
        calls << QStringLiteral("backup:") + cid + QLatin1Char('+') + backupCid;
    }
    void sfuMuteTrack(const QString &sid, bool muted) override
    {
        mutes.append(qMakePair(sid, muted));
    }
    QList<QPair<QString, bool>> mutes;
    void sfuLocalDescriptionFor(quint64, int, const QString &kind,
                                const QString &target, const QString &) override
    {
        if (kind == QLatin1String("offer")
            && target == QLatin1String("publisher"))
            calls << QStringLiteral("offer");
    }
    QStringList calls;
    QStringList cameras;
};

class JoinHandoffClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsSfu() const override { return true; }
    bool supportsMatrixRtc() const override { return true; }
    quint64 rtcTransports(const QString &) override
    {
        return lastTransportsOp = ++ops;
    }
    quint64 rtcPublishMembership(const QString &roomId, const QString &,
                                 const QString &intent, bool, bool,
                                 const QString &) override
    {
        publishes.append(roomId + QLatin1Char('|') + intent);
        return lastPublishOp = ++ops;
    }
    quint64 rtcRetractMembership(const QString &, const QString &) override
    {
        ++retractions;
        return ++ops;
    }
    quint64 sfuConnectMany(const QStringList &urls,
                           const QString &) override
    {
        connects.append(urls);
        return ++ops;
    }
    void sfuAddTrackFor(quint64, int, const QString &cid, const QString &name,
                        int, int, int, bool, bool) override
    {
        adds.append(name + QLatin1Char(':') + cid);
    }
    void answerTransports(const QStringList &urls)
    {
        Q_EMIT rtcTransportsReceived(lastTransportsOp, true, QString(), urls,
                                     QString());
    }
    void answerPublish()
    {
        Q_EMIT rtcMembershipPublished(lastPublishOp, true, QString(),
                                      QStringLiteral("$event"),
                                      QStringLiteral("delay-1"), QString());
    }
    quint64 ops = 100;
    quint64 lastTransportsOp = 0;
    quint64 lastPublishOp = 0;
    QStringList publishes;
    QList<QStringList> connects;
    QStringList adds;
    int retractions = 0;
};

class ReconnectingDeclaringClient : public DeclaringClient
{
public:
    explicit ReconnectingDeclaringClient(QObject *parent = nullptr)
        : DeclaringClient(parent) {}
    quint64 sfuConnect(const QString &, const QString &) override
    {
        ++connectCalls;
        return ++ops;
    }
    quint64 sfuConnectMany(const QStringList &urls, const QString &) override
    {
        if (urls.isEmpty())
            return 0;
        return sfuConnect(urls.first(), QString());
    }
    int connectCalls = 0;
    quint64 ops = 100;
};

class SessionClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool supportsMatrixRtc() const override { return true; }
    quint64 rtcSession(const QString &, bool) override
    {
        ++reads;
        return lastSessionOp = ++ops;
    }
    quint64 ops = 1000;
    quint64 lastSessionOp = 0;
    int reads = 0;
};

class WarningCapture
{
public:
    WarningCapture()
    {
        s_self = this;
        m_previous = qInstallMessageHandler(handle);
    }
    ~WarningCapture()
    {
        qInstallMessageHandler(m_previous);
        s_self = nullptr;
    }
    QString text() const { return m_text; }

private:
    static void handle(QtMsgType, const QMessageLogContext &,
                       const QString &message)
    {
        if (s_self)
            s_self->m_text += message + QLatin1Char('\n');
    }

    static inline WarningCapture *s_self = nullptr;
    QtMessageHandler m_previous = nullptr;
    QString m_text;
};
constexpr int kRingBudget = 64;
// Mirrors MAX_RAW_MEMBER_EVENTS and MAX_MEMBERS in rust/src/rtc.rs.
constexpr int kRustRawMembershipCap = 512;
constexpr int kRustMemberCap = 128;

QStringList *g_logSink = nullptr;
void collectLogMessage(QtMsgType, const QMessageLogContext &,
                       const QString &message)
{
    if (g_logSink)
        g_logSink->append(message);
}

QString ringOf(const QString &user, const QString &device)
{
    return user + QChar(0x1f) + device;
}

QVariantMap sfuRow(const QString &identity, const QString &sid,
                   bool disconnected = false)
{
    QVariantMap row{{QStringLiteral("identity"), identity},
                    {QStringLiteral("sid"), sid},
                    {QStringLiteral("tracks"), QVariantList()}};
    if (disconnected)
        row.insert(QStringLiteral("state"), QStringLiteral("disconnected"));
    return row;
}

// A LiveKit subscriber offer whose only video payload is AV1.
QString av1OnlySubscriberOffer()
{
    const QString transport = QStringLiteral(
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:abcd\r\na=ice-pwd:0123456789012345678901234\r\n"
        "a=setup:actpass\r\n");
    return QStringLiteral(
        "v=0\r\n"
        "o=- 1 1 IN IP4 0.0.0.0\r\n"
        "s=-\r\nt=0 0\r\n"
        "a=group:BUNDLE 0 1 2\r\n"
        "a=fingerprint:sha-256 %1\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n")
        .arg(QStringList(32, QStringLiteral("AB")).join(QLatin1Char(':')))
        + transport + QStringLiteral(
        "a=mid:0\r\na=sctp-port:5000\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n")
        + transport + QStringLiteral(
        "a=mid:1\r\na=sendonly\r\na=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=ssrc:1000 cname:a\r\n"
        "a=ssrc:1000 msid:PA_b|TR_audio TR_audio\r\n"
        "a=msid:PA_b|TR_audio TR_audio\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 45\r\n")
        + transport + QStringLiteral(
        "a=mid:2\r\na=sendonly\r\na=rtcp-mux\r\n"
        "a=rtpmap:45 AV1/90000\r\n"
        "a=ssrc:2000 cname:b\r\n"
        "a=ssrc:2000 msid:PA_b|TR_av1 TR_av1\r\n"
        "a=msid:PA_b|TR_av1 TR_av1\r\n");
}

void wireLoopback(SfuMediaEngine &sender, SfuMediaEngine &receiver,
                  QObject *context, QString *failure)
{
    const auto note = [failure](const QString &why) {
        if (failure->isEmpty())
            *failure = why;
    };
    QObject::connect(&sender, &SfuMediaEngine::failed, context, note);
    QObject::connect(&receiver, &SfuMediaEngine::failed, context, note);
    QObject::connect(
        &sender, &SfuMediaEngine::localDescription, &receiver,
        [&receiver](int target, const QString &kind, const QString &sdp) {
            if (target == int(SfuMediaEngine::Target::Publisher)
                && kind == QStringLiteral("offer"))
                receiver.applyRemoteDescription(
                    SfuMediaEngine::Target::Subscriber, kind, sdp);
        });
    QObject::connect(
        &receiver, &SfuMediaEngine::localDescription, &sender,
        [&sender](int target, const QString &kind, const QString &sdp) {
            if (target == int(SfuMediaEngine::Target::Subscriber)
                && kind == QStringLiteral("answer"))
                sender.applyRemoteDescription(
                    SfuMediaEngine::Target::Publisher, kind, sdp);
        });
    QObject::connect(&sender, &SfuMediaEngine::localCandidate, &receiver,
                     [&receiver](int target, const QString &init) {
                         if (target == int(SfuMediaEngine::Target::Publisher))
                             receiver.applyRemoteCandidate(
                                 SfuMediaEngine::Target::Subscriber, init);
                     });
    QObject::connect(&receiver, &SfuMediaEngine::localCandidate, &sender,
                     [&sender](int target, const QString &init) {
                         if (target == int(SfuMediaEngine::Target::Subscriber))
                             sender.applyRemoteCandidate(
                                 SfuMediaEngine::Target::Publisher, init);
                     });
}

GstElement *firstSinkOf(GstElement *bin)
{
    if (!bin)
        return nullptr;
    GstIterator *it = gst_bin_iterate_sinks(GST_BIN(bin));
    GValue item = G_VALUE_INIT;
    GstElement *found = nullptr;
    if (gst_iterator_next(it, &item) == GST_ITERATOR_OK)
        found = GST_ELEMENT(g_value_get_object(&item));
    g_value_unset(&item);
    gst_iterator_free(it);
    return found;
}

void countBuffersAt(GstElement *sink, std::atomic<int> *counter)
{
    if (!sink)
        return;
    GstPad *pad = gst_element_get_static_pad(sink, "sink");
    if (!pad)
        return;
    gst_pad_add_probe(
        pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad *, GstPadProbeInfo *, gpointer data) {
            static_cast<std::atomic<int> *>(data)->fetch_add(1);
            return GST_PAD_PROBE_OK;
        },
        counter, nullptr);
    gst_object_unref(pad);
}

struct PatternFrames {
    std::atomic<int> frames{0};
    std::atomic<int> bright{0};
    std::atomic<int> dark{0};
};

// The receive bin ends in an RGBA appsink in test mode. A white and a black
// test pattern stay at the ends of the luma range through VP8.
void countPatternsAt(GstElement *videoBin, PatternFrames *counts)
{
    GstElement *sink = firstSinkOf(videoBin);
    if (!sink)
        return;
    GstPad *pad = gst_element_get_static_pad(sink, "sink");
    if (!pad)
        return;
    gst_pad_add_probe(
        pad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad *, GstPadProbeInfo *info, gpointer data) {
            auto *counts = static_cast<PatternFrames *>(data);
            GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
            if (!buffer)
                return GST_PAD_PROBE_OK;
            GstMapInfo map;
            if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
                return GST_PAD_PROBE_OK;
            quint64 luma = 0;
            guint samples = 0;
            for (gsize at = 0; at + 2 < map.size; at += 64) {
                luma += 299u * map.data[at] + 587u * map.data[at + 1]
                    + 114u * map.data[at + 2];
                ++samples;
            }
            gst_buffer_unmap(buffer, &map);
            if (samples == 0)
                return GST_PAD_PROBE_OK;
            ++counts->frames;
            const quint64 mean = luma / (quint64(samples) * 1000u);
            if (mean > 160)
                ++counts->bright;
            else if (mean < 80)
                ++counts->dark;
            return GST_PAD_PROBE_OK;
        },
        counts, nullptr);
    gst_object_unref(pad);
}

// A connected call with a real engine, an RTC membership view and keys
// delivered the way the to-device handler delivers them.
struct KeyedCall
{
    SessionClient client;
    RtcController rtc;
    SfuCallController call;
    SfuMediaEngine engine;
    const QString room = QStringLiteral("!keys:x");
    QString source = QStringLiteral("server");

    KeyedCall()
    {
        rtc.setClient(&client);
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setMediaEngine(&engine);
        call.setMembershipForTest(room, QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
    }
    static QString hashedIdentityFor(const QString &user,
                                     const QString &device)
    {
        return QStringLiteral("hash") + user + QLatin1Char(':') + device;
    }
    void members(const QList<QPair<QString, QString>> &devices)
    {
        rtc.refresh(room);
        deliverMembers(devices);
    }
    void hashedMembers(const QList<QPair<QString, QString>> &devices)
    {
        rtc.refresh(room);
        deliverHashedMembers(devices);
    }
    void deliverHashedMembers(const QList<QPair<QString, QString>> &devices)
    {
        RtcSessionData session;
        session.roomId = room;
        session.source = source;
        for (const auto &device : devices) {
            RtcParticipant member;
            member.userId = device.first;
            member.deviceId = device.second;
            member.rtcIdentity = hashedIdentityFor(device.first, device.second);
            member.hashedRtcIdentity = member.rtcIdentity;
            member.intent = QStringLiteral("audio");
            member.membershipEventId = QStringLiteral("$m") + member.rtcIdentity;
            member.wireFormat = QStringLiteral("rtc");
            session.participants.append(member);
        }
        deliverSession(session);
    }
    void deliverSessionAt(quint64 op, const RtcSessionData &session)
    {
        Q_EMIT client.rtcSessionReceived(op, session);
    }
    void deliverSession(const RtcSessionData &session)
    {
        deliverSessionAt(client.lastSessionOp, session);
    }
    RtcSessionData membersSession(
        const QList<QPair<QString, QString>> &devices) const
    {
        RtcSessionData session;
        session.roomId = room;
        session.source = source;
        for (const auto &device : devices) {
            RtcParticipant member;
            member.userId = device.first;
            member.deviceId = device.second;
            member.rtcIdentity = device.first + QLatin1Char(':') + device.second;
            member.intent = QStringLiteral("audio");
            member.membershipEventId = QStringLiteral("$m") + member.rtcIdentity;
            member.wireFormat = QStringLiteral("session");
            session.participants.append(member);
        }
        return session;
    }
    void deliverMembers(const QList<QPair<QString, QString>> &devices)
    {
        deliverSession(membersSession(devices));
    }
    void deliverMembersAt(quint64 op,
                          const QList<QPair<QString, QString>> &devices)
    {
        deliverSessionAt(op, membersSession(devices));
    }
    void fillerKeys(int count, const QString &prefix)
    {
        for (int i = 0; i < count; ++i) {
            key(QStringLiteral("@%1%2:x").arg(prefix).arg(i),
                QStringLiteral("%1D%2").arg(prefix).arg(i), 0);
        }
    }
    void key(const QString &user, const QString &device, int index)
    {
        QVERIFY(QMetaObject::invokeMethod(
            &call, "onMediaKeyReceived", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, user), Q_ARG(QString, device),
            Q_ARG(int, index),
            Q_ARG(QString, QString::fromLatin1(
                               QByteArray(16, char('a' + index)).toBase64()))));
    }
    void stableKey(const QString &user, const QString &device,
                   const QString &memberInstance, int index,
                   const QByteArray &raw)
    {
        QVERIFY(QMetaObject::invokeMethod(
            &call, "onMediaKeyReceived", Qt::DirectConnection,
            Q_ARG(QString, room), Q_ARG(QString, user), Q_ARG(QString, device),
            Q_ARG(int, index),
            Q_ARG(QString, QString::fromLatin1(raw.toBase64())),
            Q_ARG(QString, QStringLiteral("stable4143")),
            Q_ARG(QString, memberInstance)));
    }
};
}

class SfuShareDeclarationTest : public QObject
{
    Q_OBJECT

private:
    static bool standInAvailable()
    {
        return gst_init_check(nullptr, nullptr, nullptr)
            && SfuMediaEngine::firstMissingElement(
                   {QByteArrayLiteral("openh264enc"),
                    QByteArrayLiteral("h264parse")}).isEmpty();
    }
    static void useHardware(bool on)
    {
        SfuMediaEngine::clearShareHardwareEncoderFailedForTest();
        if (on) {
            qputenv("LIGHTNING_SHARE_ENCODER", "hardware");
            SfuMediaEngine::setShareHardwareEncoderForTest(
                SfuMediaEngine::ShareHardwareEncoder{
                    {"openh264enc", "bitrate=%1 gop-size=%2",
                     "constrained-baseline", false},
                    false});
        } else {
            qunsetenv("LIGHTNING_SHARE_ENCODER");
            SfuMediaEngine::setShareHardwareEncoderForTest(std::nullopt);
        }
    }

    QTemporaryDir m_configHome;

private slots:
    void initTestCase()
    {
        // No test may write the user's own settings.
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("sfu-share-declaration-test"));
        qputenv("LIGHTNING_SHARE_GPU", "0");
        QString whyNot;
        if (!SfuMediaEngine::runtimeAvailable(&whyNot))
            QSKIP(qPrintable(whyNot));
    }
    void cleanup() { useHardware(false); }

    void storedLevelsSurviveTheEngineStartingOnJoin()
    {
        const QString user = QStringLiteral("@her:x");
        const QString identity = user + QStringLiteral(":HERDEV");

        SettingsManager settings;
        settings.saveSession(QStringLiteral("https://example.org"),
                             QStringLiteral("@me:x"), QStringLiteral("DEV"),
                             QStringLiteral("token-fixture"));
        settings.setCallParticipantVolume(user, 90);
        settings.setCallShareVolume(user, 10);

        KeyedCall f;
        f.engine.setTestSourceMode(true);
        f.call.setSettings(&settings);
        f.members({{user, QStringLiteral("HERDEV")}});

        const auto track = [](const char *source, const char *sid) {
            return QVariant(QVariantMap{
                {QStringLiteral("source"), QLatin1String(source)},
                {QStringLiteral("sid"), QLatin1String(sid)},
                {QStringLiteral("muted"), false}});
        };
        QVariantMap row = sfuRow(identity, QStringLiteral("PA_her"));
        row.insert(QStringLiteral("tracks"),
                   QVariantList{track("microphone", "TR_mic"),
                                track("screen_share", "TR_share"),
                                track("screen_share_audio", "TR_share_audio")});
        Q_EMIT f.client.sfuJoined(QStringLiteral("@me:x:DEV"), {row}, {},
                                  QByteArray());

        QCOMPARE(f.engine.chosenVolumeForTest(QStringLiteral("PA_her"),
                                              QStringLiteral("TR_share_audio")),
                 10);
        QCOMPARE(f.engine.chosenVolumeForTest(QStringLiteral("PA_her"),
                                              QStringLiteral("TR_mic")),
                 90);
        settings.setCallParticipantVolume(user, 100);
        settings.setCallShareVolume(user, 100);
        f.engine.stop();
    }

    void everyShareKeepsItsOwnLevel_data()
    {
        QTest::addColumn<QString>("otherUser");
        QTest::newRow("two-people") << QStringLiteral("@him:x");
        QTest::newRow("one-person-on-two-devices") << QStringLiteral("@two:x");
    }

    void everyShareKeepsItsOwnLevel()
    {
        QFETCH(QString, otherUser);
        const QString user = QStringLiteral("@two:x");
        SettingsManager settings;
        settings.saveSession(QStringLiteral("https://example.org"),
                             QStringLiteral("@me:x"), QStringLiteral("DEV"),
                             QStringLiteral("token-fixture"));
        const auto forget = [&] {
            for (const QString &who : {user, otherUser}) {
                settings.setCallParticipantVolume(who, 100);
                settings.setCallShareVolume(who, 100);
            }
        };
        forget();

        KeyedCall f;
        f.engine.setTestSourceMode(true);
        f.call.setSettings(&settings);
        f.members({{user, QStringLiteral("ONE")},
                   {otherUser, QStringLiteral("TWO")}});
        const auto person = [](const QString &identity, const QString &sid) {
            const auto track = [&](const char *source, const char *key) {
                return QVariant(QVariantMap{
                    {QStringLiteral("source"), QLatin1String(source)},
                    {QStringLiteral("sid"), QLatin1String(key) + sid},
                    {QStringLiteral("muted"), false}});
            };
            QVariantMap row = sfuRow(identity, sid);
            row.insert(QStringLiteral("tracks"),
                       QVariantList{track("microphone", "TR_mic_"),
                                    track("screen_share", "TR_share_"),
                                    track("screen_share_audio", "TR_sound_")});
            return QVariant(row);
        };
        Q_EMIT f.client.sfuJoined(
            QStringLiteral("@me:x:DEV"),
            {person(user + QStringLiteral(":ONE"), QStringLiteral("PA_1")),
             person(otherUser + QStringLiteral(":TWO"), QStringLiteral("PA_2"))},
            {}, QByteArray());
        QCOMPARE(f.call.shareModel()->rowCount(), 2);

        const QString first = QStringLiteral("TR_share_PA_1");
        const QString second = QStringLiteral("TR_share_PA_2");
        const auto sound = [&](const char *sid) {
            const QString stream = QString::fromLatin1(sid);
            return f.engine.chosenVolumeForTest(
                stream, QStringLiteral("TR_sound_") + stream);
        };
        const auto mic = [&](const char *sid) {
            const QString stream = QString::fromLatin1(sid);
            return f.engine.chosenVolumeForTest(
                stream, QStringLiteral("TR_mic_") + stream);
        };

        f.call.setShareVolume(first, 30);
        QCOMPARE(sound("PA_1"), 30);
        QCOMPARE(sound("PA_2"), 100);
        QCOMPARE(f.call.shareVolume(second), 100);

        f.call.setShareVolume(second, 70);
        QCOMPARE(sound("PA_1"), 30);
        QCOMPARE(sound("PA_2"), 70);
        QCOMPARE(f.call.shareVolume(first), 30);
        QCOMPARE(f.call.shareVolume(second), 70);
        QCOMPARE(settings.callShareVolume(otherUser), 70);

        f.call.setParticipantVolume(otherUser + QStringLiteral(":TWO"), 50);
        QCOMPARE(mic("PA_2"), 50);
        QCOMPARE(sound("PA_1"), 30);
        QCOMPARE(sound("PA_2"), 70);

        forget();
        f.engine.stop();
    }

    void aStableKeyReachesItsProtocolScopedEngineRing()
    {
        KeyedCall f;
        RtcParticipant member;
        member.userId = QStringLiteral("@stable:x");
        member.deviceId = QStringLiteral("SDEV");
        member.wireFormat = QStringLiteral("session");
        member.protocol = QStringLiteral("stable4143");
        member.memberInstance = QStringLiteral("member-1");
        member.rtcIdentity = QStringLiteral("member-1");
        member.authenticatedDevice = QStringLiteral("SDEV");
        member.authenticated = true;
        member.intent = QStringLiteral("audio");
        member.membershipEventId = QStringLiteral("$stable-member");
        RtcSessionData session;
        session.roomId = f.room;
        session.source = QStringLiteral("server");
        session.participants = {member};
        f.deliverSession(session);

        const QByteArray raw(32, 's');
        f.stableKey(member.userId, member.deviceId, member.memberInstance,
                    0, raw);
        const QString ring = member.userId + QChar(0x1f) + member.deviceId
            + QChar(0x1f) + QStringLiteral("stable") + QChar(0x1f)
            + QStringLiteral("m.call#room") + QChar(0x1f)
            + member.memberInstance;
        QVERIFY2(f.call.inboundRingNamesForTest().contains(ring),
                 qPrintable(f.call.inboundRingNamesForTest().join(
                     QLatin1Char(','))));
        const auto cryptor = f.engine.recvCryptorFor(ring);
        QVERIFY2(cryptor->hasKey(0), "the stable key missed the engine ring");
        CallFrameCryptor sender;
        QVERIFY(sender.setKeyForProtocol(
            0, raw, CallFrameCryptor::MediaKeyProtocol::Stable));
        sender.setCurrentKeyIndex(0);
        const QByteArray payload = QByteArrayLiteral("\x01stable-payload");
        const QByteArray wire = sender.encryptFrame(
            payload, CallFrameCryptor::FrameKind::Audio, 9, 1000);
        QCOMPARE(cryptor->decryptFrame(wire,
                                       CallFrameCryptor::FrameKind::Audio),
                  payload);
    }

    void aStableKeyFromTheWrongSenderDeviceNeverReachesTheEngineRing()
    {
        KeyedCall f;
        RtcParticipant member;
        member.userId = QStringLiteral("@stable:x");
        member.deviceId = QStringLiteral("SDEV");
        member.wireFormat = QStringLiteral("session");
        member.protocol = QStringLiteral("stable4143");
        member.memberInstance = QStringLiteral("member-1");
        member.rtcIdentity = QStringLiteral("member-1");
        member.authenticatedDevice = QStringLiteral("SDEV");
        member.authenticated = true;
        member.intent = QStringLiteral("audio");
        member.membershipEventId = QStringLiteral("$stable-member");
        RtcSessionData session;
        session.roomId = f.room;
        session.source = QStringLiteral("server");
        session.participants = {member};
        f.rtc.refresh(f.room);
        f.deliverSession(session);

        const QByteArray raw(32, 's');
        f.stableKey(member.userId, QStringLiteral("WRONGDEV"),
                    member.memberInstance, 0, raw);
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 0);
        QCOMPARE(f.call.inboundRingCountForTest(), 0);
        const QString ring = member.userId + QChar(0x1f) + member.deviceId
            + QChar(0x1f) + QStringLiteral("stable") + QChar(0x1f)
            + QStringLiteral("m.call#room") + QChar(0x1f)
            + member.memberInstance;
        const auto cryptor = f.engine.recvCryptorFor(ring);
        QVERIFY(!cryptor->hasKey(0));
        CallFrameCryptor sender;
        QVERIFY(sender.setKeyForProtocol(
            0, raw, CallFrameCryptor::MediaKeyProtocol::Stable));
        sender.setCurrentKeyIndex(0);
        const QByteArray payload = QByteArrayLiteral("\x01stable-payload");
        const QByteArray wire = sender.encryptFrame(
            payload, CallFrameCryptor::FrameKind::Audio, 9, 1000);
        QVERIFY(!wire.isEmpty());
        QVERIFY2(cryptor->decryptFrame(wire,
                                       CallFrameCryptor::FrameKind::Audio)
                         .isEmpty(),
                 "a key whose sender device does not match the member "
                 "decrypted media");

        f.stableKey(member.userId, member.deviceId, member.memberInstance,
                    0, raw);
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 1);
        QVERIFY(cryptor->hasKey(0));
        QCOMPARE(cryptor->decryptFrame(wire,
                                       CallFrameCryptor::FrameKind::Audio),
                 payload);
    }

    void stableRotationsPastSixteenKeepDecryptingAtTheNewIndex()
    {
        KeyedCall f;
        RtcParticipant member;
        member.userId = QStringLiteral("@stable:x");
        member.deviceId = QStringLiteral("SDEV");
        member.wireFormat = QStringLiteral("session");
        member.protocol = QStringLiteral("stable4143");
        member.memberInstance = QStringLiteral("member-1");
        member.rtcIdentity = QStringLiteral("member-1");
        member.authenticatedDevice = QStringLiteral("SDEV");
        member.authenticated = true;
        member.intent = QStringLiteral("audio");
        member.membershipEventId = QStringLiteral("$stable-member");
        RtcSessionData session;
        session.roomId = f.room;
        session.source = QStringLiteral("server");
        session.participants = {member};
        f.rtc.refresh(f.room);
        f.deliverSession(session);

        for (int index = 0; index <= 20; ++index) {
            f.stableKey(member.userId, member.deviceId,
                        member.memberInstance, index,
                        QByteArray(32, char('a' + index)));
        }
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 21);
        QCOMPARE(f.call.inboundRingCountForTest(), 1);
        const QString ring = member.userId + QChar(0x1f) + member.deviceId
            + QChar(0x1f) + QStringLiteral("stable") + QChar(0x1f)
            + QStringLiteral("m.call#room") + QChar(0x1f)
            + member.memberInstance;
        const auto cryptor = f.engine.recvCryptorFor(ring);
        const auto decryptsAt = [&cryptor](int index, const QByteArray &raw) {
            CallFrameCryptor sender;
            if (!sender.setKeyForProtocol(
                    index, raw, CallFrameCryptor::MediaKeyProtocol::Stable))
                return false;
            sender.setCurrentKeyIndex(index);
            const QByteArray payload = QByteArrayLiteral("\x01rotated");
            const QByteArray wire = sender.encryptFrame(
                payload, CallFrameCryptor::FrameKind::Audio, 9, 1000 + index);
            return !wire.isEmpty()
                && cryptor->decryptFrame(wire,
                                         CallFrameCryptor::FrameKind::Audio)
                    == payload;
        };
        QVERIFY2(cryptor->hasKey(20),
                 "key index 20 was not retained past sixteen rotations");
        QVERIFY2(decryptsAt(20, QByteArray(32, char('a' + 20))),
                 "media at key index 20 did not decrypt");
        f.stableKey(member.userId, member.deviceId, member.memberInstance,
                    255, QByteArray(32, 'z'));
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 22);
        QVERIFY2(cryptor->hasKey(255),
                 "key index 255 was not retained at the top of the ring");
        QVERIFY2(decryptsAt(255, QByteArray(32, 'z')),
                 "media at key index 255 did not decrypt");
    }

    void losingStableAuthenticationRefusesNewKeys()
    {
        KeyedCall f;
        RtcParticipant member;
        member.userId = QStringLiteral("@stable:x");
        member.deviceId = QStringLiteral("SDEV");
        member.wireFormat = QStringLiteral("session");
        member.protocol = QStringLiteral("stable4143");
        member.memberInstance = QStringLiteral("member-1");
        member.rtcIdentity = QStringLiteral("member-1");
        member.authenticatedDevice = QStringLiteral("SDEV");
        member.authenticated = true;
        member.intent = QStringLiteral("audio");
        member.membershipEventId = QStringLiteral("$stable-member");
        RtcSessionData session;
        session.roomId = f.room;
        session.source = QStringLiteral("server");
        session.participants = {member};
        f.rtc.refresh(f.room);
        f.deliverSession(session);
        f.stableKey(member.userId, member.deviceId, member.memberInstance, 0,
                    QByteArray(32, 's'));
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 1);

        RtcParticipant unresolved = member;
        unresolved.deviceId.clear();
        unresolved.authenticatedDevice.clear();
        unresolved.authenticated = false;
        RtcSessionData lost;
        lost.roomId = f.room;
        lost.source = QStringLiteral("server");
        lost.participants = {unresolved};
        f.rtc.refresh(f.room);
        f.deliverSession(lost);
        f.stableKey(member.userId, member.deviceId, member.memberInstance, 1,
                    QByteArray(32, 't'));
        QCOMPARE(f.call.inboundKeyInstallsForTest(), 1);
        const QString ring = member.userId + QChar(0x1f) + member.deviceId
            + QChar(0x1f) + QStringLiteral("stable") + QChar(0x1f)
            + QStringLiteral("m.call#room") + QChar(0x1f)
            + member.memberInstance;
        QVERIFY2(!f.engine.recvCryptorFor(ring)->hasKey(1),
                 "a key arrived after the member lost authentication");
    }

    void aSoftwareShareDeclaresAPlainTrackBeforeItsOffer()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(client.calls.contains(QStringLiteral("offer")),
                                 10000);
        QCOMPARE(client.calls.size() >= 2, true);
        QVERIFY2(client.calls.first().startsWith(QLatin1String("add:")),
                 qPrintable(client.calls.join(QLatin1Char(' '))));
        engine.stop();
    }

    void aBackedUpShareDeclaresBothCodecsBeforeItsOffer()
    {
        if (!standInAvailable())
            QSKIP("no software H.264 encoder to stand in for the hardware");
        useHardware(true);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(client.calls.contains(QStringLiteral("offer")),
                                 10000);
        const QString first = client.calls.first();
        QVERIFY2(first.startsWith(QLatin1String("backup:"))
                     && first.endsWith(QLatin1String("-vp8")),
                 qPrintable(client.calls.join(QLatin1Char(' '))));
        for (const QString &entry : client.calls)
            QVERIFY2(!entry.startsWith(QLatin1String("add:")), qPrintable(entry));
        engine.stop();
    }

    void aPausedBackupShareClosesItsBackupGateAtPublication()
    {
        if (!standInAvailable())
            QSKIP("no software H.264 encoder to stand in for the hardware");
        useHardware(true);
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        engine.start();
        QList<bool> backupGates;
        QObject::connect(&engine, &SfuMediaEngine::shareTrackReady, &engine,
            [&](const QString &, const QString &backupCid) {
                if (!backupCid.isEmpty())
                    backupGates.append(
                        engine.shareBackupVideoGateClosedForTest());
            });
        engine.setScreenShareVideoPaused(true);
        engine.publishVideo(QStringLiteral("cid-paused-backup"), true, 0, -1,
                            0x1234, {}, std::nullopt);
        QVERIFY2(!backupGates.isEmpty(), "no backup was published");
        for (bool closed : std::as_const(backupGates))
            QVERIFY2(closed,
                     "the paused backup reached its encoder with the gate open");
        engine.stop();
    }

    void aClosedSourceNoticeIsWithdrawnByTheNextShareOrAStop_data()
    {
        QTest::addColumn<bool>("byStop");
        QTest::newRow("next share") << false;
        QTest::newRow("stop") << true;
    }

    // Only a call's first share is declared to the mock SFU, so each row is a fresh call.
    void aClosedSourceNoticeIsWithdrawnByTheNextShareOrAStop()
    {
        QFETCH(bool, byStop);
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QSignalSpy notices(&call, &SfuCallController::callFailed);
        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        QVERIFY2(client.calls.first().startsWith(QLatin1String("add:")),
                 qPrintable(client.calls.join(QLatin1Char(' '))));
        Q_EMIT engine.publishFailed(client.calls.first().mid(4),
                                    QStringLiteral("screen_share_source_closed"));
        QVERIFY(!call.screenSharing());
        QCOMPARE(notices.size(), 1);
        QVERIFY(!notices.first().first().toString().isEmpty());

        notices.clear();
        if (byStop)
            call.stopScreenShare();
        else
            QVERIFY(call.startScreenShare(0));
        QVERIFY(!notices.isEmpty());
        QCOMPARE(notices.first().first().toString(), QString());
        engine.stop();
    }

    void aShareWhoseSourceDiesEndsWithANotice()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QSignalSpy notices(&call, &SfuCallController::callFailed);
        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        const QString cid = client.calls.first().mid(4);
        GstElement *bin = engine.publishedBinForTest(cid);
        QVERIFY(bin);
        GstElement *source = gst_bin_get_by_name(GST_BIN(bin), "capsrc");
        QVERIFY(source);
        GstPad *pad = gst_element_get_static_pad(source, "src");
        QVERIFY(pad);
        std::atomic<int> frames{0};
        const gulong probe = gst_pad_add_probe(
            pad, GST_PAD_PROBE_TYPE_BUFFER,
            [](GstPad *, GstPadProbeInfo *, gpointer data) {
                ++*static_cast<std::atomic<int> *>(data);
                return GST_PAD_PROBE_OK;
            },
            &frames, nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(frames.load() > 0, 10000);
        gst_pad_remove_probe(pad, probe);
        gst_object_unref(pad);

        GError *error = g_error_new_literal(GST_RESOURCE_ERROR,
                                            GST_RESOURCE_ERROR_FAILED,
                                            "stream error: target not found");
        gst_element_post_message(
            source, gst_message_new_error(GST_OBJECT(source), error, nullptr));
        g_error_free(error);
        gst_object_unref(source);

        QTRY_VERIFY_WITH_TIMEOUT(!call.screenSharing(), 5000);
        QVERIFY2(!engine.hasPublishedBinForTest(cid),
                 "the dead share's bin is still published, so its keep-alive "
                 "keeps re-sending the last picture");
        QCOMPARE(notices.size(), 1);
        QCOMPARE(notices.first().first().toString(),
                 QStringLiteral("Screen sharing stopped: what you were "
                                "sharing is no longer available."));
        engine.stop();
    }

    void aChosenShareSourceKeepsItsNameForTheTile_data()
    {
        QTest::addColumn<QString>("application");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<QString>("end");
        QTest::newRow("window with an app")
            << QStringLiteral("LibreOffice")
            << QStringLiteral("LibreOffice — Quarterly plan")
            << QStringLiteral("stop");
        QTest::newRow("window without an app")
            << QString()
            << QStringLiteral("Quarterly plan")
            << QStringLiteral("stop");
        QTest::newRow("source dies")
            << QStringLiteral("LibreOffice")
            << QStringLiteral("LibreOffice — Quarterly plan")
            << QStringLiteral("lost");
    }

    void aChosenShareSourceKeepsItsNameForTheTile()
    {
        QFETCH(QString, application);
        QFETCH(QString, expected);
        QFETCH(QString, end);
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        const QVariantMap source{
            { QStringLiteral("index"), -1 },
            { QStringLiteral("windowHandle"), quint64(0x51) },
            { QStringLiteral("name"), QStringLiteral("Quarterly plan") },
            { QStringLiteral("application"), application },
            { QStringLiteral("geometry"), QStringLiteral("1280 x 720") },
        };
        QVERIFY2(QMetaObject::invokeMethod(
                     &call, "setScreenShareSourcesForTest",
                     Q_ARG(QVariantList, QVariantList{ source })),
                 "the controller cannot be handed the source the user chose");
        QVERIFY(QMetaObject::invokeMethod(&call, "chooseScreenShareSource",
                                          Q_ARG(int, 0)));
        QTRY_VERIFY_WITH_TIMEOUT(call.screenSharing(), 5000);
        QCOMPARE(call.property("screenShareSourceLabel").toString(), expected);

        if (end == QLatin1String("stop")) {
            call.stopScreenShare();
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
            Q_EMIT engine.publishFailed(
                client.calls.first().mid(4),
                QStringLiteral("screen_share_source_closed"));
            QTRY_VERIFY_WITH_TIMEOUT(!call.screenSharing(), 5000);
        }
        QCOMPARE(call.property("screenShareSourceLabel").toString(),
                 QString());
        engine.stop();
    }

    void theShareSoundLabelFollowsTheLiveTrack()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QVERIFY(call.startScreenShare(0));
        if (call.shareAudioCidForTest().isEmpty())
            call.setShareAudioCidForTest(QStringLiteral("share-audio"));
        QVERIFY2(call.metaObject()->indexOfProperty("shareAudioLive") >= 0,
                 "the tile cannot tell whether share sound is actually live");
        QVERIFY(call.screenSharing());
        QCOMPARE(call.property("shareAudioLive").toBool(), false);

        Q_EMIT engine.shareAudioReport(true, false, false, {}, {}, false);
        QCOMPARE(call.property("shareAudioLive").toBool(), true);
        call.setShareAudioMuted(true);
        QCOMPARE(call.property("shareAudioLive").toBool(), false);
        call.setShareAudioMuted(false);
        QCOMPARE(call.property("shareAudioLive").toBool(), true);

        Q_EMIT engine.failed(QStringLiteral("share_audio_failed"));
        QVERIFY2(call.screenSharing(),
                 "losing the optional share sound ended the whole share");
        QCOMPARE(call.property("shareAudioLive").toBool(), false);
        engine.stop();
    }

    void aCameraWhoseSourceDiesEndsWithANotice()
    {
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QSignalSpy notices(&call, &SfuCallController::callFailed);
        call.setCameraOn(true);
        QVERIFY(call.cameraOn());
        QCOMPARE(client.cameras.size(), 1);
        const QString cid = client.cameras.first();
        GstElement *bin = engine.publishedBinForTest(cid);
        QVERIFY(bin);
        GstElement *source = gst_bin_get_by_name(GST_BIN(bin), "capsrc");
        QVERIFY(source);
        GstPad *pad = gst_element_get_static_pad(source, "src");
        QVERIFY(pad);
        std::atomic<int> frames{0};
        const gulong probe = gst_pad_add_probe(
            pad, GST_PAD_PROBE_TYPE_BUFFER,
            [](GstPad *, GstPadProbeInfo *, gpointer data) {
                ++*static_cast<std::atomic<int> *>(data);
                return GST_PAD_PROBE_OK;
            },
            &frames, nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(frames.load() > 0, 10000);
        gst_pad_remove_probe(pad, probe);
        gst_object_unref(pad);
        QVERIFY(call.cameraOn());
        notices.clear();

        GError *error = g_error_new_literal(GST_RESOURCE_ERROR,
                                            GST_RESOURCE_ERROR_READ,
                                            "Could not read from resource.");
        gst_element_post_message(
            source, gst_message_new_error(GST_OBJECT(source), error, nullptr));
        g_error_free(error);
        gst_object_unref(source);

        QTRY_VERIFY_WITH_TIMEOUT(!call.cameraOn(), 5000);
        QVERIFY2(!engine.hasPublishedBinForTest(cid),
                 "the dead camera's bin is still published on its last frame");
        QCOMPARE(notices.size(), 1);
        QCOMPARE(notices.first().first().toString(),
                 QStringLiteral("Your camera stopped."));
        engine.stop();
    }

    // Runs under the test bus, where no portal answers, so the request stays pending.
    void aSecondShareClickWhileStartingCancelsTheStart()
    {
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        ScreenCastPortal portal;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setScreenCastPortal(&portal);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QSignalSpy changed(&call, &SfuCallController::mediaStateChanged);

        call.requestScreenShare();
        QVERIFY2(portal.busy(), "the test bus failed the request at once");
        QVERIFY(call.property("screenShareStarting").toBool());
        QVERIFY(changed.size() > 0);

        changed.clear();
        call.requestScreenShare();
        QVERIFY2(!portal.busy(), "a second click left the start pending");
        QVERIFY(!call.property("screenShareStarting").toBool());
        QVERIFY(changed.size() > 0);

        call.requestScreenShare();
        QVERIFY(portal.busy());
        call.stopScreenShare();
        QVERIFY2(!portal.busy(), "stop left the start pending");
        QVERIFY(!call.screenSharing());
        engine.stop();
    }

    void aStopAfterAFailedStartIsNotSilent()
    {
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        ScreenCastPortal portal;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setScreenCastPortal(&portal);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        QSignalSpy changed(&call, &SfuCallController::mediaStateChanged);

        Q_EMIT portal.failed(QStringLiteral("session_refused"));
        QVERIFY2(changed.size() > 0,
                 "a failed start never told the share button to refresh");

        changed.clear();
        QTest::ignoreMessage(QtInfoMsg,
                             "screen share stop: nothing is being shared");
        call.stopScreenShare();
        QVERIFY2(changed.size() > 0,
                 "a stop with nothing to stop left the button as it was");
        engine.stop();
    }

    // A failure inside publishVideo() must not re-enter startScreenShare().
    void aBackupThatCannotStartDeclaresNothingAndEndsTheShareAfterwards()
    {
        if (!standInAvailable())
            QSKIP("no software H.264 encoder to stand in for the hardware");
        useHardware(true);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();
        engine.failNextShareBackupForTest();
        QVERIFY(call.startScreenShare(0));
        QVERIFY2(call.screenSharing(),
                 "the failure was handled inside startScreenShare()");
        QTRY_VERIFY_WITH_TIMEOUT(!call.screenSharing(), 5000);
        QVERIFY(client.calls.isEmpty());
        QVERIFY(SfuMediaEngine::shareHardwareEncoderFailedForTest());

        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(client.calls.contains(QStringLiteral("offer")),
                                 10000);
        QVERIFY2(client.calls.first().startsWith(QLatin1String("add:")),
                 qPrintable(client.calls.join(QLatin1Char(' '))));
        engine.stop();
    }

    void aPortalShareReportsTheNegotiatedPointerAndBoundary_data()
    {
        QTest::addColumn<uint>("cursorMode");
        QTest::addColumn<uint>("sourceType");
        QTest::addColumn<bool>("pointer");
        QTest::addColumn<QString>("boundary");
        QTest::newRow("embedded monitor")
            << uint(ScreenCastPortal::EmbeddedCursor)
            << uint(ScreenCastPortal::Monitor) << true
            << QStringLiteral("display");
        QTest::newRow("hidden window")
            << uint(ScreenCastPortal::HiddenCursor)
            << uint(ScreenCastPortal::Window) << false
            << QStringLiteral("window");
        QTest::newRow("metadata monitor")
            << uint(ScreenCastPortal::MetadataCursor)
            << uint(ScreenCastPortal::Monitor) << false
            << QStringLiteral("display");
        QTest::newRow("unknown source")
            << uint(ScreenCastPortal::EmbeddedCursor) << 0u << true
            << QString();
    }

    void aPortalShareReportsTheNegotiatedPointerAndBoundary()
    {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        QSKIP("these expectations describe the Linux ScreenCast portal lane");
#endif
        QFETCH(uint, cursorMode);
        QFETCH(uint, sourceType);
        QFETCH(bool, pointer);
        QFETCH(QString, boundary);
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        ScreenCastPortal portal;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setScreenCastPortal(&portal);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(!call.screenSharePointerVisible());
        QVERIFY(call.screenShareBoundary().isEmpty());
        portal.setNegotiatedForTest(cursorMode, sourceType);
        Q_EMIT portal.ready(0, -1, std::nullopt);
        QVERIFY(call.screenSharing());
        QCOMPARE(call.screenSharePointerVisible(), pointer);
        QCOMPARE(call.screenShareBoundary(), boundary);

        call.stopScreenShare();
        QVERIFY(!call.screenSharePointerVisible());
        QVERIFY(call.screenShareBoundary().isEmpty());
        engine.stop();
    }

    void aDirectDisplayShareSaysThePointerIsInThePicture()
    {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        QSKIP("the display-rectangle capture is the X11 lane");
#else
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(call.startScreenShare(0, -1, 0, QRect(10, 20, 640, 480)));
        QVERIFY(call.screenSharePointerVisible());
        QCOMPARE(call.screenShareBoundary(), QStringLiteral("display"));
        call.stopScreenShare();

        QVERIFY(call.startScreenShare(-1, -1, 0x1234, {}));
        QVERIFY2(!call.screenSharePointerVisible(),
                 "a window capture has no pointer in it");
        QCOMPARE(call.screenShareBoundary(), QStringLiteral("window"));
        call.stopScreenShare();
        QVERIFY(!call.screenSharePointerVisible());
        engine.stop();
#endif
    }

    void aPauseMutesThePublishedShotAndResumeUnmutes()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        const QString cid = client.calls.first().mid(4);
        Q_EMIT client.sfuTrackPublished(cid, QStringLiteral("TR_SCREEN"));

        QSignalSpy changed(&call, &SfuCallController::mediaStateChanged);
        call.setScreenSharePaused(true);
        QVERIFY(call.screenSharePaused());
        QVERIFY(changed.size() > 0);
        QVERIFY2(!client.mutes.isEmpty(),
                 "pause did not reach the published screen track");
        QCOMPARE(client.mutes.last(),
                 qMakePair(QStringLiteral("TR_SCREEN"), true));

        call.setScreenSharePaused(false);
        QVERIFY(!call.screenSharePaused());
        QCOMPARE(client.mutes.last(),
                 qMakePair(QStringLiteral("TR_SCREEN"), false));

        call.setScreenSharePaused(true);
        call.stopScreenShare();
        QVERIFY(!call.screenSharePaused());
        engine.stop();
    }

    void aPauseBeforeTheTrackIsPublishedStillSilencesIt()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        const QString cid = client.calls.first().mid(4);
        call.setScreenSharePaused(true);
        QVERIFY(client.mutes.isEmpty());
        Q_EMIT client.sfuTrackPublished(cid, QStringLiteral("TR_SCREEN"));
        QVERIFY2(!client.mutes.isEmpty(),
                 "a pause taken before the track existed never reached it");
        QCOMPARE(client.mutes.last(),
                 qMakePair(QStringLiteral("TR_SCREEN"), true));
        call.stopScreenShare();
        engine.stop();
    }

    void aPauseClosesTheLocalVideoGateAndResumeOpensIt()
    {
        useHardware(false);
        DeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(call.startScreenShare(0));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        QVERIFY(!engine.shareVideoGateClosedForTest());
        call.setScreenSharePaused(true);
        QVERIFY2(engine.shareVideoGateClosedForTest(),
                 "paused screen pixels were still reaching the encoder");
        call.setScreenSharePaused(false);
        QVERIFY2(!engine.shareVideoGateClosedForTest(),
                 "resume left the local video gate closed");
        call.stopScreenShare();
        QVERIFY(!engine.shareVideoGateClosedForTest());
        engine.stop();
    }

    void aPausedShareStaysPausedAcrossAReusableSourceReconnect()
    {
        useHardware(false);
        ReconnectingDeclaringClient client;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        call.setClient(&client);
        call.setMediaEngine(&engine);
        call.setShareAudioSupportedForTest(true);
        call.setShareAudioEnabled(true);
        call.setReconnectTimingForTest(1, 5000, 20000);
        call.beginMembershipPublishForTest(QStringLiteral("!reconnect:x"),
                                           QStringLiteral("https://sfu:x"));
        call.setCallStateForTest(SfuCallController::State::Connected);
        engine.start();

        QVERIFY(call.startScreenShare(-1, -1, 0x1234, {}));
        QTRY_VERIFY_WITH_TIMEOUT(!client.calls.isEmpty(), 10000);
        call.setScreenSharePaused(true);
        QVERIFY(call.screenSharePaused());
        QVERIFY(engine.shareVideoGateClosedForTest());

        QList<bool> gatesAtPublication;
        QList<bool> pausedSeenByUi;
        bool observe = false;
        QObject::connect(&engine, &SfuMediaEngine::shareTrackReady, &call,
            [&](const QString &, const QString &) {
                if (observe)
                    gatesAtPublication.append(
                        engine.shareVideoGateClosedForTest());
            });
        QObject::connect(&call, &SfuCallController::mediaStateChanged, &engine,
            [&] {
                if (observe)
                    pausedSeenByUi.append(call.screenSharePaused());
            });
        QList<bool> audioMutedSeen;
        bool observeAudio = false;
        QObject::connect(&call, &SfuCallController::shareAudioStatusChanged,
            &engine, [&] {
                if (observeAudio)
                    audioMutedSeen.append(engine.shareAudioMuted());
            });
        observe = true;
        Q_EMIT client.sfuStateChanged(QStringLiteral("reconnecting"),
                                      QStringLiteral("server_leave"));
        QCOMPARE(call.state(), SfuCallController::State::Reconnecting);
        QTRY_COMPARE(client.connectCalls, 1);
        observeAudio = true;
        Q_EMIT client.sfuStateChanged(QStringLiteral("signalling"), QString());
        Q_EMIT client.sfuJoined(QStringLiteral("me"), {}, {}, QByteArray());

        QVERIFY2(call.screenSharing(), "the reusable share was not republished");
        QVERIFY2(!call.shareAudioCidForTest().isEmpty(),
                 "the republished share did not restart its share audio");
        QVERIFY2(!audioMutedSeen.isEmpty(),
                 "no share-audio status was observed during the republish");
        for (bool muted : std::as_const(audioMutedSeen))
            QVERIFY2(muted,
                     "republished share audio started audible while paused");
        QVERIFY(engine.shareAudioMuted());
        QVERIFY2(!gatesAtPublication.isEmpty(),
                 "the share was never published after the reconnect");
        for (bool closed : std::as_const(gatesAtPublication))
            QVERIFY2(closed,
                     "the republished share reached its encoder with the gate "
                     "open");
        QVERIFY2(!pausedSeenByUi.isEmpty(),
                 "the UI was not told about the republished share");
        QVERIFY2(!pausedSeenByUi.contains(false),
                 "the UI was told the share resumed while it was still paused");
        QVERIFY2(call.screenSharePaused(),
                 "a paused share started sending again after the reconnect");
        QVERIFY2(engine.shareVideoGateClosedForTest(),
                 "the republished share's local video gate was left open");

        call.setScreenSharePaused(false);
        QVERIFY(!call.screenSharePaused());
        QVERIFY(!engine.shareVideoGateClosedForTest());
        QVERIFY(!engine.shareAudioMuted());
        call.stopScreenShare();
        engine.stop();
    }

    void sequentialSendersPastTheRingCapStillGetTheirKeys()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(0);
        auto *subscriber = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(1, subscriber);
        const QString a = QStringLiteral("@a:x");
        const QString aDev = QStringLiteral("ADEV");
        f.members({{a, aDev}});
        f.key(a, aDev, 0);
        f.call.ingestParticipantsForTest({sfuRow(a + QStringLiteral(":ADEV"),
                                                 QStringLiteral("PA_A"))});

        for (int i = 0; i < 80; ++i) {
            const QString user = QStringLiteral("@u%1:x").arg(i);
            const QString dev = QStringLiteral("D%1").arg(i);
            const QString identity = user + QLatin1Char(':') + dev;
            f.members({{a, aDev}, {user, dev}});
            f.call.ingestParticipantsForTest(
                {sfuRow(identity, QStringLiteral("PA_%1").arg(i))});
            f.call.ingestSubscriberParticipantsForTest(
                1, {sfuRow(identity, QStringLiteral("PB_%1").arg(i))});
            f.key(user, dev, 0);
            QVERIFY2(f.engine.recvCryptorFor(QStringLiteral("PA_%1").arg(i))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("sender %1 of a long call has "
                                               "no key").arg(i)));
            QVERIFY2(subscriber->recvCryptorFor(QStringLiteral("PB_%1").arg(i))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("sender %1 has no key on the "
                                               "second SFU").arg(i)));
            f.call.ingestParticipantsForTest(
                {sfuRow(identity, QStringLiteral("PA_%1").arg(i), true)});
            f.call.ingestSubscriberParticipantsForTest(
                1, {sfuRow(identity, QStringLiteral("PB_%1").arg(i), true)});
            f.members({{a, aDev}});
        }

        QVERIFY2(f.engine.recvCryptorFor(QStringLiteral("PA_A"))->hasKey(0),
                 "the sender present all along lost its key to a pruning");
        f.key(a, aDev, 1);
        QVERIFY(f.engine.recvCryptorFor(QStringLiteral("PA_A"))->hasKey(1));
        QVERIFY(subscriber->recvCryptorFor(ringOf(a, aDev))->hasKey(1));
        QVERIFY2(f.engine.receiveNameCountForTest() <= 2 * 64 + 4,
                 qPrintable(QString::number(f.engine.receiveNameCountForTest())));
        QVERIFY2(subscriber->receiveNameCountForTest() <= 2 * 64 + 4,
                 qPrintable(QString::number(
                     subscriber->receiveNameCountForTest())));
    }

    void aRecentKeyIsNotRetiredToAdmitAStranger()
    {
        KeyedCall f;
        const QString a = QStringLiteral("@a:x");
        f.members({{a, QStringLiteral("ADEV")}});
        f.key(a, QStringLiteral("ADEV"), 0);
        const QString early = QStringLiteral("@early:x");
        f.key(early, QStringLiteral("E"), 0);
        for (int i = 0; i < 62; ++i)
            f.key(QStringLiteral("@s%1:x").arg(i), QStringLiteral("S"), 0);
        const QString stranger = QStringLiteral("@late:x");
        f.members({{a, QStringLiteral("ADEV")},
                   {early, QStringLiteral("E")},
                   {stranger, QStringLiteral("L")}});

        f.key(stranger, QStringLiteral("L"), 0);
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(stranger, QStringLiteral("L")))
                      ->hasKey(0),
                 "a key from inside the grace period was retired for a "
                 "stranger");
        QVERIFY(f.engine.recvCryptorFor(ringOf(early, QStringLiteral("E")))
                    ->hasKey(0));
        QVERIFY(f.engine.recvCryptorFor(QStringLiteral("@s0:x") + QChar(0x1f)
                                        + QStringLiteral("S"))->hasKey(0));

        f.call.setInboundRingGraceMsForTest(0);
        f.key(stranger, QStringLiteral("L"), 0);
        QVERIFY2(f.engine.recvCryptorFor(ringOf(stranger, QStringLiteral("L")))
                     ->hasKey(0),
                 "departed senders' rings were never retired");
        QVERIFY(f.engine.recvCryptorFor(ringOf(a, QStringLiteral("ADEV")))
                    ->hasKey(0));
        QVERIFY2(f.engine.recvCryptorFor(ringOf(early, QStringLiteral("E")))
                     ->hasKey(0),
                 "a key that arrived before its membership was retired");
    }

    void aMembershipGapKeepsASenderStillPresentInTheSfu()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString anchorDev = QStringLiteral("ADEV");
        const QString target = QStringLiteral("@gap:x");
        const QString targetDev = QStringLiteral("GDEV");
        const QString targetRing = ringOf(target, targetDev);
        const QString targetSid = QStringLiteral("PA_gap");
        const QList<QPair<QString, QString>> live{
            {anchor, anchorDev},
            {QStringLiteral("@new:x"), QStringLiteral("NEW")},
            {QStringLiteral("@new2:x"), QStringLiteral("NEW2")}};

        f.members(live);
        const int readsBeforeGap = f.client.reads;
        f.key(target, targetDev, 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(target + QLatin1Char(':') + targetDev, targetSid)});
        QCOMPARE(f.client.reads, readsBeforeGap + 1);
        // The reread comes back without the sender: the gap stays unresolved.
        f.deliverMembers(live);

        f.fillerKeys(kRingBudget - 1, QStringLiteral("gapfill"));
        QCOMPARE(f.client.reads, readsBeforeGap + 1);

        f.call.setInboundRingGraceMsForTest(0);
        f.rtc.setServerReadCooldownMsForTest(0);
        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);

        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a transient membership gap retired a sender still in the "
                 "SFU");
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(
                      QStringLiteral("@gapfill0:x"), QStringLiteral("gapfillD0")))
                      ->hasKey(0),
                 "a departed filler ring was not retired to free the budget");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@new:x"),
                                               QStringLiteral("NEW")))
                    ->hasKey(0));
        QCOMPARE(f.client.reads, readsBeforeGap + 1);

        // Fill the budget again; the unresolved gap requests no second reread.
        f.call.setInboundRingGraceMsForTest(60000);
        f.fillerKeys(kRingBudget - 2, QStringLiteral("gapfillb"));
        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@new2:x"), QStringLiteral("NEW2"), 0);
        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "the second prune retired the sender still in the SFU");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@new2:x"),
                                               QStringLiteral("NEW2")))
                    ->hasKey(0));
        QCOMPARE(f.client.reads, readsBeforeGap + 1);
    }

    void aLiveButIncompleteSnapshotDoesNotProveAbsence()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(0);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString target = QStringLiteral("@held:x");
        const QString targetDev = QStringLiteral("HDEV");
        f.source = QStringLiteral("store-fallback");
        f.members({{anchor, QStringLiteral("ADEV")}});
        f.key(target, targetDev, 0);
        f.fillerKeys(kRingBudget - 1, QStringLiteral("held"));
        const int reads = f.client.reads;

        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);

        QVERIFY2(f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0),
                 "an incomplete membership snapshot was read as absence");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@held0:x"),
                                               QStringLiteral("heldD0")))
                    ->hasKey(0));
        QVERIFY(!f.engine.recvCryptorFor(ringOf(QStringLiteral("@new:x"),
                                                QStringLiteral("NEW")))
                     ->hasKey(0));
        QCOMPARE(f.client.reads, reads);
    }

    void aSubscriberOnlySenderSurvivesAFullMergedList()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        f.rtc.setServerReadCooldownMsForTest(0);
        const QString target = QStringLiteral("@sub:x");
        const QString targetDev = QStringLiteral("SUBDEV");
        const QString targetIdentity = target + QLatin1Char(':') + targetDev;
        const QString targetRing = ringOf(target, targetDev);
        QList<QPair<QString, QString>> full;
        QVariantList publisherRows;
        for (int i = 0; i < kRingBudget; ++i) {
            const QString user = QStringLiteral("@full%1:x").arg(i);
            const QString dev = QStringLiteral("F%1").arg(i);
            full.append({user, dev});
            publisherRows.append(sfuRow(
                user + QLatin1Char(':') + dev,
                QStringLiteral("PA_full%1").arg(i)));
        }
        QList<QPair<QString, QString>> withTarget = full;
        withTarget.append({target, targetDev});
        f.members(withTarget);
        f.call.ingestParticipantsForTest(publisherRows);
        f.call.ingestSubscriberParticipantsForTest(
            1, {sfuRow(targetIdentity, QStringLiteral("PB_sub"))});
        auto *subscriber = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(1, subscriber);
        f.key(target, targetDev, 0);
        QVERIFY(subscriber->recvCryptorFor(QStringLiteral("PB_sub"))
                    ->hasKey(0));

        // Membership drops the sender, but its subscriber SFU row is still
        // there and the merged list is full of publisher rows.
        f.rtc.refresh(f.room);
        const quint64 op = f.client.lastSessionOp;
        f.call.setInboundRingGraceMsForTest(0);
        const int readsBeforeAnswer = f.client.reads;
        f.deliverMembersAt(op, full);
        QCOMPARE(f.client.reads, readsBeforeAnswer + 1);

        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a sender missing only from a full merged list lost its ring");
        QVERIFY2(subscriber->recvCryptorFor(QStringLiteral("PB_sub"))
                     ->hasKey(0),
                 "a subscriber-only sender's stream alias was dropped");

        // Force a capacity prune: departed fillers are retired, but the
        // sender still on the subscriber connection keeps its ring.
        f.call.setInboundRingGraceMsForTest(60000);
        f.fillerKeys(kRingBudget - 1, QStringLiteral("subfill"));
        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);
        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "the capacity prune retired a sender still in the SFU");
        QCOMPARE(f.client.reads, readsBeforeAnswer + 1);

        // The unresolved gap must not queue another reread.
        f.rtc.setServerReadCooldownMsForTest(0);
        f.call.ingestSubscriberParticipantsForTest(
            1, {sfuRow(targetIdentity, QStringLiteral("PB_sub2"))});
        QCOMPARE(f.client.reads, readsBeforeAnswer + 1);
        QVERIFY2(subscriber->recvCryptorFor(QStringLiteral("PB_sub2"))
                     ->hasKey(0),
                 "the retained ring did not follow the stream's new sid");
    }

    void aTruncatedMembershipReadDoesNotProveAbsence_data()
    {
        QTest::addColumn<int>("rawEvents");
        QTest::addColumn<int>("fillerMembers");
        QTest::addColumn<bool>("rawCapped");
        QTest::newRow("raw-event-cap") << kRustRawMembershipCap << 1 << false;
        QTest::newRow("member-cap") << 0 << kRustMemberCap << false;
        QTest::newRow("cap-before-deduplication") << 2 << 1 << true;
    }

    void aTruncatedMembershipReadDoesNotProveAbsence()
    {
        QFETCH(int, rawEvents);
        QFETCH(int, fillerMembers);
        QFETCH(bool, rawCapped);
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        const QString target = QStringLiteral("@trunc:x");
        const QString targetDev = QStringLiteral("TDEV");
        const QString targetRing = ringOf(target, targetDev);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString anchorDev = QStringLiteral("ADEV");

        f.members({{target, targetDev}, {anchor, anchorDev}});
        f.key(target, targetDev, 0);

        QList<QPair<QString, QString>> truncatedMembers{
            {anchor, anchorDev}};
        for (int i = 0; i < fillerMembers; ++i) {
            truncatedMembers.append(
                {QStringLiteral("@fill%1:x").arg(i),
                 QStringLiteral("FD%1").arg(i)});
        }
        RtcSessionData truncated = f.membersSession(truncatedMembers);
        truncated.rawMembershipEvents = rawEvents;
        truncated.rawMembershipCapped = rawCapped;
        f.rtc.refresh(f.room);
        f.call.setInboundRingGraceMsForTest(0);
        f.deliverSession(truncated);
        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a truncated normal-source read proved the sender departed");

        // A complete read can still retire a genuinely absent ring.
        f.rtc.refresh(f.room);
        f.deliverSession(f.membersSession(
            {{anchor, anchorDev},
             {QStringLiteral("@later:x"), QStringLiteral("LDEV")}}));
        QVERIFY2(!f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a complete read did not retire the departed sender");
    }

    void aConfirmedDepartureIsRetiredOnlyAfterTheGrace()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString target = QStringLiteral("@gone:x");
        const QString targetDev = QStringLiteral("GDEV");
        const QString targetIdentity = target + QLatin1Char(':') + targetDev;
        const QString targetSid = QStringLiteral("PA_gone");
        const QList<QPair<QString, QString>> live{
            {anchor, QStringLiteral("ADEV")},
            {QStringLiteral("@new2:x"), QStringLiteral("NEW2")},
            {QStringLiteral("@newh:x"), QStringLiteral("NEWH")}};
        f.members(live);
        f.key(target, targetDev, 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(targetIdentity, targetSid)});
        f.deliverMembers(live);
        f.fillerKeys(kRingBudget - 1, QStringLiteral("gone"));

        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);
        QVERIFY2(f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0),
                 "the grace period was not honoured");
        QVERIFY(!f.engine.recvCryptorFor(ringOf(QStringLiteral("@new:x"),
                                                QStringLiteral("NEW")))
                     ->hasKey(0));

        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@new2:x"), QStringLiteral("NEW2"), 0);
        QVERIFY2(f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0),
                 "grace expiry retired a sender still in the SFU");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@new2:x"),
                                               QStringLiteral("NEW2")))
                    ->hasKey(0));

        f.call.setInboundRingGraceMsForTest(60000);
        f.call.ingestParticipantsForTest(
            {sfuRow(targetIdentity, targetSid, true)});
        f.fillerKeys(kRingBudget - 2, QStringLiteral("goneb"));
        f.key(QStringLiteral("@newg:x"), QStringLiteral("NEWG"), 0);
        QVERIFY2(f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0),
                 "the grace period after departure was not honoured");
        QVERIFY(!f.engine.recvCryptorFor(ringOf(QStringLiteral("@newg:x"),
                                                QStringLiteral("NEWG")))
                     ->hasKey(0));

        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@newh:x"), QStringLiteral("NEWH"), 0);
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0),
                 "a demonstrably departed ring was retained forever");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@newh:x"),
                                               QStringLiteral("NEWH")))
                    ->hasKey(0));
    }

    void aConfirmedDepartureRetiresWithoutPressure()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(80);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString anchorDev = QStringLiteral("ADEV");
        const QString gone = QStringLiteral("@gone:x");
        const QString goneDev = QStringLiteral("GDEV");
        const QString goneRing = ringOf(gone, goneDev);
        const QString anchorRing = ringOf(anchor, anchorDev);

        f.members({{anchor, anchorDev}});
        f.key(anchor, anchorDev, 1);
        f.key(gone, goneDev, 0);
        auto *receiver = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(9, receiver);
        QVERIFY(receiver->recvCryptorFor(goneRing)->hasKey(0));
        QVERIFY(receiver->recvCryptorFor(anchorRing)->hasKey(1));

        // No further sender arrives; the grace wake retires only the departed
        // ring and removes it from the receiver already attached.
        QTRY_VERIFY_WITH_TIMEOUT(
            !receiver->recvCryptorFor(goneRing)->hasKey(0), 2000);
        QVERIFY(receiver->recvCryptorFor(anchorRing)->hasKey(1));
        QVERIFY(!f.engine.recvCryptorFor(goneRing)->hasKey(0));

        auto *fresh = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(10, fresh);
        QVERIFY2(!fresh->recvCryptorFor(goneRing)->hasKey(0),
                 "a retired ring was replayed to a new receiver");
        QVERIFY(fresh->recvCryptorFor(anchorRing)->hasKey(1));
    }

    void aFullRingBudgetRefusesAnExtraCurrentSender()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        QList<QPair<QString, QString>> current;
        for (int i = 0; i < kRingBudget; ++i) {
            current.append({QStringLiteral("@cap%1:x").arg(i),
                            QStringLiteral("C%1").arg(i)});
        }
        QList<QPair<QString, QString>> refused;
        for (int i = 0; i < 3; ++i) {
            refused.append({QStringLiteral("@extra%1:x").arg(i),
                            QStringLiteral("X%1").arg(i)});
        }
        auto roster = current;
        roster.append(refused);
        f.members(roster);
        for (const auto &device : std::as_const(current))
            f.key(device.first, device.second, 0);

        QStringList logs;
        g_logSink = &logs;
        QtMessageHandler previous = qInstallMessageHandler(collectLogMessage);
        for (const auto &device : std::as_const(refused))
            f.key(device.first, device.second, 0);
        qInstallMessageHandler(previous);
        g_logSink = nullptr;

        for (const auto &device : std::as_const(current)) {
            QVERIFY2(f.engine.recvCryptorFor(ringOf(device.first,
                                                    device.second))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("a current sender lost its "
                                               "ring: %1")
                                    .arg(device.first)));
        }
        for (const auto &device : std::as_const(refused)) {
            QVERIFY2(!f.engine.recvCryptorFor(ringOf(device.first,
                                                     device.second))
                          ->hasKey(0),
                     qPrintable(QStringLiteral("the 65th current sender was "
                                               "admitted: %1")
                                    .arg(device.first)));
        }
        QVERIFY2(logs.join(QLatin1Char('\n'))
                     .contains(QStringLiteral("category=ring_capacity")),
                 qPrintable(logs.join(QLatin1Char('\n'))));
    }

    void aFullRingBudgetAdmitsAfterAConfirmedDeparture()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        QList<QPair<QString, QString>> current;
        for (int i = 0; i < kRingBudget - 1; ++i) {
            current.append({QStringLiteral("@cap%1:x").arg(i),
                            QStringLiteral("C%1").arg(i)});
        }
        f.members(current);
        for (const auto &device : std::as_const(current))
            f.key(device.first, device.second, 0);

        const QString departed = QStringLiteral("@departed:x");
        const QString departedDev = QStringLiteral("GONE");
        const QString extra = QStringLiteral("@extra:x");
        const QString extraDev = QStringLiteral("X");
        f.key(departed, departedDev, 0);

        auto live = current;
        live.append({extra, extraDev});
        f.members(live);
        f.call.setInboundRingGraceMsForTest(0);
        f.key(extra, extraDev, 0);

        for (const auto &device : std::as_const(current)) {
            QVERIFY2(f.engine.recvCryptorFor(ringOf(device.first,
                                                    device.second))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("a surviving sender lost its "
                                               "ring: %1")
                                    .arg(device.first)));
        }
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(departed, departedDev))
                      ->hasKey(0),
                 "a departed ring was kept while a new sender was refused");
        QVERIFY2(f.engine.recvCryptorFor(ringOf(extra, extraDev))->hasKey(0),
                 "a departed ring did not make room for the new sender");
    }

    void anUnresolvedRingBudgetKeepsRingsUntilAnAuthoritativeLeave()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        QList<QPair<QString, QString>> unresolved;
        for (int i = 0; i < kRingBudget; ++i) {
            unresolved.append({QStringLiteral("@unres%1:x").arg(i),
                               QStringLiteral("U%1").arg(i)});
        }
        for (const auto &device : std::as_const(unresolved))
            f.key(device.first, device.second, 0);

        const QString extra = QStringLiteral("@extra:x");
        const QString extraDev = QStringLiteral("X");
        f.key(extra, extraDev, 0);

        for (const auto &device : std::as_const(unresolved)) {
            QVERIFY2(f.engine.recvCryptorFor(ringOf(device.first,
                                                    device.second))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("an unresolved ring was "
                                               "retired: %1")
                                    .arg(device.first)));
        }
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(extra, extraDev))->hasKey(0),
                 "an unresolved ring was retired for a new sender");

        auto authoritative = unresolved.mid(0, kRingBudget - 1);
        authoritative.append({extra, extraDev});
        f.members(authoritative);
        f.call.setInboundRingGraceMsForTest(0);
        f.key(extra, extraDev, 0);

        for (const auto &device : std::as_const(authoritative)) {
            QVERIFY2(f.engine.recvCryptorFor(ringOf(device.first,
                                                    device.second))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("an authoritative ring was "
                                               "retired: %1")
                                    .arg(device.first)));
        }
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(unresolved.last().first,
                                                 unresolved.last().second))
                      ->hasKey(0),
                 "an authoritatively departed ring was retained forever");
        QVERIFY2(f.engine.recvCryptorFor(ringOf(extra, extraDev))->hasKey(0),
                 "an authoritative leave did not admit the new sender");
    }

    void aSenderWithMissingIdentityMetadataIsNotRetiredForCapacity()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(0);
        const QString held = QStringLiteral("@held:x");
        const QString heldDev = QStringLiteral("HDEV");
        const QString extra = QStringLiteral("@extra:x");
        const QString extraDev = QStringLiteral("X");
        const auto addMember = [&f](RtcSessionData &session,
                                    const QString &user, const QString &device,
                                    const QString &identity) {
            RtcParticipant member;
            member.userId = user;
            member.deviceId = device;
            member.rtcIdentity = identity;
            member.intent = QStringLiteral("audio");
            member.membershipEventId = QStringLiteral("$m") + user + device;
            member.wireFormat = QStringLiteral("session");
            session.participants.append(member);
        };
        RtcSessionData session;
        session.roomId = f.room;
        session.source = QStringLiteral("server");
        addMember(session, held, heldDev, QString());
        QList<QPair<QString, QString>> others;
        for (int i = 0; i < kRingBudget - 1; ++i) {
            const QString user = QStringLiteral("@cap%1:x").arg(i);
            const QString device = QStringLiteral("C%1").arg(i);
            others.append({user, device});
            addMember(session, user, device,
                      user + QLatin1Char(':') + device);
        }
        addMember(session, extra, extraDev,
                  extra + QLatin1Char(':') + extraDev);
        f.rtc.refresh(f.room);
        f.deliverSession(session);

        for (const auto &device : std::as_const(others))
            f.key(device.first, device.second, 0);
        f.key(held, heldDev, 0);
        f.key(extra, extraDev, 0);

        QVERIFY2(f.engine.recvCryptorFor(ringOf(held, heldDev))->hasKey(0),
                 "missing identity metadata was read as a departure");
        for (const auto &device : std::as_const(others)) {
            QVERIFY2(f.engine.recvCryptorFor(ringOf(device.first,
                                                    device.second))
                         ->hasKey(0),
                     qPrintable(QStringLiteral("a current sender lost its "
                                               "ring: %1")
                                    .arg(device.first)));
        }
        QVERIFY2(!f.engine.recvCryptorFor(ringOf(extra, extraDev))->hasKey(0),
                 "a current sender was displaced at capacity");
    }

    void aSubscriberOnlySenderSurvivesCapacityDuringAMembershipGap()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString anchorDev = QStringLiteral("ADEV");
        const QString gap = QStringLiteral("@gap:x");
        const QString gapDev = QStringLiteral("GDEV");
        const QString extra = QStringLiteral("@extra:x");
        const QString extraDev = QStringLiteral("X");
        const QString gapRing = ringOf(gap, gapDev);
        f.members({{anchor, anchorDev}, {extra, extraDev}});

        QVariantList publishers;
        for (int i = 0; i < kRingBudget; ++i) {
            publishers.append(sfuRow(QStringLiteral("@pub%1:x:P%1").arg(i),
                                     QStringLiteral("PA_%1").arg(i)));
        }
        f.call.ingestParticipantsForTest(publishers);
        auto *receiver = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(1, receiver);
        f.call.ingestSubscriberParticipantsForTest(
            1, {sfuRow(gap + QLatin1Char(':') + gapDev,
                       QStringLiteral("PB_gap"))});

        f.key(gap, gapDev, 0);
        f.fillerKeys(kRingBudget - 1, QStringLiteral("fill"));
        QVERIFY(f.engine.recvCryptorFor(gapRing)->hasKey(0));

        f.call.setInboundRingGraceMsForTest(0);
        f.key(extra, extraDev, 0);

        QVERIFY2(f.engine.recvCryptorFor(gapRing)->hasKey(0),
                 "a subscriber-only sender was retired at capacity");
        QVERIFY2(f.engine.recvCryptorFor(ringOf(extra, extraDev))->hasKey(0),
                 "the new sender was refused after a departed ring was "
                 "retired");
        int retainedFillers = 0;
        for (int i = 0; i < kRingBudget - 1; ++i) {
            const QString ring = ringOf(QStringLiteral("@fill%1:x").arg(i),
                                        QStringLiteral("fillD%1").arg(i));
            if (f.engine.recvCryptorFor(ring)->hasKey(0))
                ++retainedFillers;
        }
        QCOMPARE(retainedFillers, 0);
    }

    void aMatchedHashedSenderSurvivesAMembershipGapUnderPressure()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(60000);
        f.rtc.setPokeCoalesceMsForTest(10);
        const QString live = QStringLiteral("@live:x");
        const QString liveDev = QStringLiteral("LDEV");
        const QString target = QStringLiteral("@hashed:x");
        const QString targetDev = QStringLiteral("HDEV");
        const QString targetRing = ringOf(target, targetDev);
        const QString hashed = KeyedCall::hashedIdentityFor(target, targetDev);
        const QList<QPair<QString, QString>> gapMembers{
            {live, liveDev},
            {QStringLiteral("@new:x"), QStringLiteral("NEW")},
            {QStringLiteral("@newh:x"), QStringLiteral("NEWH")}};

        f.hashedMembers({{live, liveDev}, {target, targetDev}});
        f.key(target, targetDev, 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(hashed, QStringLiteral("PA_hashed")),
             sfuRow(live + QLatin1Char(':') + liveDev,
                    QStringLiteral("PA_live"))});

        // The hashed sender was matched while its membership existed; the next
        // read drops it and keeps the other live members.
        f.hashedMembers(gapMembers);
        const int readsAfterGap = f.client.reads;
        QVERIFY(readsAfterGap > 0);
        f.rtc.setServerReadCooldownMsForTest(0);

        f.fillerKeys(kRingBudget - 1, QStringLiteral("hashfill"));
        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);

        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a formerly matched hashed sender lost its ring to a gap");
        QVERIFY2(f.engine.recvCryptorFor(QStringLiteral("PA_hashed"))->hasKey(0),
                 "the gaping sender's stream was not bound to its retained ring");
        QVERIFY(!f.engine.recvCryptorFor(ringOf(QStringLiteral("@hashfill0:x"),
                                                QStringLiteral("hashfillD0")))
                     ->hasKey(0));
        auto *replacement = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(3, replacement);
        QVERIFY2(replacement->recvCryptorFor(targetRing)->hasKey(0),
                 "the retained ring did not reach a replacement receiver");
        QCOMPARE(f.client.reads, readsAfterGap);

        // Complete the gap reread, then let the coalesce timer dispatch: the
        // next prune must not have queued a second read.
        f.deliverHashedMembers(gapMembers);
        QTest::qWait(50);
        QCOMPARE(f.client.reads, readsAfterGap);

        f.call.setInboundRingGraceMsForTest(60000);
        f.call.ingestParticipantsForTest(
            {sfuRow(hashed, QStringLiteral("PA_hashed"), true)});
        f.fillerKeys(kRingBudget - 2, QStringLiteral("hashgrace"));
        f.key(QStringLiteral("@newg:x"), QStringLiteral("NEWG"), 0);
        QVERIFY2(f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "grace did not retain the ring while departure was unproven");
        QVERIFY(!f.engine.recvCryptorFor(ringOf(QStringLiteral("@newg:x"),
                                                QStringLiteral("NEWG")))
                     ->hasKey(0));

        f.call.setInboundRingGraceMsForTest(0);
        f.key(QStringLiteral("@newh:x"), QStringLiteral("NEWH"), 0);
        QVERIFY2(!f.engine.recvCryptorFor(targetRing)->hasKey(0),
                 "a departed hashed sender's ring was retained after grace");
        QVERIFY(f.engine.recvCryptorFor(ringOf(QStringLiteral("@newh:x"),
                                               QStringLiteral("NEWH")))
                    ->hasKey(0));
    }

    void aResolvedMembershipGapAllowsANewReread()
    {
        KeyedCall f;
        const QString a = QStringLiteral("@a:x");
        const QString aDev = QStringLiteral("ADEV");
        const QString other = QStringLiteral("@other:x");
        const QString otherDev = QStringLiteral("ODEV");

        f.members({{a, aDev}});
        f.key(a, aDev, 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(a + QLatin1Char(':') + aDev, QStringLiteral("PA_a"))});
        f.members({{other, otherDev}});
        const int readsAtGap = f.client.reads;

        // The restored membership completes the pending read and ends the
        // episode.
        f.members({{a, aDev}, {other, otherDev}});
        f.rtc.setServerReadCooldownMsForTest(0);
        f.members({{other, otherDev}});

        QVERIFY2(f.client.reads > readsAtGap,
                 "a resolved membership gap never allowed a new reread");
    }

    void anAmbiguousHashedIdentityIsNotBound()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(0);
        const QString a = QStringLiteral("@amb:x");
        const QString aDev = QStringLiteral("A");
        const QString identity = QStringLiteral("AMBIGUOUS");

        RtcSessionData ambiguous;
        ambiguous.roomId = f.room;
        ambiguous.source = QStringLiteral("server");
        const QStringList devices{aDev, QStringLiteral("B")};
        for (const QString &device : devices) {
            RtcParticipant member;
            member.userId = a;
            member.deviceId = device;
            member.rtcIdentity = identity;
            member.hashedRtcIdentity = identity;
            member.intent = QStringLiteral("audio");
            member.membershipEventId = QStringLiteral("$m") + identity + device;
            member.wireFormat = QStringLiteral("rtc");
            ambiguous.participants.append(member);
        }
        f.rtc.refresh(f.room);
        f.deliverSession(ambiguous);
        f.key(a, aDev, 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(identity, QStringLiteral("PA_amb"))});
        f.deliverMembers({{QStringLiteral("@other:x"),
                           QStringLiteral("ODEV")}});
        f.fillerKeys(kRingBudget - 1, QStringLiteral("amb"));
        f.key(QStringLiteral("@new:x"), QStringLiteral("NEW"), 0);

        QVERIFY2(!f.engine.recvCryptorFor(ringOf(a, aDev))->hasKey(0),
                 "an ambiguous identity bound a ring to one of two devices");
    }

    void aConflictingIdentityCannotUseEitherCachedRing()
    {
        KeyedCall f;
        const QString user = QStringLiteral("@amb:x");
        const QString aDev = QStringLiteral("A");
        const QString bDev = QStringLiteral("B");
        const QString identity = QStringLiteral("CONFLICT");

        const auto addMember = [&user, &identity](RtcSessionData &session,
                                                  const QString &device) {
            RtcParticipant member;
            member.userId = user;
            member.deviceId = device;
            member.rtcIdentity = identity;
            member.hashedRtcIdentity = identity;
            member.intent = QStringLiteral("audio");
            member.membershipEventId = QStringLiteral("$m") + identity + device;
            member.wireFormat = QStringLiteral("rtc");
            session.participants.append(member);
        };
        RtcSessionData unique;
        unique.roomId = f.room;
        unique.source = QStringLiteral("server");
        addMember(unique, aDev);
        f.rtc.refresh(f.room);
        f.deliverSession(unique);
        f.key(user, aDev, 0);
        f.key(user, bDev, 1);
        f.call.ingestParticipantsForTest(
            {sfuRow(identity, QStringLiteral("PA_first"))});
        QVERIFY2(f.engine.recvCryptorFor(QStringLiteral("PA_first"))->hasKey(0),
                 "the uniquely bound stream did not use its ring");

        RtcSessionData conflict;
        conflict.roomId = f.room;
        conflict.source = QStringLiteral("server");
        addMember(conflict, aDev);
        addMember(conflict, bDev);
        f.rtc.refresh(f.room);
        f.deliverSession(conflict);
        f.call.ingestParticipantsForTest(
            {sfuRow(identity, QStringLiteral("PA_fresh"))});

        QVERIFY2(!f.engine.recvCryptorFor(QStringLiteral("PA_first"))->hasKey(0),
                 "the stale alias survived a conflicting identity");
        const auto fresh =
            f.engine.recvCryptorFor(QStringLiteral("PA_fresh"));
        QVERIFY2(!fresh->hasKey(0) && !fresh->hasKey(1),
                 "a fresh stream id used one of the conflicting rings");
        QVERIFY(f.engine.recvCryptorFor(ringOf(user, aDev))->hasKey(0));
        QVERIFY(f.engine.recvCryptorFor(ringOf(user, bDev))->hasKey(1));
    }

    void aGapRereadIsDeliveredOnceAfterCooldown()
    {
        KeyedCall f;
        f.call.setInboundRingGraceMsForTest(0);
        f.rtc.setServerReadCooldownMsForTest(60);
        const QString anchor = QStringLiteral("@anchor:x");
        const QString target = QStringLiteral("@gap:x");
        const QString targetDev = QStringLiteral("GDEV");

        // One prior authoritative read starts the room cooldown.
        f.call.ingestParticipantsForTest(
            {sfuRow(QStringLiteral("UNMATCHED"), QStringLiteral("PA_other"))});
        const quint64 priorOp = f.client.lastSessionOp;
        const int readsAfterPrior = f.client.reads;
        QCOMPARE(readsAfterPrior, 1);
        // Answer that read explicitly so no in-flight read masks the deferred
        // one; a later poke would not reach the client before the wait.
        f.deliverMembersAt(priorOp, {{anchor, QStringLiteral("ADEV")}});
        QCOMPARE(f.client.reads, readsAfterPrior);

        // The SFU row is present before the key so the grace-0 reconcile does
        // not retire the ring before the gap is established. The gap starts
        // inside the cooldown, so its reread is deferred.
        f.call.ingestParticipantsForTest(
            {sfuRow(target + QLatin1Char(':') + targetDev,
                    QStringLiteral("PA_gap"))});
        f.key(target, targetDev, 0);
        QCOMPARE(f.client.reads, readsAfterPrior);

        QTest::qWait(120);
        QCOMPARE(f.client.reads, readsAfterPrior + 1);

        // Answer the deferred read with the same gap, then let another update
        // arrive: the episode is still unresolved and must not queue a read.
        f.deliverMembers({{anchor, QStringLiteral("ADEV")}});
        f.rtc.setServerReadCooldownMsForTest(0);
        f.call.ingestParticipantsForTest(
            {sfuRow(target + QLatin1Char(':') + targetDev,
                    QStringLiteral("PA_gap2"))});
        QCOMPARE(f.client.reads, readsAfterPrior + 1);
        QVERIFY(f.engine.recvCryptorFor(ringOf(target, targetDev))->hasKey(0));
    }

    void teardownDropsRetainedRings()
    {
        KeyedCall f;
        const QString a = QStringLiteral("@a:x");
        const QString aDev = QStringLiteral("ADEV");
        f.members({{a, aDev}});
        f.key(a, aDev, 0);
        auto *before = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(7, before);
        QVERIFY(before->recvCryptorFor(ringOf(a, aDev))->hasKey(0));

        f.call.leave();

        auto *after = new SfuMediaEngine(&f.call);
        f.call.attachSubscriberEngineForTest(8, after);
        QVERIFY2(!after->recvCryptorFor(ringOf(a, aDev))->hasKey(0),
                 "a torn-down call replayed a retained media key");
    }

    void reconnectsDoNotGrowTheReceiveRingMap()
    {
        KeyedCall f;
        const QString a = QStringLiteral("@a:x");
        const QString identity = QStringLiteral("@a:x:ADEV");
        f.members({{a, QStringLiteral("ADEV")}});
        f.key(a, QStringLiteral("ADEV"), 0);
        QString sid;
        QLoggingCategory::setFilterRules(
            QStringLiteral("lightning.calls.group.warning=false\n"
                           "lightning.calls.group.info=false"));
        for (int i = 0; i < 2000; ++i) {
            const QString previous = sid;
            sid = QStringLiteral("PA_%1").arg(i);
            if (i % 2 && !previous.isEmpty())
                f.call.ingestParticipantsForTest({sfuRow(identity, previous, true)});
            f.call.ingestParticipantsForTest({sfuRow(identity, sid)});
        }
        QLoggingCategory::setFilterRules(QString());
        QVERIFY2(f.engine.receiveNameCountForTest() <= 8,
                 qPrintable(QString::number(f.engine.receiveNameCountForTest())));
        QVERIFY2(f.engine.recvCryptorFor(sid)->hasKey(0),
                 "the active sender lost its key after its stream was rebound");

        const QString b = QStringLiteral("@b:x");
        f.members({{a, QStringLiteral("ADEV")}, {b, QStringLiteral("BDEV")}});
        f.key(b, QStringLiteral("BDEV"), 0);
        f.call.ingestParticipantsForTest(
            {sfuRow(QStringLiteral("@b:x:BDEV"), QStringLiteral("PB_1"))});
        QVERIFY2(f.engine.recvCryptorFor(QStringLiteral("PB_1"))->hasKey(0),
                 "a new sender got a detached ring after the reconnects");
    }

    void bindingAStreamRespectsTheRingCap()
    {
        SfuMediaEngine engine;
        for (int i = 0; i < SfuMediaEngine::kMaxReceiveRings + 50; ++i)
            engine.noteParticipantIdentity(QStringLiteral("PA_%1").arg(i),
                                           QStringLiteral("ring%1").arg(i));
        QCOMPARE(engine.receiveNameCountForTest(),
                 SfuMediaEngine::kMaxReceiveRings);
        engine.setInboundKey(QStringLiteral("ring0"), 0, QByteArray(16, 'k'));
        QVERIFY(engine.recvCryptorFor(QStringLiteral("PA_0"))->hasKey(0));
        engine.retainReceiveNames({QStringLiteral("ring0"),
                                   QStringLiteral("PA_0")});
        QCOMPARE(engine.receiveNameCountForTest(), 2);
        QVERIFY(engine.recvCryptorFor(QStringLiteral("PA_0"))->hasKey(0));
    }

    void anAv1OnlyOfferKeepsTheShareEntryAndItsNotice()
    {
        KeyedCall f;
        QVariantMap track;
        track.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        track.insert(QStringLiteral("kind"), QStringLiteral("video"));
        track.insert(QStringLiteral("sid"), QStringLiteral("TR_av1"));
        track.insert(QStringLiteral("muted"), false);
        QVariantList codecs;
        codecs << QStringLiteral("video/AV1");
        track.insert(QStringLiteral("codecs"), codecs);
        QVariantList tracks;
        tracks << track;
        QVariantMap sharer;
        sharer.insert(QStringLiteral("identity"), QStringLiteral("@bob:x:BDEV"));
        sharer.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        sharer.insert(QStringLiteral("tracks"), tracks);
        f.call.ingestParticipantsForTest({sharer});
        QCOMPARE(f.call.shareModel()->rowCount(), 1);
        QCOMPARE(f.call.unsupportedVideoCodec(QStringLiteral("TR_av1")),
                 QStringLiteral("AV1"));

        f.engine.setTestSourceMode(true);
        f.engine.start();
        QSignalSpy failed(&f.engine, &SfuMediaEngine::failed);
        QSignalSpy local(&f.engine, &SfuMediaEngine::localDescription);
        f.engine.applyRemoteDescription(SfuMediaEngine::Target::Subscriber,
                                        QStringLiteral("offer"),
                                        av1OnlySubscriberOffer());
        QString answer;
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                for (const auto &emitted : std::as_const(local)) {
                    if (emitted.at(1).toString() == QLatin1String("answer"))
                        answer = emitted.at(2).toString();
                }
                return !answer.isEmpty() || !failed.isEmpty();
            }(), 5000);
        QCOMPARE(failed.count(), 0);
        QVERIFY2(!answer.isEmpty(),
                 "an AV1-only offer never produced an answer");
        QVERIFY2(answer.contains(QLatin1String("a=inactive")),
                 qPrintable(answer));
        QCOMPARE(f.call.shareModel()->rowCount(), 1);
        QCOMPARE(f.call.unsupportedVideoCodec(QStringLiteral("TR_av1")),
                 QStringLiteral("AV1"));
        f.engine.stop();
    }

    void aPolicyFilteredCodecDoesNotClaimAMissingDecoder()
    {
        const auto restore = qScopeGuard(
            [] { qunsetenv("LIGHTNING_RECEIVE_VIDEO_CODEC"); });
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")}).isEmpty())
            QSKIP("no VP8 receive chain to stand in for a present decoder");
        bool h264Factories = false;
        for (const auto &codec :
             SfuMediaEngine::receivableVideoCodecsForReason(true))
            h264Factories = h264Factories
                || codec.encoding == QLatin1String("H264");
        if (!h264Factories)
            QSKIP("no H.264 factories to hide behind the VP8-only override");
        KeyedCall f;
        qputenv("LIGHTNING_RECEIVE_VIDEO_CODEC", "vp8");

        QVariantMap camera;
        camera.insert(QStringLiteral("source"), QStringLiteral("camera"));
        camera.insert(QStringLiteral("kind"), QStringLiteral("video"));
        camera.insert(QStringLiteral("sid"), QStringLiteral("TR_h264"));
        camera.insert(QStringLiteral("muted"), false);
        camera.insert(QStringLiteral("codecs"),
                      QStringList{QStringLiteral("video/AV1"),
                                  QStringLiteral("video/H264")});
        QVariantMap person;
        person.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        person.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        person.insert(QStringLiteral("tracks"), QVariantList{camera});
        f.call.ingestParticipantsForTest({person});
        QCOMPARE(f.call.unsupportedVideoCodec(QStringLiteral("TR_h264")),
                 QStringLiteral("H.264"));
        QString reason;
        QVERIFY(QMetaObject::invokeMethod(
            &f.call, "unsupportedVideoReason", Qt::DirectConnection,
            Q_RETURN_ARG(QString, reason),
            Q_ARG(QString, QStringLiteral("TR_h264"))));
        QCOMPARE(reason, QStringLiteral("unsupported_codec"));

        qunsetenv("LIGHTNING_RECEIVE_VIDEO_CODEC");
        QVariantMap screen;
        screen.insert(QStringLiteral("source"), QStringLiteral("screen_share"));
        screen.insert(QStringLiteral("kind"), QStringLiteral("video"));
        screen.insert(QStringLiteral("sid"), QStringLiteral("TR_av1"));
        screen.insert(QStringLiteral("muted"), false);
        screen.insert(QStringLiteral("codecs"),
                      QStringList{QStringLiteral("video/AV1")});
        person.insert(QStringLiteral("tracks"), QVariantList{screen});
        f.call.ingestParticipantsForTest({person});
        QVERIFY(QMetaObject::invokeMethod(
            &f.call, "unsupportedVideoReason", Qt::DirectConnection,
            Q_RETURN_ARG(QString, reason),
            Q_ARG(QString, QStringLiteral("TR_av1"))));
        QCOMPARE(reason, QStringLiteral("unsupported_codec"));
    }

    void theUnsupportedTrackWarningNamesTheReasonAndEncryption()
    {
        const auto restore = qScopeGuard(
            [] { qunsetenv("LIGHTNING_RECEIVE_VIDEO_CODEC"); });
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")}).isEmpty())
            QSKIP("no VP8 receive chain to stand in for a present decoder");
        KeyedCall f;
        qputenv("LIGHTNING_RECEIVE_VIDEO_CODEC", "vp8");
        bool h264Factories = false;
        for (const auto &codec :
             SfuMediaEngine::receivableVideoCodecsForReason(true))
            h264Factories = h264Factories
                || codec.encoding == QLatin1String("H264");
        WarningCapture warnings;

        QVariantMap camera;
        camera.insert(QStringLiteral("source"), QStringLiteral("camera"));
        camera.insert(QStringLiteral("kind"), QStringLiteral("video"));
        camera.insert(QStringLiteral("sid"), QStringLiteral("TR_h264"));
        camera.insert(QStringLiteral("muted"), false);
        camera.insert(QStringLiteral("codecs"),
                      QStringList{QStringLiteral("video/H264")});
        QVariantMap person;
        person.insert(QStringLiteral("identity"), QStringLiteral("bob"));
        person.insert(QStringLiteral("sid"), QStringLiteral("PA_bob"));
        person.insert(QStringLiteral("tracks"), QVariantList{camera});
        f.call.ingestParticipantsForTest({person});

        const QString log = warnings.text();
        const QString expected = h264Factories
            ? QStringLiteral("unsupported_codec")
            : QStringLiteral("missing_plugin");
        QVERIFY2(log.contains(QStringLiteral("reason= \"%1\"").arg(expected)),
                 qPrintable(log));
        if (h264Factories)
            QVERIFY2(!log.contains(QStringLiteral("missing_plugin")),
                     qPrintable(log));
        QVERIFY2(log.contains(QStringLiteral("encrypted= true")),
                 qPrintable(log));
        QVERIFY2(!log.contains(QStringLiteral("v=0")),
                 "the warning carried SDP");
        QVERIFY2(!log.contains(QStringLiteral("a=ice-")),
                 "the warning carried SDP");
        QVERIFY2(!log.contains(QStringLiteral("TR_h264")),
                 qPrintable(QStringLiteral("the warning carried the track "
                                           "SID: %1").arg(log)));
    }

    void aFailedCameraReplacementKeepsTheMicSending()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        std::atomic<int> audio{0};
        QString failure;
        SfuMediaEngine sender;
        SfuMediaEngine receiver;
        sender.setTestSourceMode(true);
        receiver.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        wireLoopback(sender, receiver, this, &failure);
        const auto stop = qScopeGuard([&] {
            sender.stop();
            receiver.stop();
        });
        sender.start();
        receiver.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        sender.publishAudio(QStringLiteral("audio"));
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(QStringLiteral("audio")) != nullptr,
            15000);
        countBuffersAt(firstSinkOf(receiver.receiveBinForTest(
                           QStringLiteral("audio"))),
                       &audio);
        QTRY_VERIFY2_WITH_TIMEOUT(
            audio.load() > 5,
            qPrintable(QStringLiteral("the microphone never started: %1 "
                                      "buffers, failure=%2")
                           .arg(audio.load())
                           .arg(failure)),
            15000);

        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=no-such-pattern"));
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QTRY_VERIFY_WITH_TIMEOUT(!call.cameraOn(), 20000);

        const int before = audio.load();
        QTRY_VERIFY2_WITH_TIMEOUT(
            audio.load() > before + 3,
            qPrintable(QStringLiteral("the microphone stopped after the "
                                      "failed switch: %1 -> %2 buffers, "
                                      "failure=%3")
                           .arg(before)
                           .arg(audio.load())
                           .arg(failure)),
            15000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }

    void aLiveCameraSwitchReachesTheFarEnd()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        PatternFrames first;
        PatternFrames second;
        std::atomic<int> audio{0};
        std::atomic<int> stable{0};
        QString failure;
        SfuMediaEngine sender;
        SfuMediaEngine receiver;
        sender.setTestSourceMode(true);
        receiver.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        wireLoopback(sender, receiver, this, &failure);
        const auto stop = qScopeGuard([&] {
            sender.stop();
            receiver.stop();
        });
        sender.start();
        receiver.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        const QString cameraA = client.cameras.first();
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(cameraA) != nullptr, 45000);
        countPatternsAt(receiver.receiveBinForTest(cameraA), &first);
        QTRY_VERIFY2_WITH_TIMEOUT(
            first.frames.load() > 5,
            qPrintable(QStringLiteral("the first camera decoded %1 frames; "
                                      "failure=%2")
                           .arg(first.frames.load())
                           .arg(failure)),
            30000);
        QVERIFY2(first.bright.load() > 0, "the far end never saw camera A");
        QCOMPARE(first.dark.load(), 0);

        sender.publishAudio(QStringLiteral("audio"));
        sender.publishVideo(QStringLiteral("stable-video"), false, -1);
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(QStringLiteral("audio")) != nullptr,
            45000);
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(QStringLiteral("stable-video"))
                != nullptr,
            45000);
        countBuffersAt(firstSinkOf(receiver.receiveBinForTest(
                           QStringLiteral("audio"))),
                       &audio);
        countBuffersAt(firstSinkOf(receiver.receiveBinForTest(
                           QStringLiteral("stable-video"))),
                       &stable);
        QTRY_VERIFY_WITH_TIMEOUT(audio.load() > 3, 15000);
        QTRY_VERIFY_WITH_TIMEOUT(stable.load() > 3, 15000);
        const int audioBefore = audio.load();
        const int stableBefore = stable.load();

        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=black"));
        call.setCameraSwitchWindowForTest(60000);
        sender.holdCameraCaptureReleaseForTest(true);
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QVERIFY2(call.cameraSwitchPendingForTest(),
                 "the lane did not wait for the old camera's release");
        QTRY_VERIFY2_WITH_TIMEOUT(
            audio.load() > audioBefore + 3,
            qPrintable(QStringLiteral("the microphone stopped while the "
                                      "camera was switching: %1 -> %2")
                           .arg(audioBefore)
                           .arg(audio.load())),
            15000);
        QTRY_VERIFY2_WITH_TIMEOUT(
            stable.load() > stableBefore + 3,
            qPrintable(QStringLiteral("the unaffected remote video stopped "
                                      "while the camera was switching: %1 -> "
                                      "%2")
                           .arg(stableBefore)
                           .arg(stable.load())),
            15000);
        QVERIFY2(call.cameraSwitchPendingForTest(),
                 "the switch completed before the continuity checks ran");
        QCOMPARE(client.cameras.size(), 1);
        sender.holdCameraCaptureReleaseForTest(false);
        sender.releaseHeldCameraCaptureForTest();

        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 2, 10000);
        const QString cameraB = client.cameras.last();
        QVERIFY2(cameraA != cameraB,
                 "the switch reused the retired publication");
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(cameraB) != nullptr, 45000);
        countPatternsAt(receiver.receiveBinForTest(cameraB), &second);
        QTRY_VERIFY2_WITH_TIMEOUT(
            second.frames.load() > 5,
            qPrintable(QStringLiteral("the new camera decoded %1 frames; "
                                      "failure=%2")
                           .arg(second.frames.load())
                           .arg(failure)),
            30000);
        QVERIFY2(second.dark.load() > 0,
                 "the far end never decoded the new camera's source");
        QCOMPARE(second.bright.load(), 0);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }

    void aFailedCameraAfterASwitchKeepsItsReleaseBeforeReopening()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        SfuMediaEngine sender;
        sender.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        const auto stop = qScopeGuard([&] { sender.stop(); });
        sender.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        const QString cameraA = client.cameras.first();
        QTRY_VERIFY_WITH_TIMEOUT(sender.cameraCaptureRegistered(cameraA),
                                 15000);

        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=black"));
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 2, 15000);
        const QString cameraB = client.cameras.last();
        QVERIFY(cameraA != cameraB);
        QTRY_VERIFY_WITH_TIMEOUT(!call.cameraSwitchPendingForTest(), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(sender.cameraCaptureRegistered(cameraB),
                                 15000);

        sender.holdCameraCaptureReleaseForTest(true);
        QVERIFY(QMetaObject::invokeMethod(
            &call, "onEnginePublishFailed", Qt::DirectConnection,
            Q_ARG(QString, cameraB),
            Q_ARG(QString, QStringLiteral("camera_failed"))));
        QVERIFY(!call.cameraOn());

        call.setCameraOn(true);
        QVERIFY(call.cameraOn());
        QTest::qWait(500);
        QCOMPARE(client.cameras.size(), 2);

        sender.holdCameraCaptureReleaseForTest(false);
        sender.releaseHeldCameraCaptureForTest();
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 3, 10000);
        QTest::qWait(300);
        QCOMPARE(client.cameras.size(), 3);
    }

    void aRetryAfterATimedOutCameraSwitchWaitsForTheReleasedSource()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        SfuMediaEngine sender;
        sender.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        const auto stop = qScopeGuard([&] { sender.stop(); });
        sender.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setCameraSwitchWindowForTest(1500);
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        const QString first = client.cameras.first();
        QTRY_VERIFY_WITH_TIMEOUT(sender.cameraCaptureRegistered(first), 15000);

        sender.holdCameraCaptureReleaseForTest(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=black"));
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QVERIFY2(call.cameraSwitchPendingForTest(),
                 "the lane did not wait for the old camera's release");
        QTRY_VERIFY_WITH_TIMEOUT(!call.cameraOn(), 6000);
        QVERIFY(!call.cameraSwitchPendingForTest());
        QCOMPARE(client.cameras.size(), 1);

        call.setCameraOn(true);
        QVERIFY(call.cameraOn());
        QTest::qWait(400);
        QCOMPARE(client.cameras.size(), 1);

        sender.holdCameraCaptureReleaseForTest(false);
        sender.releaseHeldCameraCaptureForTest();
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 2, 10000);
        QCOMPARE(client.cameras.first(), first);
        QVERIFY(client.cameras.last() != first);
        QTest::qWait(300);
        QCOMPARE(client.cameras.size(), 2);
    }

    void aCameraLinkFailureKeepsTheCallAndTheMicrophone()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        std::atomic<int> audio{0};
        QString failure;
        SfuMediaEngine sender;
        SfuMediaEngine receiver;
        sender.setTestSourceMode(true);
        receiver.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        wireLoopback(sender, receiver, this, &failure);
        const auto stop = qScopeGuard([&] {
            sender.stop();
            receiver.stop();
        });
        sender.start();
        receiver.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        sender.publishAudio(QStringLiteral("audio"));
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(QStringLiteral("audio")) != nullptr,
            15000);
        countBuffersAt(firstSinkOf(receiver.receiveBinForTest(
                           QStringLiteral("audio"))),
                       &audio);
        QTRY_VERIFY2_WITH_TIMEOUT(
            audio.load() > 5,
            qPrintable(QStringLiteral("the microphone never started: %1 "
                                      "buffers, failure=%2")
                           .arg(audio.load())
                           .arg(failure)),
            15000);

        const quint64 generation = call.callGenerationForTest();
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=black"));
        sender.failNextPublishLinkForTest();
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QTRY_VERIFY_WITH_TIMEOUT(!call.cameraOn(), 20000);
        QCOMPARE(call.state(), SfuCallController::State::Connected);
        QCOMPARE(call.callGenerationForTest(), generation);

        const int before = audio.load();
        QTRY_VERIFY2_WITH_TIMEOUT(
            audio.load() > before + 3,
            qPrintable(QStringLiteral("the microphone stopped after the "
                                      "failed link: %1 -> %2 buffers, "
                                      "failure=%3")
                           .arg(before)
                           .arg(audio.load())
                           .arg(failure)),
            15000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }

    void aPickAfterAFailedCameraStartAdvancesWithoutWaiting()
    {
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("vp8enc"), QByteArrayLiteral("rtpvp8pay"),
                  QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")})
                 .isEmpty())
            QSKIP("no VP8 encode/decode chain");

        PatternFrames first;
        PatternFrames third;
        QString failure;
        SfuMediaEngine sender;
        SfuMediaEngine receiver;
        sender.setTestSourceMode(true);
        receiver.setTestSourceMode(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=white"));
        wireLoopback(sender, receiver, this, &failure);
        const auto stop = qScopeGuard([&] {
            sender.stop();
            receiver.stop();
        });
        sender.start();
        receiver.start();

        DeclaringClient client;
        SfuCallController call;
        call.setClient(&client);
        call.setMediaEngine(&sender);
        call.setCallStateForTest(SfuCallController::State::Connected);
        call.setCameraOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(client.cameras.size(), 1, 10000);
        const QString cameraA = client.cameras.first();
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(cameraA) != nullptr, 45000);
        countPatternsAt(receiver.receiveBinForTest(cameraA), &first);
        QTRY_VERIFY2_WITH_TIMEOUT(
            first.frames.load() > 5,
            qPrintable(QStringLiteral("the first camera decoded %1 frames; "
                                      "failure=%2")
                           .arg(first.frames.load())
                           .arg(failure)),
            30000);

        call.setCameraSwitchWindowForTest(60000);
        sender.holdCameraCaptureReleaseForTest(true);
        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=no-such-pattern"));
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera B"), false}, {}, {});
        QVERIFY2(call.cameraSwitchPendingForTest(),
                 "the lane did not wait for the old camera's release");
        QCOMPARE(client.cameras.size(), 1);

        QVERIFY(QMetaObject::invokeMethod(
            &call, "onCameraCaptureReleased", Qt::DirectConnection,
            Q_ARG(QString, cameraA)));
        QCOMPARE(client.cameras.size(), 2);
        const QString cameraB = client.cameras.last();
        QVERIFY(cameraA != cameraB);
        QVERIFY(call.cameraSwitchPendingForTest());
        QVERIFY2(!sender.cameraCaptureRegistered(cameraB),
                 "the failed start stayed registered as a live capture");

        sender.setVideoSourceForTest(
            QStringLiteral("videotestsrc is-live=true pattern=black"));
        sender.setPreferredDevices(
            {QString(), QStringLiteral("Camera C"), false}, {}, {});
        QCOMPARE(client.cameras.size(), 3);
        const QString cameraC = client.cameras.last();
        QVERIFY(cameraC != cameraB);
        QVERIFY2(call.cameraOn(), "the newer pick was dropped");
        QVERIFY2(call.cameraSwitchPendingForTest(),
                 "a pick with no capture waited for a release that cannot "
                 "come");

        QVERIFY(QMetaObject::invokeMethod(
            &call, "onEnginePublishFailed", Qt::DirectConnection,
            Q_ARG(QString, cameraB),
            Q_ARG(QString, QStringLiteral("camera_failed"))));
        QVERIFY2(call.cameraOn(),
                 "the old camera's failure turned the new pick off");
        QVERIFY(call.cameraSwitchPendingForTest());

        QTRY_VERIFY2_WITH_TIMEOUT(!call.cameraSwitchPendingForTest(),
                                  "the new camera's first frame never "
                                  "completed the switch",
                                  30000);
        QCOMPARE(client.cameras.size(), 3);
        QTRY_VERIFY_WITH_TIMEOUT(
            receiver.receiveBinForTest(cameraC) != nullptr, 45000);
        countPatternsAt(receiver.receiveBinForTest(cameraC), &third);
        QTRY_VERIFY2_WITH_TIMEOUT(
            third.frames.load() > 5,
            qPrintable(QStringLiteral("the last camera decoded %1 frames; "
                                      "failure=%2")
                           .arg(third.frames.load())
                           .arg(failure)),
            30000);
        QVERIFY2(third.dark.load() > 0,
                 "the far end never decoded the replacement's source");
        QCOMPARE(third.bright.load(), 0);

        sender.holdCameraCaptureReleaseForTest(false);
        sender.releaseHeldCameraCaptureForTest();
        QTest::qWait(200);
        QCOMPARE(client.cameras.size(), 3);
        QVERIFY(call.cameraOn());
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }

    void aHandoffTargetJoinFencesUntilReady()
    {
        JoinHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        const QString room = QStringLiteral("!handoff-join:x");
        rtc.setClient(&client);
        rtc.setMediaEncryptionAvailable(true);
        rtc.setMediaAvailable(true);
        rtc.setRoomEncrypted(room, false);
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setMediaEngine(&engine);

        rtc.discover(room);
        client.answerTransports(
            QStringList{QStringLiteral("https://sfu.example.org")});
        QVERIFY2(rtc.joinBlockReason(room).isEmpty(),
                 qPrintable(rtc.joinBlockReason(room)));

        QVERIFY(call.joinForHandoff(room, true, true));
        QVERIFY(call.handoffTargetFenceHeld());
        const quint64 token = call.handoffTargetToken();
        QVERIFY(token != 0);
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QCOMPARE(client.publishes.size(), 1);

        client.answerPublish();
        QCOMPARE(call.state(), SfuCallController::State::Authorizing);
        QCOMPARE(client.connects.size(), 1);
        QVERIFY(client.adds.isEmpty());

        Q_EMIT client.sfuJoined(QStringLiteral("@me:x:DEV"), {}, {},
                                QByteArray());
        QVERIFY(call.handoffTargetFenceHeld());
        QVERIFY2(client.adds.isEmpty(),
                 "a track was declared while the target fence was held");

        QVERIFY(call.releaseHandoffTargetFence(token, true, true, true));
        QVERIFY(!call.handoffTargetFenceHeld());
        QVERIFY(!call.microphoneMuted());
        QVERIFY(call.cameraOn());
        const auto hasAdd = [&client](const QString &name) {
            for (const QString &add : client.adds) {
                if (add.startsWith(name + QLatin1Char(':')))
                    return true;
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(hasAdd(QStringLiteral("microphone")), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(hasAdd(QStringLiteral("camera")), 10000);

        call.leave();
        engine.stop();
    }

    void aHandoffTargetArmedThenJoinedAppliesTheJoinIntentOnce()
    {
        JoinHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        const QString room = QStringLiteral("!handoff-join:x");
        rtc.setClient(&client);
        rtc.setMediaEncryptionAvailable(true);
        rtc.setMediaAvailable(true);
        rtc.setRoomEncrypted(room, false);
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setMediaEngine(&engine);

        rtc.discover(room);
        client.answerTransports(
            QStringList{QStringLiteral("https://sfu.example.org")});
        QVERIFY2(rtc.joinBlockReason(room).isEmpty(),
                 qPrintable(rtc.joinBlockReason(room)));

        const quint64 token = call.beginHandoffTargetJoin(true, true);
        QVERIFY(token != 0);
        QVERIFY(call.releaseHandoffTargetFence(token, true, true, true));
        QVERIFY(call.handoffTargetFenceHeld());
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QVERIFY(client.adds.isEmpty());

        QVERIFY(call.joinForHandoff(room, false, false));
        QCOMPARE(call.handoffTargetToken(), token);
        QVERIFY(call.handoffTargetFenceHeld());

        client.answerPublish();
        QCOMPARE(call.state(), SfuCallController::State::Authorizing);
        QCOMPARE(client.connects.size(), 1);
        QVERIFY(call.handoffTargetFenceHeld());
        QVERIFY(client.adds.isEmpty());

        Q_EMIT client.sfuJoined(QStringLiteral("@me:x:DEV"), {}, {},
                                QByteArray());
        QCOMPARE(call.handoffTargetToken(), token);
        QVERIFY(!call.handoffTargetFenceHeld());
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QVERIFY2(client.adds.isEmpty(),
                 "the join intent (false,false) declared a track");
        QVERIFY(!call.releaseHandoffTargetFence(token, true, true, true));
        QVERIFY(client.adds.isEmpty());

        call.leave();
        engine.stop();
    }

    void aCompletedEmptyHandoffTargetJoinPublishesItsBaselineTrack()
    {
        JoinHandoffClient client;
        RtcController rtc;
        SfuCallController call;
        SfuMediaEngine engine;
        engine.setTestSourceMode(true);
        const QString room = QStringLiteral("!handoff-join:x");
        rtc.setClient(&client);
        rtc.setMediaEncryptionAvailable(true);
        rtc.setMediaAvailable(true);
        rtc.setRoomEncrypted(room, false);
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setMediaEngine(&engine);

        rtc.discover(room);
        client.answerTransports(
            QStringList{QStringLiteral("https://sfu.example.org")});
        QVERIFY2(rtc.joinBlockReason(room).isEmpty(),
                 qPrintable(rtc.joinBlockReason(room)));

        const quint64 token = call.beginHandoffTargetJoin(true, true);
        QVERIFY(token != 0);
        QVERIFY(call.releaseHandoffTargetFence(token, true, true, true));
        QVERIFY(call.joinForHandoff(room, false, false));
        client.answerPublish();
        Q_EMIT client.sfuJoined(QStringLiteral("@me:x:DEV"), {}, {},
                                QByteArray());
        QVERIFY(!call.handoffTargetFenceHeld());
        QVERIFY(call.microphoneMuted());
        QVERIFY(!call.cameraOn());
        QVERIFY2(client.adds.isEmpty(),
                 "the join intent (false,false) declared a track");

        const auto micAdds = [&client] {
            int count = 0;
            for (const QString &add : client.adds) {
                if (add.startsWith(QStringLiteral("microphone:")))
                    ++count;
            }
            return count;
        };

        call.completeHandoffTargetJoin(token);
        QCOMPARE(call.handoffTargetToken(), quint64(0));
        QCOMPARE(micAdds(), 1);
        QVERIFY(call.microphoneMuted());

        call.setMicrophoneMuted(false);
        QVERIFY(!call.microphoneMuted());
        QCOMPARE(micAdds(), 1);

        call.leave();
        engine.stop();
    }

    void receiveRingTraceCountsRingsAndAliases()
    {
        qputenv("LIGHTNING_CALL_TRACE", "1");
        SfuMediaEngine engine;
        engine.noteParticipantIdentity(QStringLiteral("PA_1"), QStringLiteral("ring1"));
        engine.noteParticipantIdentity(QStringLiteral("PA_2"), QStringLiteral("ring2"));
        engine.noteParticipantIdentity(QStringLiteral("@b:x:B"), QStringLiteral("ring2"));
        QTest::ignoreMessage(QtInfoMsg, "receive rings n= 2 aliases= 4");
        engine.retainReceiveNames({QStringLiteral("ring1"), QStringLiteral("PA_1"),
                                   QStringLiteral("ring2"), QStringLiteral("@b:x:B")});
        QTest::ignoreMessage(QtInfoMsg, "receive rings n= 1 aliases= 1");
        engine.retainReceiveNames({QStringLiteral("ring2")});
        qunsetenv("LIGHTNING_CALL_TRACE");
    }
};

QTEST_MAIN(SfuShareDeclarationTest)
#include "SfuShareDeclarationTest.moc"
