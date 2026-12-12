// The application-owned shared-playback player: it outlives timeline rows,
// loads only a validated local playable source, holds exactly one fetch and
// one pin, claims the existing audible owner and stops on leave, account
// switch, source invalidation or a late result from a retired load.

#include "media/MediaPlaybackController.h"
#include "media/SharedPlaybackController.h"
#include "media/SharedPlaybackPlayer.h"

#include <QAudioOutput>
#include <QDataStream>
#include <QFile>
#include <QMediaPlayer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QVideoSink>
#include <QtTest>

namespace {
const QString ROOM = QStringLiteral("!playback:example.org");
const QString SESSION = QStringLiteral("$session:example.org");
const QString SOURCE = QStringLiteral("$media:example.org");
const QString REV = QStringLiteral(
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
const QString ALICE = QStringLiteral("@alice:example.org");
const QString BOB = QStringLiteral("@bob:example.org");
const QString MID_ID = QStringLiteral("11111111111111111111111111111111");
const QString MEDIA_KEY = QStringLiteral("mk-shared");
constexpr quint64 MAX_MS = 14'400'000;
constexpr quint64 VIEW = 7;

QVariantMap relation()
{
    QVariantMap value;
    value.insert(QStringLiteral("rel_type"), QStringLiteral("m.reference"));
    value.insert(QStringLiteral("event_id"), SESSION);
    return value;
}

QVariantMap control(quint64 clock, qint64 position, bool playing)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("control"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), MID_ID);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("position_ms"), position);
    content.insert(QStringLiteral("playing"), playing);
    content.insert(QStringLiteral("rate_milli"), 1000);
    content.insert(QStringLiteral("m.relates_to"), relation());
    return content;
}

QVariantMap sample(quint64 clock, quint64 seq, qint64 position, bool playing,
                   const QVariantList &replies)
{
    QVariantMap content;
    content.insert(QStringLiteral("v"), 1);
    content.insert(QStringLiteral("kind"), QStringLiteral("sample"));
    content.insert(QStringLiteral("clock"), clock);
    content.insert(QStringLiteral("control_id"), MID_ID);
    content.insert(QStringLiteral("source_revision"), REV);
    content.insert(QStringLiteral("position_ms"), position);
    content.insert(QStringLiteral("sample_seq"), seq);
    content.insert(QStringLiteral("playing"), playing);
    content.insert(QStringLiteral("m.relates_to"), relation());
    if (!replies.isEmpty())
        content.insert(QStringLiteral("replies"), replies);
    return content;
}

