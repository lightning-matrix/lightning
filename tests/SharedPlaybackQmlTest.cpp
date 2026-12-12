// The invitation card and joined-player bar: source-menu eligibility, a Join
// that only loads paused, explicit Follow, local pause, seek and Leave without
// an unintended player start.

#include "app/AppController.h"
#include "matrix/MatrixClient.h"
#include "media/MediaPlaybackController.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"
#include "storage/InMemorySecretStore.h"

#include <QAccessible>
#include <QAudioOutput>
#include <QDataStream>
#include <QFile>
#include <QMediaPlayer>
#include <QSettings>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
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
const QString BOB = QStringLiteral("@bob:example.org");
constexpr quint64 VIEW = 7;
const QString CONTROL_ID = QStringLiteral("11111111111111111111111111111111");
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

QVariantMap relation()
{
    return {
        { QStringLiteral("rel_type"), QStringLiteral("m.reference") },
        { QStringLiteral("event_id"), SESSION },
    };
}

QVariantMap control(quint64 clock, qint64 position, bool playing)
{
    return {
        { QStringLiteral("v"), 1 },
        { QStringLiteral("kind"), QStringLiteral("control") },
        { QStringLiteral("clock"), clock },
        { QStringLiteral("control_id"), CONTROL_ID },
        { QStringLiteral("source_revision"), REV },
        { QStringLiteral("position_ms"), position },
        { QStringLiteral("playing"), playing },
        { QStringLiteral("rate_milli"), 1000 },
        { QStringLiteral("m.relates_to"), relation() },
    };
}

class FakeRoomInfo final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList members READ members NOTIFY membersChanged)
public:
    QString displayName;
    QVariantList members() const { return m_members; }
    void setMembers(const QVariantList &members)
    {
        if (m_members == members)
            return;
        m_members = members;
        Q_EMIT membersChanged();
    }
    Q_INVOKABLE QVariantMap memberFor(const QString &userId,
                                      const QString &) const
    {
        if (userId == BOB && !displayName.isEmpty())
            return QVariantMap{
                { QStringLiteral("displayName"), displayName } };
        return {};
    }
Q_SIGNALS:
    void membersChanged();
private:
    QVariantList m_members;
};

class FakeApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *roomInfo READ roomInfo CONSTANT)
public:
    explicit FakeApp(FakeRoomInfo *info) : m_info(info) {}
    QObject *roomInfo() const { return m_info; }
private:
    FakeRoomInfo *m_info = nullptr;
};

struct Harness {
    explicit Harness(const QString &wav)
    {
        controller.setMonotonicClockForTest([this] { return now; });
        controller.setAccount(ALICE, 1);
        player.setAccount(ALICE, 1);
        player.setAudibility(&audibility);
        player.setSharedPlayback(&controller);
        resolvedUrl = QUrl::fromLocalFile(wav).toString();
        player.setPlayableOpsForTest(
            { [this](const QString &) {
                  return resolveReady ? resolvedUrl : QString();
              },
              [this](const QString &) { ++pins; },
              [this](const QString &) { ++unpins; },
              [this](const QString &) { ++cancels; } });
    }

    void deliverControl(quint64 clock, const QString &sender, qint64 position,
                        bool playing, const QString &eventId)
    {
        controller.handlePlaybackEvent(ROOM, SESSION, eventId, sender,
                                       control(clock, position, playing),
                                       false, false, VIEW);
    }

    SharedPlaybackController controller;
    MediaPlaybackController audibility;
    SharedPlaybackPlayer player;
    FakeRoomInfo fakeRoomInfo;
    FakeApp fakeApp{ &fakeRoomInfo };
    QString resolvedUrl;
    bool resolveReady = true;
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
    property bool mirrorLayout: false
    LayoutMirroring.enabled: mirrorLayout
    LayoutMirroring.childrenInherit: true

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
        video: sourceMap && sourceMap.kind === "video"
        title: sourceMap && sourceMap.filename ? sourceMap.filename : ""
    }
}
)QML";

