// The shared video view and the expanded overlay borrow the joined session's
// single player, audio output and sink. Destroying a row or closing the
// overlay detaches only that view; it never ends the session or releases the
// source pin, and an explicit Leave clears the sink.

#include "media/MediaPlaybackController.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"

#include <QAudioOutput>
#include <QDataStream>
#include <QFile>
#include <QMediaPlayer>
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
const QString MEDIA_KEY = QStringLiteral("mk-shared-video");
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

struct Harness {
    explicit Harness(const QString &wav)
    {
        controller.setMonotonicClockForTest([this] { return now; });
        controller.setAccount(ALICE, 1);
        player.setAudibility(&audibility);
        player.setSharedPlayback(&controller);
        player.setPlayableOpsForTest(
            { [this, wav](const QString &) {
                  return QUrl::fromLocalFile(wav).toString();
              },
              [this](const QString &) { ++pins; },
              [this](const QString &) { ++unpins; },
              [this](const QString &) { ++cancels; } });
    }

    quint64 joinAndLoad()
    {
        joinGeneration = controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        return player.load(joinGeneration, MEDIA_KEY);
    }

    SharedPlaybackController controller;
    MediaPlaybackController audibility;
    SharedPlaybackPlayer player;
    qint64 now = 1'000;
    int pins = 0;
    int unpins = 0;
    int cancels = 0;
    quint64 joinGeneration = 0;
};

class FakeMediaBridge : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
signals:
    void eventMediaInvalidated(const QString &roomId, const QString &eventId);
    void saveFinished(bool ok, const QString &message, const QString &mediaKey);
};

class FakeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *mediaBridge READ mediaBridge CONSTANT)
public:
    explicit FakeApp(QObject *parent = nullptr) : QObject(parent) {}
    QObject *mediaBridge() const { return &m_bridge; }
    QObject *bridgeObject() { return &m_bridge; }

private:
    mutable FakeMediaBridge m_bridge;
};

struct Scene {
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> root;
    QQuickWindow *window = nullptr;
    QObject *overlay = nullptr;
    QStringList warnings;
};

const char *kSceneQml = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    id: window
    width: 900
    height: 640
    visible: true

    SharedPlaybackVideo {
        id: view
        objectName: "sharedVideoView"
        anchors.left: parent.left
        anchors.top: parent.top
        width: 320
        height: 240
        player: sharedPlayer
    }

    VideoViewerOverlay {
        id: overlay
        objectName: "sharedVideoOverlay"
    }

    function openShared() { overlay.openForShared(sharedPlayer) }
    function closeShared() { overlay.close() }
    function setOverlayMediaKey(k) { overlay.mediaKey = k }
    function overlayOpened() { return overlay.opened }
    function destroyView() { view.destroy() }
    function rebindDetachedView() {
        view.attached = false
        view.player = null
        view.player = sharedPlayer
    }
    function attachView() { view.attached = true }
}
)QML";

bool makeScene(SharedPlaybackPlayer &player, Scene &scene, FakeApp *app = nullptr)
{
    scene.engine = std::make_unique<QQmlEngine>();
    QObject::connect(scene.engine.get(), &QQmlEngine::warnings,
                     scene.engine.get(), [&scene](const QList<QQmlError> &errors) {
                         for (const auto &error : errors)
                             scene.warnings << error.toString();
                     });
    scene.engine->rootContext()->setContextProperty("sharedPlayer", &player);
    if (app)
        scene.engine->rootContext()->setContextProperty("app", app);
    QQmlComponent component(scene.engine.get());
    component.setData(kSceneQml, QUrl(QStringLiteral("sharedplaybackscene.qml")));
    scene.root.reset(component.create());
    if (!scene.root)
        return false;
    scene.window = qobject_cast<QQuickWindow *>(scene.root.get());
    if (!scene.window)
        return false;
    if (!QTest::qWaitForWindowExposed(scene.window))
        return false;
    scene.overlay = scene.window->findChild<QObject *>(
        QStringLiteral("sharedVideoOverlay"));
    return scene.overlay != nullptr;
}

QQuickItem *named(Scene &scene, const QString &name)
{
    return scene.window ? scene.window->findChild<QQuickItem *>(name) : nullptr;
}

QVariant callValue(QObject *object, const char *method)
{
    QVariant result;
    QMetaObject::invokeMethod(object, method, Q_RETURN_ARG(QVariant, result));
    return result;
}

bool callBool(QObject *object, const char *method)
{
    return callValue(object, method).toBool();
}
} // namespace

class SharedPlaybackVideoQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_wav = m_dir.filePath(QStringLiteral("shared.wav"));
        QVERIFY(writeSilentWav(m_wav));
    }

    void aRowViewAttachesAndDetachesWithoutOwningThePlayer()
    {
        Harness h(m_wav);
        QVERIFY(h.joinAndLoad());
        QTRY_VERIFY(h.player.player());
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);

        Scene scene;
        QVERIFY2(makeScene(h.player, scene), "the shared video scene did not load");
        QVERIFY2(scene.warnings.isEmpty(),
                 qPrintable(scene.warnings.join(QLatin1Char('\n'))));

        QQuickItem *viewOutput = named(scene, QStringLiteral("sharedPlaybackVideoOutput"));
        QVERIFY(viewOutput);
        QTRY_VERIFY(mediaPlayer->videoOutput()
                    == static_cast<QObject *>(viewOutput));
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);

        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "destroyView"));
        QTRY_COMPARE(h.player.attachedSinkCountForTest(), 0);
        QTRY_VERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(h.player.videoSink()));
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QCOMPARE(h.controller.sessionId(), SESSION);
    }

    void aRedactedVideoClosesOnlyItsOwnOverlay()
    {
        Harness h(m_wav);
        QVERIFY(h.joinAndLoad());
        QTRY_VERIFY(h.player.player());
        FakeApp app;
        Scene scene;
        QVERIFY2(makeScene(h.player, scene, &app), "the shared video scene did not load");
        QVERIFY(scene.warnings.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "openShared"));
        QTRY_VERIFY(callBool(scene.overlay, "overlayOpened"));
        QVERIFY(QMetaObject::invokeMethod(
            scene.root.get(), "setOverlayMediaKey",
            Q_ARG(QVariant, QVariant(QStringLiteral("$video:example.org")))));

        QVERIFY(QMetaObject::invokeMethod(
            app.bridgeObject(), "eventMediaInvalidated", Qt::DirectConnection,
            Q_ARG(QString, ROOM),
            Q_ARG(QString, QStringLiteral("$other:example.org"))));
        QVERIFY(callBool(scene.overlay, "overlayOpened"));

        QVERIFY(QMetaObject::invokeMethod(
            app.bridgeObject(), "eventMediaInvalidated", Qt::DirectConnection,
            Q_ARG(QString, ROOM),
            Q_ARG(QString, QStringLiteral("$video:example.org"))));
        QTRY_VERIFY(!callBool(scene.overlay, "overlayOpened"));
    }

    void aDetachedViewCanBindAndReattach()
    {
        Harness h(m_wav);
        QVERIFY(h.joinAndLoad());
        Scene scene;
        QVERIFY(makeScene(h.player, scene));
        QQuickItem *viewOutput = named(scene, QStringLiteral("sharedPlaybackVideoOutput"));
        QVERIFY(viewOutput);
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();
        QTRY_VERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(viewOutput));

        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "rebindDetachedView"));
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(h.player.videoSink()));
        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "attachView"));
        QTRY_VERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(viewOutput));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(scene.warnings, QStringList{});
    }

    void aViewCreatedBeforeLoadTracksLaterLoads()
    {
        Harness h(m_wav);
        Scene scene;
        QVERIFY(makeScene(h.player, scene));
        QQuickItem *viewOutput = named(scene, QStringLiteral("sharedPlaybackVideoOutput"));
        QVERIFY(viewOutput);
        QVERIFY(!h.player.loaded());

        QVERIFY(h.joinAndLoad());
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();
        QVERIFY(mediaPlayer);
        QTRY_VERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(viewOutput));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);

        h.controller.leave();
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(mediaPlayer->videoOutput() == nullptr);
        QCOMPARE(h.player.unpinCountForTest(), 1);

        QVERIFY(h.joinAndLoad());
        QTRY_VERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(viewOutput));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QCOMPARE(h.player.pinCountForTest(), 2);
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(scene.warnings, QStringList{});
    }

    void theOverlayBorrowsTheSinkAndLeavesTheSessionOnClose()
    {
        Harness h(m_wav);
        QVERIFY(h.joinAndLoad());
        QTRY_VERIFY(h.player.player());
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();

        Scene scene;
        QVERIFY(makeScene(h.player, scene));
        QQuickItem *viewOutput = named(scene, QStringLiteral("sharedPlaybackVideoOutput"));
        QVERIFY(viewOutput);
        QTRY_VERIFY(mediaPlayer->videoOutput()
                    == static_cast<QObject *>(viewOutput));

        QTRY_VERIFY(h.player.seekable());
        h.player.seek(500);
        QTRY_VERIFY(qAbs(h.player.position() - 500) < 150);
        const qint64 before = h.player.position();

        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "openShared"));
        QTRY_VERIFY(callBool(scene.root.get(), "overlayOpened"));
        QQuickItem *overlayOutput = named(scene, QStringLiteral("videoViewerOutput"));
        QVERIFY(overlayOutput);
        QTRY_VERIFY(mediaPlayer->videoOutput()
                    == static_cast<QObject *>(overlayOutput));
        QCOMPARE(h.player.attachedSinkCountForTest(), 2);
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);

        QVERIFY(QMetaObject::invokeMethod(scene.root.get(), "closeShared"));
        QTRY_VERIFY(!callBool(scene.root.get(), "overlayOpened"));
        QTRY_VERIFY(mediaPlayer->videoOutput()
                    == static_cast<QObject *>(viewOutput));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.mediaKey(), MEDIA_KEY);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QVERIFY(qAbs(h.player.position() - before) < 250);
        QCOMPARE(h.controller.sessionId(), SESSION);
        QVERIFY(h.controller.state() != SharedPlaybackController::State::Idle);
        QVERIFY(h.controller.state() != SharedPlaybackController::State::Ended);
        QCOMPARE(scene.warnings, QStringList{});

        h.controller.leave();
        QTRY_VERIFY(mediaPlayer->videoOutput() == nullptr);
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
    }

private:
    QTemporaryDir m_dir;
    QString m_wav;
};

QTEST_MAIN(SharedPlaybackVideoQmlTest)
#include "SharedPlaybackVideoQmlTest.moc"