QVariantList reply(const QString &nonce)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("request_id"), nonce);
    entry.insert(QStringLiteral("requester_user_id"), ALICE);
    return { entry };
}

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
    explicit Harness()
    {
        controller.setMonotonicClockForTest([this] { return now; });
        controller.setAccount(ALICE, 1);
        player.setAccount(ALICE, 1);
        player.setAudibility(&audibility);
        player.setSharedPlayback(&controller);
        player.setPlayableOpsForTest(
            { [this](const QString &) { return resolved; },
              [this](const QString &) { ++pins; },
              [this](const QString &) { ++unpins; },
              [this](const QString &) { ++cancels; } });
    }

    quint64 join()
    {
        joinGeneration = controller.join(ROOM, SESSION, SOURCE, REV, MAX_MS);
        controller.setViewGeneration(VIEW);
        return joinGeneration;
    }

    quint64 joinAndLoad(const QString &key = MEDIA_KEY)
    {
        join();
        return player.load(joinGeneration, key);
    }

    void deliver(const QString &eventId, const QString &sender,
                 const QVariantMap &content)
    {
        controller.handlePlaybackEvent(ROOM, SESSION, eventId, sender, content,
                                       false, false, VIEW);
    }

    void followPlayback()
    {
        deliver(QStringLiteral("$control:example.org"), BOB,
                control(5, 1'000, true));
        QVERIFY(controller.armFollow());
        const QString nonce = controller.pendingNonce();
        QVERIFY(!nonce.isEmpty());
        deliver(QStringLiteral("$sample:example.org"), BOB,
                sample(5, 1, 1'000, true, reply(nonce)));
    }

    SharedPlaybackController controller;
    MediaPlaybackController audibility;
    qint64 now = 1'000;
    QString resolved;
    int pins = 0;
    int unpins = 0;
    int cancels = 0;
    quint64 joinGeneration = 0;
    SharedPlaybackPlayer player;
};
} // namespace

class SharedPlaybackPlayerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_wav = m_dir.filePath(QStringLiteral("shared.wav"));
        QVERIFY(writeSilentWav(m_wav));
        m_bogus = m_dir.filePath(QStringLiteral("not-media.bin"));
        QFile bogus(m_bogus);
        QVERIFY(bogus.open(QIODevice::WriteOnly));
        QCOMPARE(bogus.write("not a media file"), qint64(16));
    }

    void joinLoadsAPausedSourceWithoutStarting()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
        QCOMPARE(h.pins, 1);
        QCOMPARE(h.unpins, 0);
        QCOMPARE(h.cancels, 0);
    }

    void loadingTheSameSourceAgainDoesNotAddAPin()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        const quint64 first = h.joinAndLoad();
        const quint64 second = h.player.load(h.joinGeneration, MEDIA_KEY);
        QCOMPARE(first, second);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
    }

    void fetchedSourcePinsOnceAndStaysPaused()
    {
        Harness h;
        h.resolved.clear();
        const quint64 generation = h.joinAndLoad();
        QCOMPARE(h.player.fetchState(), QStringLiteral("fetching"));
        QCOMPARE(h.player.pinCountForTest(), 0);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void fetchFailureReportsSourceFailureWithoutPinning()
    {
        Harness h;
        h.resolved.clear();
        const quint64 generation = h.joinAndLoad();
        h.player.handleFetchFailed(MEDIA_KEY, generation,
                                   QStringLiteral("unsupported"));
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
        QVERIFY(!h.player.loaded());
        QVERIFY(h.player.mediaKey().isEmpty());
        QCOMPARE(h.player.fetchState(), QStringLiteral("failed"));
    }

    void replacingALoadedSourceUnpinsItOnce()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QCOMPARE(h.player.pinCountForTest(), 1);

        h.player.load(h.joinGeneration, QStringLiteral("mk-other"));
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.pinCountForTest(), 2);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
    }

    void replacingAPendingFetchCancelsItOnceAndIgnoresItsLateResult()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 oldGeneration = h.player.loadGenerationForTest();

        h.player.load(h.joinGeneration, QStringLiteral("mk-other"));
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);
        QCOMPARE(h.player.pinCountForTest(), 0);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, oldGeneration);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QVERIFY(!h.player.loaded());
    }

    void repeatedUnloadReleasesEachHandleOnce()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.player.unload();
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
        h.player.unload();
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
    }

    void repeatedLifecycleLoopsKeepPinsTimersAndSinksBounded()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
#ifdef Q_OS_LINUX
        const auto rssKb = [] {
            QFile status(QStringLiteral("/proc/self/status"));
            if (!status.open(QIODevice::ReadOnly))
                return qint64(-1);
            const QStringList lines =
                QString::fromUtf8(status.readAll()).split(QLatin1Char('\n'));
            for (const QString &line : lines)
                if (line.startsWith(QStringLiteral("VmRSS:")))
                    return line.section(QLatin1Char(':'), 1)
                        .trimmed()
                        .section(QLatin1Char(' '), 0, 0)
                        .toLongLong();
            return qint64(-1);
        };
#endif
        QMediaPlayer *onlyPlayer = nullptr;
#ifdef Q_OS_LINUX
        qint64 rssBaseline = -1;
