#include "calls/CallMediaStatusFormat.h"
#include "calls/RtcController.h"
#include "calls/SfuCallController.h"
#include "calls/SfuMediaEngine.h"
#include "matrix/RustSdkMatrixClient.h"
#include "app/SettingsManager.h"

#include <QSignalSpy>
#include <QVideoFrame>
#include <QVideoSink>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {
QString env(const char *name)
{
    return QString::fromLocal8Bit(qgetenv(name));
}

QString lightningBinary()
{
    const QString sibling = QCoreApplication::applicationDirPath()
        + QStringLiteral("/lightning-matrix");
    if (QFileInfo(sibling).isExecutable())
        return sibling;
    return QStandardPaths::findExecutable(QStringLiteral("lightning-matrix"));
}

struct MediaStatusRun {
    bool started = false;
    int exitCode = -1;
    QString out;
    QString err;
};

MediaStatusRun runMediaStatus(const QString &seamValue = QString())
{
    MediaStatusRun r;
    QProcess p;
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    e.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    e.remove(QStringLiteral("LIGHTNING_TEST_CALL_MEDIA_LANES"));
    if (!seamValue.isEmpty())
        e.insert(QStringLiteral("LIGHTNING_TEST_CALL_MEDIA_LANES"),
                 seamValue);
    p.setProcessEnvironment(e);
    p.start(lightningBinary(), {QStringLiteral("--call-media-status")});
    if (!p.waitForStarted(5000) || !p.waitForFinished(120000))
        return r;
    r.started = true;
    r.exitCode = p.exitCode();
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());
    return r;
}

QStringList verdictLines(const QString &out)
{
    QStringList lines;
    for (const QString &line : out.split(QLatin1Char('\n'))) {
        if (line.startsWith(QStringLiteral("1:1 call engine: "))
            || line.startsWith(QStringLiteral("group call (SFU) engine: "))
            || line.startsWith(QStringLiteral("RESULT: "))
            || line.startsWith(QStringLiteral("STATUS PROBE: ")))
            lines << line;
    }
    return lines;
}
}

