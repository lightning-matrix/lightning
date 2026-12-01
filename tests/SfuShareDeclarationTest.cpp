#include "calls/CallFrameCryptor.h"
#include "calls/RtcController.h"
#include "calls/ScreenCastPortal.h"
#include "calls/SfuCallController.h"
#include "calls/SfuMediaEngine.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/RtcSession.h"

#include <QLoggingCategory>
#include <QScopeGuard>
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

class SessionClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    bool supportsMatrixRtc() const override { return true; }
    quint64 rtcSession(const QString &, bool) override
    {
        return lastSessionOp = ++ops;
    }
    quint64 ops = 1000;
    quint64 lastSessionOp = 0;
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

    KeyedCall()
    {
        rtc.setClient(&client);
        call.setClient(&client);
        call.setRtcController(&rtc);
        call.setMediaEngine(&engine);
        call.setMembershipForTest(room, QString());
        call.setCallStateForTest(SfuCallController::State::Connected);
    }
    void members(const QList<QPair<QString, QString>> &devices)
    {
        RtcSessionData session;
        session.roomId = room;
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
        rtc.refresh(room);
        Q_EMIT client.rtcSessionReceived(client.lastSessionOp, session);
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

private slots:
    void initTestCase()
    {
        qputenv("LIGHTNING_SHARE_GPU", "0");
        QString whyNot;
        if (!SfuMediaEngine::runtimeAvailable(&whyNot))
            QSKIP(qPrintable(whyNot));
    }
    void cleanup() { useHardware(false); }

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
        f.members({{a, QStringLiteral("ADEV")}, {early, QStringLiteral("E")}});

        const QString stranger = QStringLiteral("@late:x");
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

    void aMissingDecoderAndAnUnsupportedShapeHaveDifferentReasons()
    {
        const auto restore = qScopeGuard(
            [] { qunsetenv("LIGHTNING_RECEIVE_VIDEO_CODEC"); });
        if (!SfuMediaEngine::firstMissingElement(
                 {QByteArrayLiteral("rtpvp8depay"),
                  QByteArrayLiteral("vp8dec")}).isEmpty())
            QSKIP("no VP8 receive chain to stand in for a present decoder");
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
        QCOMPARE(reason, QStringLiteral("missing_plugin"));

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
        QVERIFY2(log.contains(QStringLiteral("reason= \"missing_plugin\"")),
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