#endif
        int pinBaseline = 0;
        int startBaseline = 0;
        for (int i = 0; i < 25; ++i) {
            h.joinAndLoad();
            QVERIFY(h.player.loaded());
            QVERIFY(h.controller.timerActiveForTest());
            QCOMPARE(h.pins - h.unpins, 1);
            if (i == 0)
                onlyPlayer = h.player.player();
            QCOMPARE(h.player.player(), onlyPlayer);

            h.player.load(h.joinGeneration, QStringLiteral("mk-other"));
            QVERIFY(h.player.loaded());
            QCOMPARE(h.pins - h.unpins, 1);

            h.deliver(QStringLiteral("$ctrl-%1:example.org").arg(i), BOB,
                      control(5, 1'000, true));
            QVERIFY(h.controller.armFollow());
            const QString nonce = h.controller.pendingNonce();
            QVERIFY(!nonce.isEmpty());
            const int startsBeforeFollow = h.player.playerStartsForTest();
            h.deliver(QStringLiteral("$sample-%1:example.org").arg(i), BOB,
                      sample(5, 1, 1'000, true, reply(nonce)));
            QCOMPARE(h.player.playerStartsForTest(), startsBeforeFollow + 1);
            QCOMPARE(h.audibility.audibleOwner(), h.player.ownerKey());

            QVideoSink overlay;
            QVERIFY(h.player.attachSink(&overlay));
            QCOMPARE(h.player.attachedSinkCountForTest(), 1);
            QVERIFY(h.player.player()->videoOutput() == &overlay);
            h.player.detachSink(&overlay);
            QCOMPARE(h.player.attachedSinkCountForTest(), 0);
            QVERIFY(h.player.player()->videoOutput()
                    == static_cast<QObject *>(h.player.videoSink()));

            auto *rowSink = new QVideoSink;
            QVERIFY(h.player.attachSink(rowSink));
            delete rowSink;
            QCOMPARE(h.player.attachedSinkCountForTest(), 0);
            QVERIFY(h.player.loaded());
            QCOMPARE(h.pins - h.unpins, 1);
            QCOMPARE(h.player.player(), onlyPlayer);

            const int pausesBeforeCall = h.player.pauseCountForTest();
            h.controller.handleCallStarted();
            QCOMPARE(h.player.pauseCountForTest(), pausesBeforeCall + 1);
            QVERIFY(!h.controller.followArmed());
            const int startsAfterCall = h.player.playerStartsForTest();
            h.controller.handleCallEnded();
            QCOMPARE(h.player.playerStartsForTest(), startsAfterCall);
            QVERIFY(!h.controller.followArmed());

            h.controller.leave();
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Idle);
            QVERIFY(!h.player.loaded());
            QVERIFY(h.player.mediaKey().isEmpty());
            QVERIFY(h.audibility.audibleOwner().isEmpty());
            QVERIFY(!h.controller.timerActiveForTest());
            QCOMPARE(h.pins, h.unpins);
            QCOMPARE(h.cancels, 0);
            QCOMPARE(h.player.attachedSinkCountForTest(), 0);
            QCOMPARE(h.controller.seenEventCount(), 0);
            QCOMPARE(h.controller.candidateCount(), 0);
            if (i == 0) {
#ifdef Q_OS_LINUX
                rssBaseline = rssKb();
#endif
                pinBaseline = h.pins;
                startBaseline = h.player.playerStartsForTest();
#ifdef Q_OS_LINUX
                QVERIFY(rssBaseline > 0);
#endif
            }
        }
        QCOMPARE(h.pins - pinBaseline, 48);
        QCOMPARE(h.player.playerStartsForTest() - startBaseline, 24);
#ifdef Q_OS_LINUX
        const qint64 rssNow = rssKb();
        qInfo() << "lifecycle RSS kB baseline" << rssBaseline << "now" << rssNow;
        QVERIFY(rssNow > 0);
        QVERIFY(rssNow - rssBaseline < 16 * 1024);
#endif
    }

    void destructionReleasesAudibleOwnershipAndThePin()
    {
        MediaPlaybackController audibility;
        int pins = 0;
        int unpins = 0;
        int cancels = 0;
        const QString source = QUrl::fromLocalFile(m_wav).toString();
        {
            SharedPlaybackPlayer player;
            player.setAudibility(&audibility);
            player.setPlayableOpsForTest({
                [source](const QString &) { return source; },
                [&pins](const QString &) { ++pins; },
                [&unpins](const QString &) { ++unpins; },
                [&cancels](const QString &) { ++cancels; },
            });
            player.load(1, MEDIA_KEY);
            player.play();
            QCOMPARE(audibility.audibleOwner(), player.ownerKey());
            QCOMPARE(pins, 1);
        }
        QVERIFY(audibility.audibleOwner().isEmpty());
        QCOMPARE(unpins, 1);
        QCOMPARE(cancels, 0);
    }

    void anImmediateFetchFailureDoesNotLeaveAPendingLoad()
    {
        Harness h;
        h.player.setPlayableOpsForTest({
            [&h](const QString &key) {
                h.player.handleFetchFailed(key, h.player.loadGenerationForTest(),
                                           QStringLiteral("unsupported"));
                return QString{};
            },
            [&h](const QString &) { ++h.pins; },
            [&h](const QString &) { ++h.unpins; },
            [&h](const QString &) { ++h.cancels; },
        });
        h.joinAndLoad();
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(h.player.fetchState(), QStringLiteral("failed"));
        QVERIFY(h.player.mediaKey().isEmpty());
        QCOMPARE(h.pins, 0);
        QCOMPARE(h.cancels, 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
    }

    void leavingDuringSourceResolutionDoesNotRestoreFetching()
    {
        Harness h;
        h.player.setPlayableOpsForTest({
            [&h](const QString &) {
                h.controller.leave();
                return QString{};
            },
            [&h](const QString &) { ++h.pins; },
            [&h](const QString &) { ++h.unpins; },
            [&h](const QString &) { ++h.cancels; },
        });
        h.joinAndLoad();
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QCOMPARE(h.player.fetchState(), QStringLiteral("idle"));
        QVERIFY(h.player.mediaKey().isEmpty());
        QCOMPARE(h.pins, 0);
        QCOMPARE(h.cancels, 1);
        h.player.unload();
        QCOMPARE(h.cancels, 1);
    }

    void leavingWhileResolvingAReadyResultKeepsThePlayerIdle()
    {
        Harness h;
        const quint64 generation = h.joinAndLoad();
        const QString source = QUrl::fromLocalFile(m_wav).toString();
        h.player.setPlayableOpsForTest({
            [&h, source](const QString &) {
                h.controller.leave();
                return source;
            },
            [&h](const QString &) { ++h.pins; },
            [&h](const QString &) { ++h.unpins; },
            [&h](const QString &) { ++h.cancels; },
        });
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
        QCOMPARE(h.player.fetchState(), QStringLiteral("idle"));
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.pins, 0);
        QCOMPARE(h.cancels, 0);
    }

    void remoteSourcesAreNeverHandedToThePlayer()
    {
        Harness h;
        h.resolved = QStringLiteral("https://example.org/media.wav");
        h.joinAndLoad();
        QVERIFY(h.player.player() == nullptr);
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
    }

    void lateResultAfterLeaveStartsNothingAndLeaksNoPin()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 generation = h.player.loadGenerationForTest();

        h.controller.leave();
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Idle);
    }

    void lateResultAfterAccountSwitchStartsNothingAndLeaksNoPin()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 generation = h.player.loadGenerationForTest();

        h.controller.setAccount(BOB, 2);
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QVERIFY(!h.player.loaded());
    }

    void lateResultAfterRedactionStartsNothingAndLeaksNoPin()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 generation = h.player.loadGenerationForTest();

        h.player.handleSourceInvalidated(QStringLiteral("redacted"));
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QVERIFY(!h.player.loaded());
    }

    void remoteEndWhileFetchingCancelsAndRefusesTheLateSource()
    {
        Harness h;
        h.resolved.clear();
        const quint64 generation = h.joinAndLoad();
        QCOMPARE(h.player.fetchState(), QStringLiteral("fetching"));

        QVariantMap end;
        end.insert(QStringLiteral("v"), 1);
        end.insert(QStringLiteral("kind"), QStringLiteral("end"));
        end.insert(QStringLiteral("clock"), 5);
        end.insert(QStringLiteral("control_id"), MID_ID);
        end.insert(QStringLiteral("source_revision"), REV);
        end.insert(QStringLiteral("position_ms"), 0);
        end.insert(QStringLiteral("playing"), false);
        end.insert(QStringLiteral("rate_milli"), 1000);
        end.insert(QStringLiteral("m.relates_to"), relation());
        h.deliver(QStringLiteral("$end:example.org"), BOB, end);

        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);
        QVERIFY(!h.player.loaded());

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QVERIFY(!h.player.loaded());
    }

    void membershipLossWhileFetchingCancelsAndRefusesTheLateSource()
    {
        Harness h;
        h.resolved.clear();
        const quint64 generation = h.joinAndLoad();
        h.controller.handleMembershipLost();
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Ended);
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
    }

    void loadRefusedWhenPlayerAndControllerAccountsDiffer()
    {
        Harness h;
        h.player.setAccount(ALICE, 1);
        h.controller.setAccount(BOB, 2);
        const quint64 generation = h.controller.join(
            ROOM, SESSION, SOURCE, REV, MAX_MS);
        QVERIFY(generation != 0);
        QCOMPARE(h.player.load(generation, MEDIA_KEY), quint64(0));
        QCOMPARE(h.player.fetchState(), QStringLiteral("idle"));
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.pins, 0);
    }

    void sourceInvalidationWhilePlayingStopsAndUnpinsOnce()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.player.pinCountForTest(), 1);

        h.player.handleSourceInvalidated(QStringLiteral("redacted"));
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(h.player.playerStartsForTest(), 1);
    }

    void unloadReleasesAudibleOwnershipOnce()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QCOMPARE(h.audibility.audibleOwner(), h.player.ownerKey());
        h.player.unload();
        QVERIFY(h.audibility.audibleOwner().isEmpty());
        h.player.unload();
        QVERIFY(h.audibility.audibleOwner().isEmpty());
    }

    void followingClaimsTheExistingAudibleOwner()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.audibility.audibleOwner(), h.player.ownerKey());
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
    }

    void anUndecodableSourceEndsInAFiniteFailedState()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_bogus).toString();
        const quint64 generation = h.joinAndLoad();
        QVERIFY(generation != 0);
        QTRY_COMPARE_WITH_TIMEOUT(h.player.fetchState(),
                                  QStringLiteral("failed"), 10000);
        QCOMPARE(h.controller.state(), SharedPlaybackController::State::Error);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QVERIFY(!h.player.loaded());
        QVERIFY(h.player.mediaKey().isEmpty());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
        QCOMPARE(h.pins, 1);
        QCOMPARE(h.unpins, 1);
        QCOMPARE(h.cancels, 0);
    }

    void unloadClearsTheVideoRoute()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QVERIFY(h.player.player());
        QVERIFY(h.player.player()->videoOutput() == static_cast<QObject *>(h.player.videoSink()));

        h.player.unload();
        QVERIFY(h.player.player()->videoOutput() == nullptr);
    }

    void aLateViewTeardownDoesNotRestoreTheClearedSink()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        auto *viewSink = new QVideoSink;
        QVERIFY(h.player.attachSink(viewSink));
        QVERIFY(h.player.player()->videoOutput() == viewSink);

        h.player.unload();
        QVERIFY(h.player.player()->videoOutput() == nullptr);
        delete viewSink;
        QVERIFY(h.player.player()->videoOutput() == nullptr);
    }

    void attachedViewsStackAndReturnToTheOwnedSink()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();
        QVERIFY(mediaPlayer);
        QVERIFY(audio);

        QVideoSink rowSink;
        QVideoSink overlaySink;
        QVERIFY(h.player.attachSink(&rowSink));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(mediaPlayer->videoOutput() == &rowSink);

        QVERIFY(h.player.attachSink(&overlaySink));
        QCOMPARE(h.player.attachedSinkCountForTest(), 2);
        QVERIFY(mediaPlayer->videoOutput() == &overlaySink);
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QVERIFY(mediaPlayer->audioOutput() == audio);

        h.player.detachSink(&overlaySink);
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(mediaPlayer->videoOutput() == &rowSink);

        h.player.detachSink(&rowSink);
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(h.player.videoSink()));
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
    }

    void aDestroyedViewKeepsTheSessionPlayerAndPin()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QMediaPlayer *mediaPlayer = h.player.player();
        QAudioOutput *audio = h.player.audioOutput();
        QCOMPARE(h.player.pinCountForTest(), 1);

        auto *rowSink = new QVideoSink;
        QVERIFY(h.player.attachSink(rowSink));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        delete rowSink;

        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(mediaPlayer->videoOutput() == static_cast<QObject *>(h.player.videoSink()));
        QVERIFY(h.player.player() == mediaPlayer);
        QVERIFY(h.player.audioOutput() == audio);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Following);
        QCOMPARE(h.controller.sessionId(), SESSION);
    }

    void ordinaryMediaTakeoverPausesSharedPlaybackLocally()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.audibility.audibleOwner(), h.player.ownerKey());

        h.audibility.acquire(QStringLiteral("voice\u001f$clip"));
        QCOMPARE(h.audibility.audibleOwner(),
                 QStringLiteral("voice\u001f$clip"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::PausedLocally);
        QVERIFY(h.controller.followArmed());
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(h.controller.sessionId(), SESSION);
    }

    void waitingStartPlaysOnceWhenTheSourceArrives()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        h.player.play(250);
        QCOMPARE(h.player.playerStartsForTest(), 0);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY,
                                     h.player.loadGenerationForTest());
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
    }

    void pauseBeforeReadyCancelsTheWaitingStart()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        h.player.play(250);
        h.player.pause();
        QCOMPARE(h.player.pauseCountForTest(), 1);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY,
                                     h.player.loadGenerationForTest());
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
    }

    void lateFailureAfterReplacementIsIgnored()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 oldGeneration = h.player.loadGenerationForTest();
        h.player.load(h.joinGeneration, QStringLiteral("mk-other"));
        QCOMPARE(h.player.fetchCancelCountForTest(), 1);
        QCOMPARE(h.player.fetchState(), QStringLiteral("fetching"));

        h.player.handleFetchFailed(MEDIA_KEY, oldGeneration,
                                   QStringLiteral("network"));
        QCOMPARE(h.player.fetchState(), QStringLiteral("fetching"));
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::Loading);
        QCOMPARE(h.player.pinCountForTest(), 0);

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(QStringLiteral("mk-other"),
                                     h.player.loadGenerationForTest());
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.playerStartsForTest(), 0);
    }

    void duplicateReadyAndLateFailureAfterLoadAreIgnored()
    {
        Harness h;
        h.resolved.clear();
        h.joinAndLoad();
        const quint64 generation = h.player.loadGenerationForTest();

        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.player.handlePlayableReady(MEDIA_KEY, generation);
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);

        h.player.handlePlayableReady(MEDIA_KEY, generation);
        h.player.handleFetchFailed(MEDIA_KEY, generation,
                                   QStringLiteral("network"));
        QVERIFY(h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 1);
        QCOMPARE(h.player.unpinCountForTest(), 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
        QCOMPARE(h.controller.state(),
                 SharedPlaybackController::State::JoinedPaused);
    }

    void nonLocalSchemesAreNeverHandedToThePlayer()
    {
        const QStringList schemes{
            QStringLiteral("mxc://example.org/media123"),
            QStringLiteral("//example.org/media.wav"),
            QStringLiteral("ftp://example.org/media.wav"),
        };
        for (const QString &scheme : schemes) {
            Harness h;
            h.resolved = scheme;
            h.joinAndLoad();
            QVERIFY(h.player.player() == nullptr);
            QVERIFY(!h.player.loaded());
            QCOMPARE(h.player.pinCountForTest(), 0);
            QCOMPARE(h.player.unpinCountForTest(), 0);
            QCOMPARE(h.player.playerStartsForTest(), 0);
            QCOMPARE(h.controller.state(),
                     SharedPlaybackController::State::Error);
        }
    }

    void zeroGenerationOrEmptyKeyNeverResolves()
    {
        Harness h;
        int resolves = 0;
        h.player.setPlayableOpsForTest({
            [&resolves](const QString &) {
                ++resolves;
                return QString{};
            },
            [&h](const QString &) { ++h.pins; },
            [&h](const QString &) { ++h.unpins; },
            [&h](const QString &) { ++h.cancels; },
        });
        h.join();
        QCOMPARE(h.player.load(0, MEDIA_KEY), quint64(0));
        QCOMPARE(h.player.load(h.joinGeneration, QString()), quint64(0));
        QCOMPARE(resolves, 0);
        QCOMPARE(h.player.fetchState(), QStringLiteral("idle"));
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.pins, 0);
    }

    void staleJoinGenerationIsRefused()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.join();
        const quint64 stale = h.joinGeneration;
        h.controller.leave();
        const quint64 fresh = h.join();
        QVERIFY(fresh != stale);

        QCOMPARE(h.player.load(stale, MEDIA_KEY), quint64(0));
        QCOMPARE(h.player.fetchState(), QStringLiteral("idle"));
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.player.pinCountForTest(), 0);
        QCOMPARE(h.pins, 0);
        QCOMPARE(h.player.playerStartsForTest(), 0);
    }

    void destructionWhileFetchingCancelsOnce()
    {
        int pins = 0;
        int unpins = 0;
        int cancels = 0;
        {
            SharedPlaybackPlayer player;
            player.setPlayableOpsForTest({
                [](const QString &) { return QString{}; },
                [&pins](const QString &) { ++pins; },
                [&unpins](const QString &) { ++unpins; },
                [&cancels](const QString &) { ++cancels; },
            });
            player.load(1, MEDIA_KEY);
            QCOMPARE(player.fetchState(), QStringLiteral("fetching"));
        }
        QCOMPARE(pins, 0);
        QCOMPARE(unpins, 0);
        QCOMPARE(cancels, 1);
    }

    void invalidSinkAttachIsRefusedAndDuplicatesCollapse()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QVERIFY(h.player.player());

        QObject plain;
        QVERIFY(!h.player.attachSink(&plain));
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(!h.player.attachSink(nullptr));

        QVideoSink sink;
        QVERIFY(h.player.attachSink(&sink));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(h.player.attachSink(&sink));
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        QVERIFY(h.player.player()->videoOutput() == &sink);

        h.player.detachSink(&plain);
        QCOMPARE(h.player.attachedSinkCountForTest(), 1);
        h.player.detachSink(&sink);
        QCOMPARE(h.player.attachedSinkCountForTest(), 0);
        QVERIFY(h.player.player()->videoOutput()
                == static_cast<QObject *>(h.player.videoSink()));
    }

    void seekWhileLoadedMovesThePosition()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        QVERIFY(h.player.loaded());
        h.player.seek(500);
        QTRY_COMPARE_WITH_TIMEOUT(h.player.position(), qint64(500), 5000);
    }

    void playerAccountSwitchUnloadsThePlayingSourceOnce()
    {
        Harness h;
        h.resolved = QUrl::fromLocalFile(m_wav).toString();
        h.joinAndLoad();
        h.followPlayback();
        QCOMPARE(h.player.playerStartsForTest(), 1);
        QCOMPARE(h.audibility.audibleOwner(), h.player.ownerKey());

        h.player.setAccount(BOB, 2);
        QVERIFY(!h.player.loaded());
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.fetchCancelCountForTest(), 0);
        QVERIFY(h.audibility.audibleOwner().isEmpty());

        h.player.setAccount(BOB, 2);
        QCOMPARE(h.player.unpinCountForTest(), 1);
        QCOMPARE(h.player.playerStartsForTest(), 1);
    }

private:
    QTemporaryDir m_dir;
    QString m_wav;
    QString m_bogus;
};

QTEST_MAIN(SharedPlaybackPlayerTest)
#include "SharedPlaybackPlayerTest.moc"