class CallLiveDiagnostic : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        m_storePath = env("LIGHTNING_LIVE_STORE");
        if (m_storePath.isEmpty()) {
            QVERIFY(m_store.isValid());
            m_storePath = m_store.path();
        }
        QDir().mkpath(m_storePath);
        qputenv("XDG_DATA_HOME", m_storePath.toUtf8());
        qputenv("XDG_CONFIG_HOME", m_storePath.toUtf8());
        QLoggingCategory::setFilterRules(
            QStringLiteral("lightning.calls*.debug=true\n"
                           "lightning.rtc*.debug=true\n"));
    }

    void mixedStateReportsBothLanesAndKeepsThePackageContract()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus legacy{ms::LaneState::MissingPlugin,
                                    QStringLiteral("webrtcbin")};
        const ms::LaneStatus sfu{ms::LaneState::Available, {}};
        QCOMPARE(ms::laneStatusText(legacy),
                 QStringLiteral("unavailable (missing GStreamer element "
                                "webrtcbin)"));
        QCOMPARE(ms::laneStatusText(sfu), QStringLiteral("available"));
        QCOMPARE(ms::packageResult(sfu),
                 QStringLiteral("calls can be placed and answered."));
        QCOMPARE(ms::exitCode(sfu), 0);
    }

    void mixedStateReportsBothLanesAndFailsThePackageContract()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus legacy{ms::LaneState::Available, {}};
        const ms::LaneStatus sfu{ms::LaneState::MissingPlugin,
                                 QStringLiteral("vp8enc")};
        QCOMPARE(ms::laneStatusText(legacy), QStringLiteral("available"));
        QCOMPARE(ms::laneStatusText(sfu),
                 QStringLiteral("unavailable (missing GStreamer element "
                                "vp8enc)"));
        QCOMPARE(ms::packageResult(sfu),
                 QStringLiteral("calls will be refused by this build."));
        QCOMPARE(ms::exitCode(sfu), 1);
    }

    void notBuiltAndMissingPluginReadDifferently()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus notBuilt{ms::LaneState::NotBuilt, {}};
        QCOMPARE(ms::laneStatusText(notBuilt),
                 QStringLiteral("not built into this binary"));
        const ms::LaneStatus missing{ms::LaneState::MissingPlugin,
                                     QStringLiteral("webrtcbin")};
        QCOMPARE(ms::laneStatusText(missing),
                 QStringLiteral("unavailable (missing GStreamer element "
                                "webrtcbin)"));
        QCOMPARE(ms::packageResult(notBuilt),
                 QStringLiteral("calls will be refused by this build."));
        QCOMPARE(ms::exitCode(notBuilt), 1);
    }

    void runtimeUnavailableIsAFullTranscript()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus runtime{ms::LaneState::RuntimeUnavailable, {}};
        QCOMPARE(ms::laneLine(QStringLiteral("1:1 call engine"), runtime),
                 QStringLiteral("1:1 call engine: unavailable (the media "
                                "runtime did not initialise)\n"));
        QCOMPARE(ms::laneLine(QStringLiteral("group call (SFU) engine"),
                              runtime),
                 QStringLiteral("group call (SFU) engine: unavailable (the "
                                "media runtime did not initialise)\n"));
        QCOMPARE(ms::packageResult(runtime),
                 QStringLiteral("calls will be refused by this build."));
        QCOMPARE(ms::exitCode(runtime), 1);
        QVERIFY2(ms::statusProbeNotice().contains(
                     QStringLiteral("STATUS PROBE: no call was placed")),
                 qUtf8Printable(ms::statusProbeNotice()));
        QVERIFY2(ms::statusProbeNotice().contains(
                     QStringLiteral("Runtime probes skipped")),
                 qUtf8Printable(ms::statusProbeNotice()));
    }

    void bothLanesAvailableExitZeroAndSayItIsOnlyAProbe()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus available{ms::LaneState::Available, {}};
        QCOMPARE(ms::exitCode(available), 0);
        QCOMPARE(ms::packageResult(available),
                 QStringLiteral("calls can be placed and answered."));
    }

    void productionLaneMappingKeepsReasonsFinite()
    {
        namespace ms = lightning::calls::media_status;
        const ms::LaneStatus available =
            ms::laneFromProbe(true, QString());
        QVERIFY(available.state == ms::LaneState::Available);
        QVERIFY(available.detail.isEmpty());

        const ms::LaneStatus colon =
            ms::laneFromProbe(false, QStringLiteral("missing_element:webrtcbin"));
        QVERIFY(colon.state == ms::LaneState::MissingPlugin);
        QCOMPARE(colon.detail, QStringLiteral("webrtcbin"));

        const ms::LaneStatus underscore = ms::laneFromProbe(
            false, QStringLiteral("missing_element_vp8enc"));
        QVERIFY(underscore.state == ms::LaneState::MissingPlugin);
        QCOMPARE(underscore.detail, QStringLiteral("vp8enc"));

        const ms::LaneStatus init =
            ms::laneFromProbe(false, QStringLiteral("gstreamer_init_failed"));
        QVERIFY(init.state == ms::LaneState::RuntimeUnavailable);
        QVERIFY(init.detail.isEmpty());

        const ms::LaneStatus hostile = ms::laneFromProbe(
            false, QStringLiteral("missing_element:/home/alice/secret"));
        QVERIFY(hostile.state == ms::LaneState::RuntimeUnavailable);
        QVERIFY(hostile.detail.isEmpty());
        QVERIFY2(!ms::laneStatusText(hostile).contains(QStringLiteral("alice")),
                 qUtf8Printable(ms::laneStatusText(hostile)));
    }

    void theRealProbeUsesTheProductionLaneFormat()
    {
        const MediaStatusRun r = runMediaStatus();
        QVERIFY2(r.started, qUtf8Printable("the built binary did not run: " + r.err));
        const QString lane = QStringLiteral(
            "(?m)^%1: (available|"
            "unavailable \\(missing GStreamer element [A-Za-z0-9_-]+\\)|"
            "unavailable \\(the media runtime did not initialise\\)|"
            "not built into this binary)$");
        QVERIFY2(QRegularExpression(lane.arg(
                     QStringLiteral("1:1 call engine"))).match(r.out).hasMatch(),
                 qUtf8Printable(r.out));
        QVERIFY2(QRegularExpression(lane.arg(
                     QStringLiteral("group call \\(SFU\\) engine")))
                     .match(r.out).hasMatch(),
                 qUtf8Printable(r.out));
        QVERIFY2(r.out.contains(QStringLiteral(
                     "RESULT: calls can be placed and answered."))
                     || r.out.contains(QStringLiteral(
                         "RESULT: calls will be refused by this build.")),
                 qUtf8Printable(r.out));
        QVERIFY2(r.out.contains(QStringLiteral("STATUS PROBE: no call was placed")),
                 qUtf8Printable(r.out));
    }

    void theFormerOverrideCannotChangeTheShippedProbe()
    {
        const MediaStatusRun plain = runMediaStatus();
        const MediaStatusRun forced = runMediaStatus(
            QStringLiteral("legacy=available;sfu=available;ECHOED-MARKER-1234"));
        QVERIFY2(plain.started,
                 qUtf8Printable("the built binary did not run: " + plain.err));
        QVERIFY2(forced.started,
                 qUtf8Printable("the built binary did not run: " + forced.err));
        QCOMPARE(verdictLines(forced.out), verdictLines(plain.out));
        QCOMPARE(forced.exitCode, plain.exitCode);
        QVERIFY2(!forced.out.contains(QStringLiteral("ECHOED-MARKER-1234")),
                 qUtf8Printable(forced.out));
        QVERIFY2(!forced.out.contains(QStringLiteral("legacy=available")),
                 qUtf8Printable(forced.out));
    }

    void aRealCallCarriesMedia()
    {
        if (env("LIGHTNING_LIVE_USER").isEmpty()
            || env("LIGHTNING_LIVE_ROOM").isEmpty()) {
            QSKIP("live call diagnostic: set LIGHTNING_LIVE_* to run");
        }
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        RtcController rtc;
        SfuCallController group;
        SfuMediaEngine engine;

        QString whyNot;
        if (!SfuMediaEngine::runtimeAvailable(&whyNot))
            QSKIP(qPrintable(QStringLiteral("no media runtime: %1").arg(whyNot)));
        engine.setTestSourceMode(true);

        client.setCallMediaCapable(true);
        rtc.setClient(&client);
        // The same encryption resolver the app installs. Without it every room
        // reads as encrypted (the fail-closed default), and an unencrypted
        // room's media would be dropped as undecryptable.
        rtc.setEncryptionResolver([&client](const QString &roomId) {
            if (roomId.isEmpty())
                return RtcController::RoomEncryption::Unknown;
            const RoomInfo room = client.roomInfo(roomId);
            if (room.id.isEmpty() || !room.encryptionKnown)
                return RtcController::RoomEncryption::Unknown;
            return room.encrypted ? RtcController::RoomEncryption::Yes
                                  : RtcController::RoomEncryption::No;
        });
        rtc.setMediaAvailable(true);
        rtc.setMediaEncryptionAvailable(true);
        group.setClient(&client);
        group.setRtcController(&rtc);
        group.setMediaEngine(&engine);

        QSignalSpy loggedIn(&client, &MatrixClient::loginSucceeded);
        const bool restoring = client.restoreSession();
        if (!restoring) {
            client.login(env("LIGHTNING_LIVE_HOMESERVER"),
                         env("LIGHTNING_LIVE_USER"),
                         env("LIGHTNING_LIVE_PASSWORD"));
        }
        QVERIFY2(loggedIn.wait(60000),
                 restoring ? "session restore failed" : "login failed");
        qInfo() << (restoring ? "restored a saved session (no login spent)"
                              : "logged in");
        client.startSync();
        qInfo() << "logged in; syncing";

        const QString room = env("LIGHTNING_LIVE_ROOM");
        QTest::qWait(15000);

        rtc.discover(room);
        rtc.refresh(room);
        QTRY_VERIFY_WITH_TIMEOUT(!rtc.focusUrlFor(room).isEmpty()
                                     || rtc.joinBlockReason(room)
                                            != QLatin1String("undiscovered"),
                                 30000);
        qInfo() << "join block =" << rtc.joinBlockReason(room)
                << "focus known =" << !rtc.focusUrlFor(room).isEmpty();

        QSignalSpy failed(&group, &SfuCallController::callFailed);
        const bool withVideo = env("LIGHTNING_LIVE_VIDEO") == QLatin1String("1");
        bool joined = false;
        for (int attempt = 0; attempt < 20 && !joined; ++attempt) {
            joined = group.join(room, withVideo);
            if (!joined)
                QTest::qWait(3000);
        }
        qInfo() << "join() returned" << joined << "lastError" << group.lastError();
        QVERIFY2(joined, qPrintable(group.lastError()));

        if (env("LIGHTNING_LIVE_SCREEN") == QLatin1String("1")) {
            QTRY_VERIFY_WITH_TIMEOUT(
                group.stateInt()
                    == static_cast<int>(SfuCallController::State::Connected),
                45000);
            const bool shared = group.startScreenShare(0);
            qInfo() << "screen share started:" << shared;
        }

        bool holdOk = false;
        const int hold = env("LIGHTNING_LIVE_HOLD_MS").toInt(&holdOk);
        QTest::qWait(holdOk && hold > 0 ? hold : 40000);
        qInfo() << "participants json:" << group.participants();

        QVideoSink sink;
        int framesRendered = 0;
        connect(&sink, &QVideoSink::videoFrameChanged, this,
                [&framesRendered](const QVideoFrame &) { ++framesRendered; });
        QString remote;
        for (const QVariant &row : group.participants()) {
            const QVariantMap p = row.toMap();
            if (!p.value(QStringLiteral("local")).toBool()) {
                remote = p.value(QStringLiteral("identity")).toString();
                break;
            }
        }
        if (!remote.isEmpty()) {
            group.attachVideoSink(remote, &sink);
            QTest::qWait(8000);
            group.detachSink(&sink);
            qInfo() << "frames RENDERED on an attached sink:" << framesRendered;
        }

        qInfo() << "=== RESULT ==="
                << "state=" << group.stateInt()
                << "participants=" << group.participantCount()
                << "encrypted=" << group.mediaEncrypted()
                << "framesEncrypted=" << engine.framesEncrypted()
                << "framesDecrypted=" << engine.framesDecrypted()
                << "framesDropped=" << engine.framesDropped()
                << "lastError=" << group.lastError();
        for (const QList<QVariant> &row : failed)
            qWarning() << "callFailed:" << row.value(0).toString();

        group.leave();
        QTest::qWait(2000);

        QVERIFY2(engine.framesEncrypted() > 0,
                 "our own media never reached the wire");
        if (!remote.isEmpty() && withVideo) {
            QVERIFY2(framesRendered > 0,
                     "remote video decrypted but never reached an attached "
                     "sink: the routing key the tile waits on does not match "
                     "the one the engine routes under");
        }
        if (group.participantCount() > 1) {
            QVERIFY2(engine.framesDecrypted() > 0,
                     qPrintable(QStringLiteral(
                         "media arrived from %1 peer(s) and none decrypted; "
                         "dropped=%2")
                                    .arg(group.participantCount() - 1)
                                    .arg(engine.framesDropped())));
        }
    }

private:
    QTemporaryDir m_store;
    QString m_storePath;
};

QTEST_MAIN(CallLiveDiagnostic)
#include "CallLiveDiagnostic.moc"