bool makeScene(Harness &h, const QVariantMap &source, Scene &scene,
               const QString &memberName = QString())
{
    scene.engine = std::make_unique<QQmlEngine>();
    QObject::connect(scene.engine.get(), &QQmlEngine::warnings,
                     scene.engine.get(), [&scene](const QList<QQmlError> &errors) {
                         for (const auto &error : errors)
                             scene.warnings << error.toString();
                     });
    h.fakeRoomInfo.displayName = memberName;
    scene.engine->rootContext()->setContextProperty("app", &h.fakeApp);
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

QRectF sceneRect(QQuickItem *item)
{
    return QRectF(item->mapToScene(QPointF(0, 0)),
                  QSizeF(item->width(), item->height()));
}

QString accessibleName(QObject *object)
{
    QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(object);
    return iface ? iface->text(QAccessible::Name) : QString();
}

QString accessibleDescription(QObject *object)
{
    QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(object);
    return iface ? iface->text(QAccessible::Description) : QString();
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

    void barNamesTheAuthenticatedControlSender()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene,
                          QStringLiteral("Bob")));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);
        QCOMPARE(scene.bar->property("controllerText").toString(), QString());

        h.deliverControl(5, BOB, 1000, true,
                         QStringLiteral("$control-one:example.org"));
        QTRY_COMPARE(scene.bar->property("controllerName").toString(),
                     QStringLiteral("Bob"));
        QTRY_COMPARE(scene.bar->property("controllerText").toString(),
                     QStringLiteral("Last control from Bob"));
        QVERIFY(accessibleDescription(scene.bar).contains(
            QStringLiteral("Last control from Bob")));

        h.fakeRoomInfo.displayName = QStringLiteral("Robert");
        h.fakeRoomInfo.setMembers(QVariantList{
            QVariantMap{ { QStringLiteral("userId"), BOB } } });
        QTRY_COMPARE(scene.bar->property("controllerName").toString(),
                     QStringLiteral("Robert"));
        QTRY_COMPARE(scene.bar->property("controllerText").toString(),
                     QStringLiteral("Last control from Robert"));

        h.deliverControl(6, ALICE, 0, false,
                         QStringLiteral("$control-two:example.org"));
        QTRY_COMPARE(scene.bar->property("controllerText").toString(),
                     QStringLiteral("Last control from you"));
    }

    void maliciousTitlesAndSenderNamesStayPlainText()
    {
        const QString hostileTitle =
            QStringLiteral("<b>Clip</b><img src=x onerror=alert(1)>");
        const QString hostileName =
            QStringLiteral("<img src=x onerror=alert(2)>");
        QVariantMap source = eligibleSource(QStringLiteral("audio"));
        source.insert(QStringLiteral("filename"), hostileTitle);

        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, source, scene, hostileName));
        scene.card->setProperty("inviterName", hostileName);
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);
        h.deliverControl(5, BOB, 1000, true,
                         QStringLiteral("$control-hostile:example.org"));

        auto *title = named(scene, QStringLiteral("sharedPlaybackTitleLabel"));
        auto *status = named(scene, QStringLiteral("sharedPlaybackStatusText"));
        auto *cardSource = named(scene, QStringLiteral("sharedPlaybackCardSource"));
        QVERIFY(title && status && cardSource);
        QCOMPARE(title->property("text").toString(), hostileTitle);
        QCOMPARE(title->property("textFormat").toInt(), int(Qt::PlainText));
        QTRY_VERIFY(status->property("text").toString().contains(hostileName));
        QCOMPARE(status->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(cardSource->property("text").toString().contains(hostileName));
        QCOMPARE(cardSource->property("textFormat").toInt(), int(Qt::PlainText));
    }

    void keyboardReachesEveryControlAndFocusSurvivesStatusChanges()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("video")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);

        auto *follow = named(scene, QStringLiteral("sharedPlaybackFollowControl"));
        auto *play = named(scene, QStringLiteral("sharedPlaybackPlayPause"));
        auto *seek = named(scene, QStringLiteral("sharedPlaybackSeek"));
        auto *expand = named(scene, QStringLiteral("sharedPlaybackExpand"));
        auto *leave = named(scene, QStringLiteral("sharedPlaybackLeave"));
        QVERIFY(follow && play && seek && expand && leave);
        for (QQuickItem *item : { follow, play, seek, expand, leave }) {
            QVERIFY2(item->isVisible(), qPrintable(item->objectName()));
            QVERIFY2(item->property("focusPolicy").toInt() != Qt::NoFocus,
                     qPrintable(item->objectName()));
            QVERIFY2(!accessibleName(item).isEmpty(),
                     qPrintable(item->objectName()));
        }

        follow->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(follow->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_VERIFY(h.controller.followArmed());

        play->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(play->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_COMPARE(h.player.playerStartsForTest(), 1);

        play->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(play->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_VERIFY(!h.controller.playing());
        QVERIFY(invokeWithNumber(scene.bar, "seekTo", 0));
        QTRY_COMPARE(h.controller.positionMs(), qint64(0));

        seek->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(seek->hasActiveFocus());
        QTRY_VERIFY(seek->isEnabled());
        const qint64 beforeSeek = h.controller.positionMs();
        QTest::keyClick(scene.window, Qt::Key_Right);
        QTRY_COMPARE(h.controller.positionMs(), beforeSeek + 1000);

        leave->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(leave->hasActiveFocus());
        h.controller.handleDisconnected();
        QTRY_COMPARE(h.controller.state(),
                     SharedPlaybackController::State::Disconnected);
        QVERIFY2(leave->hasActiveFocus(),
                 "a status change must not move keyboard focus");

        h.now += 1000;
        h.controller.tick(h.now);
        QVERIFY2(leave->hasActiveFocus(),
                 "a heartbeat update must not steal keyboard focus");
    }

    void cardJoinAndLeaveReturnKeyboardFocus()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        auto *join = named(scene, QStringLiteral("sharedPlaybackJoinButton"));
        auto *follow = named(scene, QStringLiteral("sharedPlaybackFollowButton"));
        auto *leave = named(scene, QStringLiteral("sharedPlaybackLeaveButton"));
        QVERIFY(join && follow && leave);

        join->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(join->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_VERIFY(h.player.loaded());
        QTRY_VERIFY2(follow->hasActiveFocus(),
                     "Join must hand focus to Follow");

        leave->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(leave->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_COMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QTRY_VERIFY(join->isVisible());
        QTRY_VERIFY2(join->hasActiveFocus(),
                     "Leave must return focus to Join");
    }

    void cardJoinReturnsFocusAfterAsynchronousLoad()
    {
        Harness h(m_wav);
        h.resolveReady = false;
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        auto *join = named(scene, QStringLiteral("sharedPlaybackJoinButton"));
        auto *follow = named(scene, QStringLiteral("sharedPlaybackFollowButton"));
        QVERIFY(join && follow);

        join->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(join->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QVERIFY(!h.player.loaded());
        QVERIFY(!follow->isEnabled());
        QVERIFY(!follow->hasActiveFocus());

        h.resolveReady = true;
        h.player.handlePlayableReady(MEDIA_KEY,
                                      h.player.loadGenerationForTest());
        QTRY_VERIFY(h.player.loaded());
        QTRY_VERIFY2(follow->hasActiveFocus(),
                     "Join must retry Follow focus once the load enables it");
    }

    void barLeaveReturnsKeyboardFocusToTheCard()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);

        auto *cardJoin = named(scene, QStringLiteral("sharedPlaybackJoinButton"));
        auto *barLeave = named(scene, QStringLiteral("sharedPlaybackLeave"));
        auto *bar = named(scene, QStringLiteral("sharedPlaybackBar"));
        QVERIFY(cardJoin && barLeave && bar);

        barLeave->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(barLeave->hasActiveFocus());
        QTest::keyClick(scene.window, Qt::Key_Return);
        QTRY_COMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QTRY_VERIFY(!bar->isVisible());
        QTRY_VERIFY(cardJoin->isVisible());
        QTRY_VERIFY2(cardJoin->hasActiveFocus(),
                     "Bar Leave must return focus to the card Join button");
    }

    void narrowLargeTextAndRtlKeepControlsOnScreen()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("video")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);

        scene.window->resize(480, 700);
        QQmlExpression scale(qmlContext(scene.bar), scene.bar,
                             QStringLiteral("AppTheme.textScale = 1.5"));
        QCOMPARE(scale.evaluate().toDouble(), 1.5);
        scene.window->setProperty("mirrorLayout", true);
        QTest::qWait(50);

        auto *bar = named(scene, QStringLiteral("sharedPlaybackBar"));
        QVERIFY(bar);
        const QRectF bounds = sceneRect(bar);
        QVERIFY(bounds.width() > 0 && bounds.height() > 0);
        for (const QString &name :
             { QStringLiteral("sharedPlaybackFollowControl"),
               QStringLiteral("sharedPlaybackPlayPause"),
               QStringLiteral("sharedPlaybackSeek"),
               QStringLiteral("sharedPlaybackExpand"),
               QStringLiteral("sharedPlaybackLeave") }) {
            QQuickItem *item = named(scene, name);
            QVERIFY2(item && item->isVisible(), qPrintable(name));
            const QRectF rect = sceneRect(item);
            QVERIFY2(rect.width() > 0 && rect.height() > 0, qPrintable(name));
            QVERIFY2(bounds.adjusted(-1, -1, 1, 1).contains(rect),
                     qPrintable(name + " is clipped"));
            QVERIFY2(!accessibleName(item).isEmpty(), qPrintable(name));
        }

        QQmlExpression restore(qmlContext(scene.bar), scene.bar,
                               QStringLiteral("AppTheme.textScale = 1.0"));
        restore.evaluate();
    }

    void accessibleNamesDescribeTheCardAndBar()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h, eligibleSource(QStringLiteral("audio")), scene));
        QCOMPARE(callBool(scene.card, "join"), true);
        QTRY_VERIFY(h.player.loaded());
        h.controller.setViewGeneration(VIEW);
        h.deliverControl(5, BOB, 1000, false,
                         QStringLiteral("$control-a11y:example.org"));

        QVERIFY(accessibleName(scene.bar).contains(
            QStringLiteral("Shared playback")));
        QVERIFY(accessibleDescription(scene.bar).contains(
            QStringLiteral("Joined. Playback is paused.")));
        QVERIFY(accessibleName(scene.card).contains(
            QStringLiteral("Listen together")));
        QVERIFY(accessibleName(scene.card).contains(
            QStringLiteral("clip.wav")));
        QCOMPARE(accessibleName(named(scene,
                                      QStringLiteral("sharedPlaybackSeek"))),
                 QStringLiteral("Playback position"));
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
