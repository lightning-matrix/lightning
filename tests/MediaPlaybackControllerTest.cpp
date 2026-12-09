#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <limits>

#include "media/MediaPlaybackController.h"

class MediaPlaybackControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void acquireTransfersOwnership()
    {
        MediaPlaybackController c;
        QSignalSpy changed(&c, &MediaPlaybackController::audibleOwnerChanged);
        QCOMPARE(c.audibleOwner(), QString());

        c.acquire(QStringLiteral("$amediaA"));
        QCOMPARE(c.audibleOwner(), QStringLiteral("$amediaA"));
        QVERIFY(c.owns(QStringLiteral("$amediaA")));
        QCOMPARE(changed.count(), 1);

        c.acquire(QStringLiteral("$bmediaB"));
        QCOMPARE(c.audibleOwner(), QStringLiteral("$bmediaB"));
        QVERIFY(!c.owns(QStringLiteral("$amediaA")));
        QCOMPARE(changed.count(), 2);

        c.acquire(QStringLiteral("$bmediaB"));
        QCOMPARE(changed.count(), 2);
        c.acquire(QString());
        QCOMPARE(changed.count(), 2);
    }

    void releaseIsOwnerChecked()
    {
        MediaPlaybackController c;
        c.acquire(QStringLiteral("owner1"));
        c.acquire(QStringLiteral("owner2"));

        c.release(QStringLiteral("owner1"));
        QCOMPARE(c.audibleOwner(), QStringLiteral("owner2"));

        c.release(QStringLiteral("owner2"));
        QCOMPARE(c.audibleOwner(), QString());
    }

    void stopAllClearsAndBumpsGeneration()
    {
        MediaPlaybackController c;
        c.acquire(QStringLiteral("owner"));
        const int genBefore = c.stopGeneration();
        QSignalSpy changed(&c, &MediaPlaybackController::audibleOwnerChanged);

        c.stopAll();
        QCOMPARE(c.audibleOwner(), QString());
        QCOMPARE(c.stopGeneration(), genBefore + 1);
        QCOMPARE(changed.count(), 1);

        c.stopAll();
        QCOMPARE(c.stopGeneration(), genBefore + 2);
        QCOMPARE(changed.count(), 2);
    }

    void aStoppedVideoIsRememberedWhereItWas()
    {
        MediaPlaybackController c;
        QSignalSpy changed(&c,
                           &MediaPlaybackController::resumePositionsChanged);
        const QString key = QStringLiteral("$video:example.org");
        QCOMPARE(c.videoResumePosition(key), qint64(0));
        QVERIFY(!c.videoFinished(key));

        const int revision = c.resumeRevision();
        c.rememberVideoPosition(key, 55000, 180000);
        QCOMPARE(c.videoResumePosition(key), qint64(55000));
        QVERIFY(!c.videoFinished(key));
        QCOMPARE(changed.count(), 1);
        QVERIFY(c.resumeRevision() != revision);

        c.rememberVideoPosition(key, 55000, 180000);
        QCOMPARE(changed.count(), 1);

        c.rememberVideoPosition(key, MediaPlaybackController::kMinResumeMs - 1,
                                180000);
        QCOMPARE(c.videoResumePosition(key), qint64(0));
        QCOMPARE(changed.count(), 2);

        c.rememberVideoPosition(key, 179000, 180000);
        QCOMPARE(c.videoResumePosition(key), qint64(0));
        QVERIFY(c.videoFinished(key));

        c.rememberVideoPosition(key, 90000, 180000);
        QVERIFY(!c.videoFinished(key));
        QCOMPARE(c.videoResumePosition(key), qint64(90000));

        c.rememberVideoPosition(QStringLiteral("$short"), 0, 1500);
        QVERIFY(!c.videoFinished(QStringLiteral("$short")));
        c.rememberVideoPosition(QStringLiteral("$short"), 1400, 1500);
        QVERIFY(c.videoFinished(QStringLiteral("$short")));

        c.rememberVideoPosition(key, 179000, 0);
        QCOMPARE(c.videoResumePosition(key), qint64(179000));

        const int before = changed.count();
        c.rememberVideoPosition(QString(), 55000, 180000);
        c.markVideoFinished(QString());
        QCOMPARE(changed.count(), before);
        QVERIFY(!c.videoFinished(QString()));
    }

    void stopAllKeepsPositionsAndTheAccountForgetsThem()
    {
        MediaPlaybackController c;
        c.rememberVideoPosition(QStringLiteral("a"), 55000, 180000);
        c.markVideoFinished(QStringLiteral("b"));
        c.stopAll();
        QCOMPARE(c.videoResumePosition(QStringLiteral("a")), qint64(55000));
        QVERIFY(c.videoFinished(QStringLiteral("b")));

        QSignalSpy changed(&c,
                           &MediaPlaybackController::resumePositionsChanged);
        c.forgetResumePositions();
        QCOMPARE(c.videoResumePosition(QStringLiteral("a")), qint64(0));
        QVERIFY(!c.videoFinished(QStringLiteral("b")));
        QCOMPARE(changed.count(), 1);
        c.forgetResumePositions();
        QCOMPARE(changed.count(), 1);
    }

    void theResumeStoreIsBounded()
    {
        MediaPlaybackController c;
        const int cap = MediaPlaybackController::kMaxResumeEntries;
        for (int i = 0; i < cap; ++i)
            c.rememberVideoPosition(QStringLiteral("k%1").arg(i), 10000 + i,
                                    0);
        c.rememberVideoPosition(QStringLiteral("k0"), 20000, 0);
        QCOMPARE(c.videoResumePosition(QStringLiteral("k0")), qint64(20000));
        QCOMPARE(c.videoResumePosition(QStringLiteral("k1")), qint64(10001));
        c.rememberVideoPosition(QStringLiteral("new"), 30000, 0);
        QCOMPARE(c.videoResumePosition(QStringLiteral("k0")), qint64(0));
        QCOMPARE(c.videoResumePosition(QStringLiteral("k1")), qint64(10001));
        QCOMPARE(c.videoResumePosition(QStringLiteral("new")), qint64(30000));
        c.forgetVideoPosition(QStringLiteral("k1"));
        c.rememberVideoPosition(QStringLiteral("again"), 30000, 0);
        QCOMPARE(c.videoResumePosition(QStringLiteral("k2")), qint64(10002));
    }

    void aPickedTrackIsKeptPerVideoUntilTheAccountGoes()
    {
        MediaPlaybackController c;
        const QString key = QStringLiteral("$video:example.org");
        QCOMPARE(c.videoTracks(key), (QVariantList{-1, -2}));
        c.rememberVideoTracks(key, 1, 0);
        QCOMPARE(c.videoTracks(key), (QVariantList{1, 0}));
        QCOMPARE(c.videoTracks(QStringLiteral("$other")), (QVariantList{-1, -2}));
        c.rememberVideoTracks(key, 1, -1);
        QCOMPARE(c.videoTracks(key), (QVariantList{1, -1}));
        c.stopAll();
        QCOMPARE(c.videoTracks(key), (QVariantList{1, -1}));
        c.forgetResumePositions();
        QCOMPARE(c.videoTracks(key), (QVariantList{-1, -2}));
    }

    void aBookmarkClampsToTheClipAndSurvivesReopen()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("media-bookmarks.json"));
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$voice:example.org");
        {
            MediaPlaybackController c;
            QSignalSpy changed(&c,
                               &MediaPlaybackController::mediaBookmarksChanged);
            c.openMediaBookmarksFor(path);
            QCOMPARE(changed.count(), 1);
            QCOMPARE(c.mediaBookmarkCount(room, event), 0);
            QVERIFY(c.addMediaBookmark(room, event, 90000, 60000,
                                       QStringLiteral("the decision")));
            QCOMPARE(c.mediaBookmarkCount(room, event), 1);
            const QVariantMap saved =
                c.mediaBookmarks(room, event).constFirst().toMap();
            QCOMPARE(saved.value(QStringLiteral("positionMs")).toLongLong(),
                     qint64(60000));
            QCOMPARE(c.mediaBookmarkPosition(room, event, 0, 30000),
                     qint64(30000));
            QVERIFY(!c.addMediaBookmark(room, event, -1, 60000));
            QVERIFY(!c.addMediaBookmark(QStringLiteral("room"), event, 1, 2));
            QVERIFY(!c.addMediaBookmark(room, QStringLiteral("event"), 1, 2));
        }
        MediaPlaybackController reopened;
        reopened.openMediaBookmarksFor(path);
        QCOMPARE(reopened.mediaBookmarkCount(room, event), 1);
        const QVariantMap saved =
            reopened.mediaBookmarks(room, event).constFirst().toMap();
        QCOMPARE(saved.value(QStringLiteral("positionMs")).toLongLong(),
                 qint64(60000));
        QCOMPARE(saved.value(QStringLiteral("label")).toString(),
                 QStringLiteral("the decision"));
        QVERIFY(reopened.addMediaBookmark(room, event, 5000, 0));
        QCOMPARE(reopened.mediaBookmarkCount(room, event), 2);
        QCOMPARE(reopened.mediaBookmarkPosition(room, event, 1, 0),
                 qint64(5000));
        QVERIFY(reopened.removeMediaBookmark(room, event, 0));
        QCOMPARE(reopened.mediaBookmarkCount(room, event), 1);
        QVERIFY(reopened.removeMediaBookmark(room, event, 0));
        QVERIFY(!reopened.removeMediaBookmark(room, event, 0));
        QVERIFY(!QFile::exists(path));
    }

    void bookmarksAreBoundedPerEventAndOverall()
    {
        MediaPlaybackController c;
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$voice:example.org");
        for (int i = 0;
             i < MediaPlaybackController::kMaxMediaBookmarksPerEvent + 5; ++i) {
            const bool added = c.addMediaBookmark(
                room, event, i * 1000, 0, QStringLiteral("b%1").arg(i));
            QCOMPARE(added,
                     i < MediaPlaybackController::kMaxMediaBookmarksPerEvent);
        }
        QCOMPARE(c.mediaBookmarkCount(room, event),
                 MediaPlaybackController::kMaxMediaBookmarksPerEvent);

        for (int extra = 0;
             extra < MediaPlaybackController::kMaxMediaBookmarks / 40; ++extra) {
            const QString other =
                QStringLiteral("$voice%1:example.org").arg(extra);
            for (int i = 0; i < 40; ++i)
                QVERIFY(c.addMediaBookmark(room, other, i * 1000, 0));
        }
        int total = 0;
        for (int extra = 0; extra <= MediaPlaybackController::kMaxMediaBookmarks / 40;
             ++extra) {
            total += c.mediaBookmarkCount(
                room, QStringLiteral("$voice%1:example.org").arg(extra));
        }
        QCOMPARE(total, MediaPlaybackController::kMaxMediaBookmarks);
        QCOMPARE(c.mediaBookmarkCount(room, event), 0);
        QCOMPARE(c.mediaBookmarkCount(
                     room, QStringLiteral("$voice0:example.org")), 40);
    }

    void aSavedBookmarkHoldsIdsTimesAndALabelOnly()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("media-bookmarks.json"));
        MediaPlaybackController c;
        c.openMediaBookmarksFor(path);
        QVERIFY(c.addMediaBookmark(QStringLiteral("!room:example.org"),
                                   QStringLiteral("$voice:example.org"),
                                   12000, 30000, QStringLiteral("name")));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject root =
            QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(root.keys(),
                 (QStringList{ QStringLiteral("bookmarks"),
                               QStringLiteral("version") }));
        const QJsonArray items = root.value(QStringLiteral("bookmarks")).toArray();
        QCOMPARE(items.size(), 1);
        QCOMPARE(items.first().toObject().keys(),
                 (QStringList{ QStringLiteral("created"),
                               QStringLiteral("event"),
                               QStringLiteral("label"),
                               QStringLiteral("position"),
                               QStringLiteral("room") }));
    }

    void redactionForgetsTheBookmarkAndItsFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("media-bookmarks.json"));
        const QString room = QStringLiteral("!room:example.org");
        const QString event = QStringLiteral("$voice:example.org");
        MediaPlaybackController c;
        c.openMediaBookmarksFor(path);
        QVERIFY(c.addMediaBookmark(room, event, 12000, 30000));
        QVERIFY(c.addMediaBookmark(room, QStringLiteral("$other:example.org"),
                                   1000, 30000));
        QVERIFY(QFile::exists(path));
        QSignalSpy changed(&c,
                           &MediaPlaybackController::mediaBookmarksChanged);
        c.forgetMediaBookmarks(room, event);
        QCOMPARE(c.mediaBookmarkCount(room, event), 0);
        QCOMPARE(c.mediaBookmarkCount(room, QStringLiteral("$other:example.org")),
                 1);
        QCOMPARE(changed.count(), 1);
        c.forgetMediaBookmarks(room, QStringLiteral("$other:example.org"));
        QVERIFY(!QFile::exists(path));
    }

    void bookmarksAreKeyedByRoomAndEvent()
    {
        MediaPlaybackController c;
        const QString event = QStringLiteral("$voice:example.org");
        QVERIFY(c.addMediaBookmark(QStringLiteral("!a:example.org"), event,
                                   1000, 30000, QStringLiteral("a")));
        QVERIFY(c.addMediaBookmark(QStringLiteral("!b:example.org"), event,
                                   2000, 30000, QStringLiteral("b")));
        QCOMPARE(c.mediaBookmarkCount(QStringLiteral("!a:example.org"), event),
                 1);
        QCOMPARE(c.mediaBookmarkPosition(QStringLiteral("!b:example.org"),
                                         event, 0, 0), qint64(2000));
        QVERIFY(c.removeMediaBookmark(QStringLiteral("!a:example.org"), event,
                                      0));
        QCOMPARE(c.mediaBookmarkCount(QStringLiteral("!b:example.org"), event),
                 1);
    }

    void closingTheAccountDropsEveryBookmark()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("media-bookmarks.json"));
        MediaPlaybackController c;
        c.openMediaBookmarksFor(path);
        QVERIFY(c.addMediaBookmark(QStringLiteral("!room:example.org"),
                                   QStringLiteral("$voice:example.org"),
                                   1000, 30000));
        QSignalSpy changed(&c,
                           &MediaPlaybackController::mediaBookmarksChanged);
        c.closeMediaBookmarks();
        QCOMPARE(c.mediaBookmarkCount(QStringLiteral("!room:example.org"),
                                      QStringLiteral("$voice:example.org")), 0);
        QVERIFY(c.mediaBookmarksPath().isEmpty());
        QCOMPARE(changed.count(), 1);
        c.closeMediaBookmarks();
        QCOMPARE(changed.count(), 1);
    }

    void theVideoSpeedIsOneSessionValue()
    {
        MediaPlaybackController c;
        QSignalSpy changed(&c,
                           &MediaPlaybackController::videoPlaybackRateChanged);
        QCOMPARE(c.videoPlaybackRate(), 1.0);
        c.setVideoPlaybackRate(1.5);
        QCOMPARE(c.videoPlaybackRate(), 1.5);
        QCOMPARE(changed.count(), 1);
        c.setVideoPlaybackRate(1.5);
        QCOMPARE(changed.count(), 1);
        c.setVideoPlaybackRate(100.0);
        QCOMPARE(c.videoPlaybackRate(), 4.0);
        c.setVideoPlaybackRate(-1.0);
        QCOMPARE(c.videoPlaybackRate(), 1.0);
        c.setVideoPlaybackRate(std::numeric_limits<qreal>::quiet_NaN());
        QCOMPARE(c.videoPlaybackRate(), 1.0);
        c.setVideoPlaybackRate(2.0);
        c.forgetResumePositions();
        QCOMPARE(c.videoPlaybackRate(), 2.0);
    }
};

QTEST_GUILESS_MAIN(MediaPlaybackControllerTest)
#include "MediaPlaybackControllerTest.moc"
