// The invitation card and joined-player bar: source-menu eligibility, a Join
// that only loads paused, explicit Follow, local pause, seek and Leave without
// an unintended player start.

#include "app/AppController.h"
#include "matrix/MatrixClient.h"
#include "media/MediaPlaybackController.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"
#include "storage/InMemorySecretStore.h"
#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

#include <QAudioOutput>
#include <QDataStream>
#include <QFile>
#include <QMediaPlayer>
#include <QSettings>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QUrl>
#include <QVideoSink>
#include <QtTest>

#include <memory>

namespace {
const QString ROOM = QStringLiteral("!playback:example.org");
const QString SESSION = QStringLiteral("$session:example.org");
const QString SOURCE = QStringLiteral("$media:example.org");
const QString REV = QStringLiteral(
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
const QString ALICE = QStringLiteral("@alice:example.org");
const QString MEDIA_KEY = QStringLiteral("mk-shared-qml");
constexpr quint64 MAX_MS = 14'400'000;

bool writeSilentWav(const QString &path)
{
    const quint32 rate = 8000;
    const quint32 dataBytes = rate * 2;
    QByteArray out;
    QDataStream stream(&out, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream.writeRawData("RIFF", 4);
    stream << quint32(36 + dataBytes);
    stream.writeRawData("WAVE", 4);
    stream.writeRawData("fmt ", 4);
    stream << quint32(16) << quint16(1) << quint16(1) << rate << (rate * 2)
           << quint16(2) << quint16(16);
    stream.writeRawData("data", 4);
    stream << dataBytes;
    out.append(QByteArray(int(dataBytes), '\0'));
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(out) == out.size();
}

QVariantMap eligibleSource(const QString &kind, bool isVoice = false)
{
    return {
        { QStringLiteral("eligible"), true },
        { QStringLiteral("category"), QStringLiteral("eligible") },
        { QStringLiteral("reason"), QString() },
        { QStringLiteral("accountId"), ALICE },
        { QStringLiteral("roomId"), ROOM },
        { QStringLiteral("eventId"), SOURCE },
        { QStringLiteral("mediaKey"), MEDIA_KEY },
        { QStringLiteral("kind"), kind },
        { QStringLiteral("revision"), REV },
        { QStringLiteral("operationId"), REV },
        { QStringLiteral("seekability"), QStringLiteral("verified") },
        { QStringLiteral("filename"), QStringLiteral("clip.wav") },
        { QStringLiteral("durationMs"), 1000 },
        { QStringLiteral("isVoice"), isVoice },
        { QStringLiteral("spoiler"), false },
    };
}

QVariantMap refusedSource(const QString &category, const QString &reason,
                          const QString &kind = QString())
{
    return {
        { QStringLiteral("eligible"), false },
        { QStringLiteral("category"), category },
        { QStringLiteral("reason"), reason },
        { QStringLiteral("kind"), kind },
    };
}

struct Harness {
    explicit Harness(const QString &wav)
    {
        controller.setMonotonicClockForTest([this] { return now; });
        controller.setAccount(ALICE, 1);
        player.setAudibility(&audibility);
        player.setSharedPlayback(&controller);
        player.setPlayableOpsForTest(
            { [wav](const QString &) {
                  return QUrl::fromLocalFile(wav).toString();
              },
              [this](const QString &) { ++pins; },
              [this](const QString &) { ++unpins; },
              [this](const QString &) { ++cancels; } });
    }

    SharedPlaybackController controller;
    MediaPlaybackController audibility;
    SharedPlaybackPlayer player;
    qint64 now = 1'000;
    int pins = 0;
    int unpins = 0;
    int cancels = 0;
};

struct Scene {
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> root;
    QQuickWindow *window = nullptr;
    QObject *card = nullptr;
    QObject *bar = nullptr;
    QObject *timelineStub = nullptr;
    QStringList warnings;
};

const char *kSceneQml = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    id: window
    width: 900
    height: 620
    visible: true

    QtObject {
        id: timelineStub
        objectName: "timelineStub"
        property int recorded: 0
        property string lastEvent: ""
        property string lastOperation: ""
        property bool lastSeekable: false
        function recordSharedPlaybackSeekability(eventId, operationId, seekable) {
            recorded++
            lastEvent = eventId
            lastOperation = operationId
            lastSeekable = seekable
            return true
        }
    }

    SharedPlaybackCard {
        id: card
        objectName: "sharedPlaybackCard"
        anchors.left: parent.left
        anchors.top: parent.top
        controller: sharedController
        player: sharedPlayer
        timelineModel: timelineStub
        source: sourceMap
        sessionId: session
        roomId: room
    }

    SharedPlaybackBar {
        id: bar
        objectName: "sharedPlaybackBar"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: card.bottom
        controller: sharedController
        player: sharedPlayer
        timelineModel: timelineStub
        shown: true
    }
}
)QML";

bool makeScene(Harness &h, const QVariantMap &source, Scene &scene)
{
    scene.engine = std::make_unique<QQmlEngine>();
    QObject::connect(scene.engine.get(), &QQmlEngine::warnings,
                     scene.engine.get(), [&scene](const QList<QQmlError> &errors) {
                         for (const auto &error : errors)
                             scene.warnings << error.toString();
                     });
    scene.engine->rootContext()->setContextProperty("sharedController",
                                                    &h.controller);
    scene.engine->rootContext()->setContextProperty("sharedPlayer", &h.player);
    scene.engine->rootContext()->setContextProperty("sourceMap", source);
    scene.engine->rootContext()->setContextProperty("session", SESSION);
    scene.engine->rootContext()->setContextProperty("room", ROOM);
    QQmlComponent component(scene.engine.get());
    component.setData(kSceneQml, QUrl(QStringLiteral("sharedplaybackqml.qml")));
    scene.root.reset(component.create());
    if (!scene.root)
        return false;
    scene.window = qobject_cast<QQuickWindow *>(scene.root.get());
    if (!scene.window)
        return false;
    if (!QTest::qWaitForWindowExposed(scene.window))
        return false;
    scene.card = scene.window->findChild<QObject *>(
        QStringLiteral("sharedPlaybackCard"));
    scene.bar = scene.window->findChild<QObject *>(
        QStringLiteral("sharedPlaybackBar"));
    scene.timelineStub = scene.window->findChild<QObject *>(
        QStringLiteral("timelineStub"));
    return scene.card && scene.bar && scene.timelineStub;
}

QVariantMap menuEntry(QObject *card, const QVariantMap &source)
{
    QVariant out;
    const bool invoked = QMetaObject::invokeMethod(
        card, "menuEntry", Q_RETURN_ARG(QVariant, out),
        Q_ARG(QVariant, QVariant::fromValue(source)));
    return invoked ? out.toMap() : QVariantMap{ { "invoked", false } };
}

QVariant call(QObject *object, const char *method)
{
    QVariant out;
    QMetaObject::invokeMethod(object, method, Q_RETURN_ARG(QVariant, out));
    return out;
}

bool callBool(QObject *object, const char *method)
{
    return call(object, method).toBool();
}

bool invokeWithNumber(QObject *object, const char *method, qint64 value)
{
    QVariant out;
    return QMetaObject::invokeMethod(object, method,
                                     Q_RETURN_ARG(QVariant, out),
                                     Q_ARG(QVariant, value))
           && out.toBool();
}

bool propBool(QObject *object, const char *name)
{
    return object->property(name).toBool();
}

QQuickItem *named(Scene &scene, const QString &name)
{
    return scene.window ? scene.window->findChild<QQuickItem *>(name) : nullptr;
}

} // namespace

class SharedPlaybackQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_wav = m_dir.filePath(QStringLiteral("shared.wav"));
        QVERIFY(writeSilentWav(m_wav));
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("shared-playback-qml-test"));
    }

    void init()
    {
        QSettings().clear();
        QSettings().sync();
    }

    void sourceMenuCoversAudioVideoVoiceAndUnsupportedSources()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));

        const QVariantMap audio = menuEntry(scene.card,
                                            eligibleSource(QStringLiteral("audio")));
        QCOMPARE(audio.value(QStringLiteral("visible")).toBool(), true);
        QCOMPARE(audio.value(QStringLiteral("enabled")).toBool(), true);
        QCOMPARE(audio.value(QStringLiteral("action")).toString(),
                 QStringLiteral("Listen together"));

        QVariantMap voiceSource = eligibleSource(QStringLiteral("audio"), true);
        const QVariantMap voice = menuEntry(scene.card, voiceSource);
        QCOMPARE(voice.value(QStringLiteral("action")).toString(),
                 QStringLiteral("Listen together"));

        const QVariantMap video = menuEntry(scene.card,
                                            eligibleSource(QStringLiteral("video")));
        QCOMPARE(video.value(QStringLiteral("action")).toString(),
                 QStringLiteral("Watch together"));
        QCOMPARE(video.value(QStringLiteral("video")).toBool(), true);

        const QVariantMap image = menuEntry(
            scene.card,
            refusedSource(QStringLiteral("unsupported"), QStringLiteral("image"),
                          QStringLiteral("image")));
        QCOMPARE(image.value(QStringLiteral("visible")).toBool(), true);
        QCOMPARE(image.value(QStringLiteral("enabled")).toBool(), false);
        QVERIFY(image.value(QStringLiteral("reason")).toString().contains(
            QStringLiteral("Images")));

        const QVariantMap file = menuEntry(
            scene.card,
            refusedSource(QStringLiteral("unsupported"),
                          QStringLiteral("unknown_file")));
        QCOMPARE(file.value(QStringLiteral("enabled")).toBool(), false);
        QVERIFY(file.value(QStringLiteral("reason")).toString().contains(
            QStringLiteral("file type")));

        const QVariantMap spoiler = menuEntry(
            scene.card,
            refusedSource(QStringLiteral("not_ready"), QStringLiteral("spoiler"),
                          QStringLiteral("audio")));
        QCOMPARE(spoiler.value(QStringLiteral("visible")).toBool(), true);
        QCOMPARE(spoiler.value(QStringLiteral("enabled")).toBool(), false);
        QVERIFY(spoiler.value(QStringLiteral("reason")).toString().contains(
            QStringLiteral("spoiler"), Qt::CaseInsensitive));
    }

    void joinLoadsPausedAndNeverStartsSound()
    {
        Harness h(m_wav);
        Scene scene;
        QVariantMap source = eligibleSource(QStringLiteral("audio"));
        source.insert(QStringLiteral("eligible"), false);
        source.insert(QStringLiteral("category"),
                      QStringLiteral("not_ready"));
        source.insert(QStringLiteral("reason"),
                      QStringLiteral("seekability_pending"));
        source.insert(QStringLiteral("seekability"),
                      QStringLiteral("pending"));
        QVERIFY(makeScene(h, source, scene));

        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.playing(), false);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.pins, 1);

        QTRY_VERIFY(scene.timelineStub->property("recorded").toInt() > 0);
        QTRY_VERIFY(scene.timelineStub->property("lastSeekable").toBool());
        QCOMPARE(scene.timelineStub->property("lastEvent").toString(), SOURCE);
        QCOMPARE(scene.timelineStub->property("lastOperation").toString(), REV);
        QCOMPARE(h.controller.sourceSeekable(), true);
        QCOMPARE(h.player.seekable(), true);
        QQuickItem *unavailable = named(
            scene, QStringLiteral("sharedPlaybackUnavailableLabel"));
        QVERIFY(unavailable);
        QCOMPARE(unavailable->property("visible").toBool(), false);

        QCOMPARE(callBool(scene.card, "follow"), true);
        QCOMPARE(h.controller.followArmed(), true);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.player.playerStartsForTest(), 0);
    }

    void nonseekableSourceCannotFollow()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        QTRY_VERIFY(scene.timelineStub->property("lastSeekable").toBool());

        h.controller.setSourceSeekable(false);
        call(scene.card, "recordSeekability");
        QCOMPARE(h.controller.sourceSeekable(), true);
        h.controller.setSourceSeekable(false);
        QCOMPARE(callBool(scene.card, "follow"), false);
        QCOMPARE(h.controller.lastError(), QStringLiteral("nonseekable"));
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(callBool(scene.bar, "followEnabled"), false);
        QCOMPARE(callBool(scene.bar, "playEnabled"), true);
    }

    void pendingStartClearsOnLogoutAndAccountSwitch()
    {
        const QString alice = QStringLiteral("@alice:one.example");
        const QString bob = QStringLiteral("@bob:two.example");
        AppController app(
            AppController::MockBackend, false,
            [](QObject *parent) -> std::unique_ptr<SecretStore> {
                return std::make_unique<InMemorySecretStore>(parent);
            });
        QVERIFY(app.settings()->saveSession(
            QStringLiteral("https://one.example"), alice,
            QStringLiteral("ALICEDEV"), QStringLiteral("alice-token-fixture")));
        QVERIFY(app.settings()->saveSession(
            QStringLiteral("https://two.example"), bob,
            QStringLiteral("BOBDEV"), QStringLiteral("bob-token-fixture")));
        app.switchToAccount(alice);
        QTRY_VERIFY(!app.accountSwitching());

        app.primeSharedPlaybackStartForTest(
            4242, ROOM, SOURCE, eligibleSource(QStringLiteral("audio")));
        QVERIFY(app.sharedPlaybackStartPendingForTest());
        QCOMPARE(app.sharedPlaybackStartOpIdForTest(), quint64(4242));

#ifdef ENABLE_RUST_SDK_BACKEND
        if (auto *rust = app.findChild<RustSdkMatrixClient *>()) {
            rust->retireOperationsForTest();
            rust->invalidateLifecycleForTest();
        }
#endif
        app.switchToAccount(bob);
        QTRY_VERIFY(!app.accountSwitching());
        QVERIFY(!app.sharedPlaybackStartPendingForTest());
        QCOMPARE(app.sharedPlaybackStartOpIdForTest(), quint64(0));
        QVERIFY(app.sharedPlaybackInvitation().isEmpty());

        app.primeSharedPlaybackStartForTest(
            7777, ROOM, SOURCE, eligibleSource(QStringLiteral("audio")));
        QCOMPARE(app.sharedPlaybackStartOpIdForTest(), quint64(7777));
        app.clearSharedPlaybackInvitation();
        QVERIFY(!app.sharedPlaybackStartPendingForTest());
    }

    void expiredInvitationCannotJoin()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        scene.card->setProperty("invitationAgeMs", double(MAX_MS + 1));

        QCOMPARE(propBool(scene.card, "canJoin"), false);
        QCOMPARE(callBool(scene.card, "join"), false);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.controller.sessionId(), QString());
    }

    void barEnablesControlsOnlyAfterJoinAndSourceLoad()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));

        QCOMPARE(callBool(scene.bar, "playEnabled"), false);
        QCOMPARE(callBool(scene.bar, "followEnabled"), false);
        QCOMPARE(propBool(scene.bar, "usable"), false);
        QVERIFY(!named(scene, QStringLiteral("sharedPlaybackSeek"))->isEnabled());

        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        QCOMPARE(propBool(scene.bar, "usable"), true);
        QCOMPARE(callBool(scene.bar, "playEnabled"), true);
        QTRY_VERIFY(callBool(scene.bar, "followEnabled"));
    }

    void barPlayPauseSeekAndLeaveDriveOnlyTheJoinedSession()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("video")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        QTRY_VERIFY(callBool(scene.bar, "followEnabled"));

        QCOMPARE(callBool(scene.bar, "toggleFollowLocal"), true);
        QCOMPARE(h.controller.followArmed(), true);
        QCOMPARE(h.player.playerStartsForTest(), 0);

        QCOMPARE(callBool(scene.bar, "togglePlayPause"), true);
        QTRY_COMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.controller.playing(), true);

        QVERIFY(invokeWithNumber(scene.bar, "seekTo", 500));
        QCOMPARE(h.controller.positionMs(), qint64(500));

        QCOMPARE(callBool(scene.bar, "togglePlayPause"), true);
        QTRY_COMPARE(h.controller.playing(), false);
        QCOMPARE(h.player.playerStartsForTest(), 1);

        call(scene.bar, "leave");
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QCOMPARE(h.controller.sessionId(), QString());
        QCOMPARE(h.player.loaded(), false);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.unpins, 1);
        QCOMPARE(h.player.playerStartsForTest(), 1);
    }

    void pauseLocallyStopsAndResumeRestartsOnlyOnExplicitAction()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());

        QCOMPARE(callBool(scene.bar, "togglePlayPause"), true);
        QTRY_COMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
        QTRY_VERIFY(callBool(scene.bar, "followEnabled"));
        QCOMPARE(callBool(scene.bar, "toggleFollowLocal"), true);
        QCOMPARE(h.controller.followArmed(), true);

        QCOMPARE(callBool(scene.bar, "toggleFollowLocal"), true);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::PausedLocally);
        QCOMPARE(call(scene.bar, "followText").toString(),
                 QStringLiteral("Resume following"));

        QCOMPARE(h.player.playerStartsForTest(), 1);

        QCOMPARE(callBool(scene.bar, "toggleFollowLocal"), true);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
        QTRY_COMPARE(h.player.playerStartsForTest(), 2);
    }

    void endedAndDisconnectedStatesDisableControls()
    {
        {
            Harness h(m_wav);
            Scene scene;
            QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
            QCOMPARE(callBool(scene.card, "join"), true);
            QTRY_VERIFY(h.player.loaded());
            QVERIFY(h.controller.publishEnd());
            QTRY_COMPARE(h.controller.state(),
                         SharedPlaybackController::State::Ended);
            QCOMPARE(callBool(scene.bar, "playEnabled"), false);
            QCOMPARE(callBool(scene.bar, "followEnabled"), false);
            QCOMPARE(propBool(scene.bar, "usable"), false);
            QCOMPARE(named(scene, QStringLiteral("sharedPlaybackLeave"))
                         ->property("enabled").toBool(), true);
        }
        {
            Harness h(m_wav);
            Scene scene;
            QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
            QCOMPARE(callBool(scene.card, "join"), true);
            QTRY_VERIFY(h.player.loaded());
            h.controller.handleDisconnected();
            QTRY_COMPARE(h.controller.state(),
                         SharedPlaybackController::State::Disconnected);
            QCOMPARE(callBool(scene.bar, "playEnabled"), false);
            QCOMPARE(callBool(scene.bar, "followEnabled"), false);
            QCOMPARE(invokeWithNumber(scene.bar, "seekTo", 500), false);
        }
    }

    void errorStateDisablesControlsAndExplains()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        const quint64 generation =
            h.controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(generation != 0);
        h.controller.sourceFailed(generation, QStringLiteral("decode"));
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(callBool(scene.bar, "playEnabled"), false);
        QCOMPARE(callBool(scene.bar, "followEnabled"), false);
        QCOMPARE(propBool(scene.bar, "usable"), false);
        QVERIFY(scene.bar->property("statusText").toString().contains(
            QStringLiteral("could not be played")));
    }

    void messageDelegateOffersTheDescriptorDrivenMenu()
    {
        QFile file(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString delegate = QString::fromUtf8(file.readAll());
        QVERIFY(delegate.contains(QStringLiteral("sharedPlaybackStartMenuItem")));
        QVERIFY(delegate.contains(
            QStringLiteral("sharedPlaybackUnavailableMenuItem")));
        QVERIFY(delegate.contains(QStringLiteral("sharedPlaybackSource(")));
        QVERIFY(delegate.contains(QStringLiteral("startSharedPlayback(")));
        QVERIFY(delegate.contains(QStringLiteral("sharedPlaybackInvitation")));
    }

private:
    QTemporaryDir m_dir;
    QString m_wav;
};

QTEST_MAIN(SharedPlaybackQmlTest)
#include "SharedPlaybackQmlTest.moc"
