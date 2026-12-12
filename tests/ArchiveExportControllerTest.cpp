#include "backup/ArchiveExportController.h"
#include "matrix/MatrixClient.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace archivebackup;

namespace {

class FakeClient final : public MatrixClient
{
public:
    quint64 nextOp = 100;
    quint64 nextHandle = 1;
    bool failBegin = false;
    bool failRecord = false;
    bool failFinish = false;
    bool failWalkStart = false;

    quint64 walkOp = 0;
    QString walkedRoom;
    QList<quint64> cancelledOps;
    quint64 writerHandle = 0;
    QString writerPath;
    QList<QByteArray> records;
    QList<int> recordOrdinals;
    QByteArray mediaBytes;
    qint64 mediaDeclared = -1;
    bool mediaFinished = false;
    QByteArray settingsBytes;
    bool writerAborted = false;
    bool writerFinished = false;

    quint64 fetchOp = 0;
    QString fetchedKey;

    bool supportsRoomExportWalk() const override { return true; }
    quint64 startRoomExport(const QString &roomId, int, qint64, qint64, qint64) override
    {
        if (failWalkStart)
            return 0;
        walkedRoom = roomId;
        walkOp = ++nextOp;
        return walkOp;
    }
    void cancelRoomExport(quint64 opId) override { cancelledOps.append(opId); }

    bool supportsArchiveWriter() const override { return true; }
    quint64 archiveWriterBegin(const QString &path, const QString &, const QString &,
                               const QByteArray &) override
    {
        if (failBegin)
            return 0;
        writerPath = path;
        writerHandle = nextHandle++;
        return writerHandle;
    }
    bool archiveWriterRecord(quint64, int ordinal, const QByteArray &line) override
    {
        if (failRecord)
            return false;
        recordOrdinals.append(ordinal);
        records.append(line);
        return true;
    }
    bool archiveWriterMediaBegin(quint64, int, qint64 declaredSize) override
    {
        mediaDeclared = declaredSize;
        mediaBytes.clear();
        return true;
    }
    bool archiveWriterMediaChunk(quint64, const QByteArray &chunk) override
    {
        mediaBytes += chunk;
        return true;
    }
    bool archiveWriterMediaFinish(quint64) override
    {
        mediaFinished = true;
        return true;
    }
    bool archiveWriterSettings(quint64, const QByteArray &bytes) override
    {
        settingsBytes = bytes;
        return true;
    }
    QByteArray finishExtra;
    bool archiveWriterFinish(quint64 handle, const QByteArray &extra) override
    {
        finishExtra = extra;
        if (handle != writerHandle)
            return false;
        if (failFinish) {
            QFile file(writerPath);
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                for (const QByteArray &line : records)
                    file.write(line + "\n");
                file.write(mediaBytes);
                file.close();
            }
            return false;
        }
        writerFinished = true;
        QFile file(writerPath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        for (const QByteArray &line : records)
            file.write(line + "\n");
        file.write(mediaBytes);
        file.close();
        return true;
    }
    void archiveWriterAbort(quint64 handle) override
    {
        if (handle == writerHandle)
            writerAborted = true;
    }

    quint64 fetchMedia(const QString &mediaKey, int, int) override
    {
        fetchedKey = mediaKey;
        fetchOp = ++nextOp;
        return fetchOp;
    }
    void cancelMediaFetch(quint64 opId) override { cancelledOps.append(opId); }

    void deliverMedia(const QByteArray &bytes)
    {
        const quint64 op = fetchOp;
        fetchOp = 0;
        Q_EMIT mediaReady(op, fetchedKey, 0, bytes, QStringLiteral("image/png"),
                          QStringLiteral("photo.png"));
    }
    void failFetch()
    {
        const quint64 op = fetchOp;
        fetchOp = 0;
        Q_EMIT mediaFailed(op, fetchedKey, 0, QStringLiteral("network"));
    }
    void emitRedacted(const QString &roomId, const QString &eventId)
    {
        Q_EMIT eventRedacted(roomId, eventId);
    }
    void emitEdited(const QString &roomId, const QString &eventId)
    {
        Q_EMIT eventEdited(roomId, eventId);
    }

    void emitPage(const QVariantList &rows, bool done,
                  const QString &stopReason = QStringLiteral("history_end"))
    {
        Q_EMIT roomExportPage(walkOp, walkedRoom, rows, rows.size(), rows.size(), 0,
                              done, done ? stopReason : QString(), false, 0);
    }

    // MatrixClient pure-virtual floor.
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &id, const QString &) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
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

QVariantMap row(const QString &eventId, const QString &kind, qint64 ts,
                const QString &body = QStringLiteral("hello"),
                const QString &mediaKey = QString())
{
    QVariantMap map;
    map.insert(QStringLiteral("eventId"), eventId);
    map.insert(QStringLiteral("sender"), QStringLiteral("@ann:example.org"));
    map.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));
    map.insert(QStringLiteral("timestampMs"), ts);
    map.insert(QStringLiteral("kind"), kind);
    map.insert(QStringLiteral("body"), body);
    map.insert(QStringLiteral("mediaKey"), mediaKey);
    map.insert(QStringLiteral("filename"),
               kind == QLatin1String("image") ? QStringLiteral("photo.png") : QString());
    map.insert(QStringLiteral("mimetype"),
               kind == QLatin1String("image") ? QStringLiteral("image/png") : QString());
    map.insert(QStringLiteral("size"), qint64(8));
    return map;
}

ArchiveExportController::ExportRequest requestFor(const QString &target, bool media)
{
    ArchiveExportController::ExportRequest request;
    request.accountId = QStringLiteral("@me:example.org");
    request.rooms = { { QStringLiteral("!a:x"), QStringLiteral("Alpha") },
                      { QStringLiteral("!b:x"), QStringLiteral("Beta") } };
    request.includeMedia = media;
    request.targetPath = target;
    request.passphrase = QStringLiteral("archive-test-passphrase");
    request.archiveId = QStringLiteral("export-test-1");
    return request;
}

QString readAll(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll());
}

QStringList dirEntries(const QTemporaryDir &dir)
{
    return QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
}

bool dirContainsBytes(const QString &root, const QByteArray &needle)
{
    QDirIterator it(root, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        if (!QFileInfo(path).isFile())
            continue;
        QFile file(path);
        if (file.open(QIODevice::ReadOnly) && file.readAll().contains(needle))
            return true;
    }
    return false;
}

bool writeSentinel(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool ok = file.write("prior-archive-sentinel") == 22;
    file.close();
    return ok;
}

}

class ArchiveExportControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void successfulExportPublishesOnlyAtTheEnd()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@me:example.org"));
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        QCOMPARE(client.walkedRoom, QStringLiteral("!a:x"));

        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")),
                          row(QStringLiteral("$text"), QStringLiteral("text"), 20) },
                        true);
        // Media fetch started after the walk; nothing published yet.
        QCOMPARE(client.fetchedKey, QStringLiteral("export:1:$pic"));
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QVERIFY(!controller.coverageComplete());

        client.deliverMedia(QByteArrayLiteral("PNGDATA!"));
        QCOMPARE(client.walkedRoom, QStringLiteral("!b:x"));
        client.emitPage({ row(QStringLiteral("$beta"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QVERIFY(controller.resultOk());
        QVERIFY(controller.coverageComplete());
        QCOMPARE(controller.roomsCompleted(), 2);
        const QString published = readAll(target);
        QVERIFY(published.contains(QStringLiteral("$pic")));
        QVERIFY(published.contains(QStringLiteral("PNGDATA!")));
        QVERIFY(published.contains(QStringLiteral("$beta")));
        QVERIFY(client.writerFinished);
        QCOMPARE(client.mediaBytes, QByteArrayLiteral("PNGDATA!"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void writerFailurePreservesPriorTargetAndCleansTemp()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        client.failFinish = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void cancelDuringWalkPreservesTargetAndAbortsWriter()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, false);
        const int recordsBefore = client.records.size();
        QVERIFY(recordsBefore >= 1);

        controller.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.writerAborted);
        QVERIFY(client.cancelledOps.contains(client.walkOp));
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });

        // A late page after cancellation cannot re-enter the settled export.
        client.emitPage({ row(QStringLiteral("$late"), QStringLiteral("text"), 9) }, true);
        QCOMPARE(client.records.size(), recordsBefore);
        QCOMPARE(finished.count(), 0);
    }

    void accountSwitchMidWalkAbortsOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@me:example.org"));
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        QVERIFY2(controller.startExport(requestFor(target, false)).isEmpty(),
                 "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, false);
        controller.setAccountId(QStringLiteral("@other:example.org"));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.writerAborted);
        QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(dirEntries(dir), QStringList());
    }

    void overwriteDeclinedKeepsPriorFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = false;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void renameFailurePreservesPriorFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setRenameHookForTest([](const QString &, const QString &) {
            return false;
        });
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void secondStartWhileBusyIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY2(controller.startExport(requestFor(target, false)).isEmpty(),
                 "export did not start");
        QVERIFY(!controller.startExport(requestFor(target, false)).isEmpty());
        controller.cancel();
    }

    void failedExportLeavesNoPlaintextSentinelInScratch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        client.failFinish = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10,
                              QStringLiteral("SENTINEL-PRIVATE-9173")) },
                        true);
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());

        QVERIFY(!client.writerPath.isEmpty());
        QVERIFY(!QFileInfo::exists(client.writerPath));
        QVERIFY(!dirContainsBytes(dir.path(), QByteArrayLiteral("SENTINEL-PRIVATE-9173")));
        QCOMPARE(dirEntries(dir), QStringList());
    }

    void cancelAtPublishingStageLeavesNoTempFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setRenameHookForTest(
            [&controller](const QString &, const QString &) {
                controller.cancel();
                return false;
            });
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        // The hook's cancel settles the export; the rename refusal must not
        // settle a second time or leave the staging file behind.
        QCOMPARE(finished.count(), 1);
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void redactionAfterEmitAbortsExportAndPreservesTarget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, false);
        QVERIFY(!client.records.isEmpty());

        client.emitRedacted(QStringLiteral("!a:x"), QStringLiteral("$1"));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.writerAborted);
        QVERIFY(controller.resultMessage().contains(QStringLiteral("redacted"),
                                                     Qt::CaseInsensitive));
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void redactionInCompletedRoomAbortsExportAndPreservesTarget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        QCOMPARE(client.walkedRoom, QStringLiteral("!a:x"));
        client.emitPage({ row(QStringLiteral("$a1"), QStringLiteral("text"), 10) }, true);
        QCOMPARE(client.walkedRoom, QStringLiteral("!b:x"));

        client.emitRedacted(QStringLiteral("!a:x"), QStringLiteral("$a1"));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.writerAborted);
        QVERIFY(controller.resultMessage().contains(QStringLiteral("redacted"),
                                                     Qt::CaseInsensitive));
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void redactionOfQueuedMediaRecordIsScrubbedAndExportSucceeds()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QStringLiteral("caption-secret"),
                              QStringLiteral("export:1:$pic")) },
                        false);

        client.emitRedacted(QStringLiteral("!a:x"), QStringLiteral("$pic"));
        QCOMPARE(finished.count(), 0);
        QVERIFY(client.fetchedKey.isEmpty());

        client.emitPage({}, true);
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QVERIFY(controller.resultOk());
        QCOMPARE(client.records.size(), 1);
        const QJsonObject record = QJsonDocument::fromJson(client.records.first()).object();
        QCOMPARE(record.value(QStringLiteral("event_id")).toString(),
                 QStringLiteral("$pic"));
        QVERIFY(record.value(QStringLiteral("redacted")).toBool());
        QCOMPARE(record.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(!record.contains(QStringLiteral("media_ordinal")));
        const QString published = readAll(target);
        QVERIFY(!published.contains(QStringLiteral("caption-secret")));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void failedMediaFetchIsCountedAndExportStillSucceeds()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        client.failFetch();

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaFailed(), 1);
        QCOMPARE(client.records.size(), 1);
        const QJsonObject record = QJsonDocument::fromJson(client.records.first()).object();
        QVERIFY(!record.contains(QStringLiteral("media_ordinal")));
    }

    void pausedFinalPageBehindPendingMediaSettlesAsQueueFull()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");

        const QString bigBody(1024 * 1024, QLatin1Char('x'));
        QVariantList first;
        first.append(row(QStringLiteral("$pic"), QStringLiteral("image"), 1,
                         QString(), QStringLiteral("export:1:$pic")));
        for (int i = 0; i < 8; ++i)
            first.append(row(QStringLiteral("$a%1").arg(i), QStringLiteral("text"), 2 + i,
                             bigBody));
        client.emitPage(first, false);
        QVERIFY(controller.busy());

        QVariantList last;
        for (int i = 0; i < 16; ++i)
            last.append(row(QStringLiteral("$b%1").arg(i), QStringLiteral("text"), 100 + i,
                            bigBody));
        client.emitPage(last, true);

        QCOMPARE(controller.busy(), false);
        QVERIFY(!controller.resultOk());
        QVERIFY(controller.resultMessage()
                    .contains(QStringLiteral("could not keep up")));
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(!QFileInfo::exists(target));
    }

    void overwriteConsentRealRenameFailureLeavesPriorTargetIntact()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(QDir().mkpath(target));
        const QString inner = QDir(target).filePath(QStringLiteral("sentinel.txt"));
        {
            QFile file(inner);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(file.write("prior-archive-sentinel"), qint64(22));
        }
        backup::TargetSnapshot snapshot;
        QVERIFY(backup::snapshotTarget(target, &snapshot));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        request.expectedTarget = snapshot;
        request.expectedTargetSet = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(inner), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void declinedConsentLateCreatedTargetSurvivesRealPublish()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        backup::TargetSnapshot snapshot;
        QVERIFY(backup::snapshotTarget(target, &snapshot));
        QVERIFY(!snapshot.exists);
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setRenameHookForTest([](const QString &, const QString &lateTarget) {
            QFile file(lateTarget);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return false;
            file.write("late-created-target");
            file.close();
            return true;
        });
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = false;
        request.expectedTarget = snapshot;
        request.expectedTargetSet = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("late-created-target"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void shortMediaDeliveryIsOmittedAndFollowingRoomStillPublishes()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        QCOMPARE(client.fetchedKey, QStringLiteral("export:1:$pic"));
        client.deliverMedia(QByteArrayLiteral("PNGDA"));

        QCOMPARE(client.mediaDeclared, qint64(-1));
        QVERIFY(client.mediaBytes.isEmpty());
        QCOMPARE(client.walkedRoom, QStringLiteral("!b:x"));
        client.emitPage({ row(QStringLiteral("$beta"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaOmitted(), 1);
        const QString published = readAll(target);
        QVERIFY(published.contains(QStringLiteral("$beta")));
        QVERIFY(!published.contains(QStringLiteral("PNGDA")));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void zeroByteMediaBeginsAndFinishesItsEntry()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        QVariantMap emptyRow = row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                                   QString(), QStringLiteral("export:1:$pic"));
        emptyRow.insert(QStringLiteral("size"), qint64(0));
        client.emitPage({ emptyRow }, true);
        client.deliverMedia(QByteArray());

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(client.mediaDeclared, qint64(0));
        QVERIFY(client.mediaFinished);
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void writerBeginFailurePreservesTargetAndLeavesNoStaging()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        client.failBegin = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY(!controller.startExport(request).isEmpty());
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void writerRecordFailurePreservesTargetAndLeavesNoStaging()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        client.failRecord = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, false);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void secondControllerIsRefusedWhileFirstExportRuns()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FakeClient firstClient;
        ArchiveExportController first;
        first.setClient(&firstClient);
        FakeClient secondClient;
        ArchiveExportController second;
        second.setClient(&secondClient);
        QSignalSpy finished(&first, &ArchiveExportController::finished);

        auto request = requestFor(dir.filePath(QStringLiteral("one.age")), false);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(first.startExport(request).isEmpty(), "first export did not start");
        QVERIFY(!second.startExport(requestFor(dir.filePath(QStringLiteral("two.age")),
                                                false))
                     .isEmpty());
        QVERIFY(!second.busy());

        first.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
    }

    void cancelDuringMediaFetchCancelsFetchAndPreservesTarget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        const quint64 fetchOp = client.fetchOp;
        QVERIFY(fetchOp != 0);

        controller.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.writerAborted);
        QVERIFY(client.cancelledOps.contains(fetchOp));
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });

        client.deliverMedia(QByteArrayLiteral("PNGDATA!"));
        QCOMPARE(finished.count(), 0);
        QVERIFY(client.mediaBytes.isEmpty());
    }

    void disabledMediaIsCountedFromCoverageAndManifest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaOmitted(), 1);
        const QJsonObject extra = QJsonDocument::fromJson(client.finishExtra).object();
        const QJsonArray rooms = extra.value(QStringLiteral("rooms")).toArray();
        QCOMPARE(rooms.size(), 1);
        QCOMPARE(rooms.first().toObject().value(QStringLiteral("media_omitted")).toInt(), 1);
    }

    void editOfQueuedMediaRecordOmitsItsMedia()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        false);
        client.emitEdited(QStringLiteral("!a:x"), QStringLiteral("$pic"));
        client.emitPage({}, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QVERIFY(client.fetchedKey.isEmpty());
        QCOMPARE(controller.mediaOmitted(), 1);
        QCOMPARE(client.records.size(), 1);
        const QJsonObject record = QJsonDocument::fromJson(client.records.first()).object();
        QVERIFY(!record.contains(QStringLiteral("media_ordinal")));
    }

    void redactionDuringMediaFetchCancelsFetchAndExportSucceeds()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QStringLiteral("caption-secret"),
                              QStringLiteral("export:1:$pic")) },
                        true);
        const quint64 fetchOp = client.fetchOp;
        QVERIFY(fetchOp != 0);

        client.emitRedacted(QStringLiteral("!a:x"), QStringLiteral("$pic"));
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QVERIFY(client.cancelledOps.contains(fetchOp));
        QCOMPARE(client.mediaDeclared, qint64(-1));
        QCOMPARE(client.records.size(), 1);
        const QJsonObject record = QJsonDocument::fromJson(client.records.first()).object();
        QVERIFY(record.value(QStringLiteral("redacted")).toBool());
        QCOMPARE(record.value(QStringLiteral("body")).toString(), QString());
        QVERIFY(!record.contains(QStringLiteral("media_ordinal")));
        const QString published = readAll(target);
        QVERIFY(!published.contains(QStringLiteral("caption-secret")));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void declinedConsentLateTargetSurvivesRealPublish()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        controller.setRenameHookForTest([&](const QString &, const QString &late) {
            // A target created after every pre-check, at the commit point.
            writeSentinel(late);
            return true;
        });
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = false;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void overwriteCommitFailurePreservesPriorFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        bool hookRan = false;
        controller.setRenameHookForTest([&](const QString &tempPath, const QString &) {
            // Commit fails after the snapshot point: staging vanished.
            hookRan = QFile::remove(tempPath);
            return true;
        });
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QVERIFY(hookRan);
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void mediaSizeMismatchIsOmittedNotAborted()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        // The row declares 8 bytes; the fetch delivers 5.
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        client.deliverMedia(QByteArrayLiteral("PNGDA"));
        QCOMPARE(client.walkedRoom, QStringLiteral("!b:x"));
        client.emitPage({ row(QStringLiteral("$beta"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaOmitted(), 1);
        QCOMPARE(client.mediaDeclared, qint64(-1));
        QVERIFY(!client.mediaFinished);
        QVERIFY(readAll(target).contains(QStringLiteral("$beta")));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void mediaOmittedIsCountedWhenMediaDisabled()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaOmitted(), 1);
        QCOMPARE(controller.mediaFailed(), 0);
        QVERIFY(client.fetchedKey.isEmpty());
    }

    void writerBeginFailureCleansStaging()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        client.failBegin = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY(!controller.startExport(request).isEmpty());
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void writerRecordFailureCleansStaging()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        client.failRecord = true;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, false);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$1"), QStringLiteral("text"), 10) }, true);

        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void secondControllerIsRefusedWhileFirstIsBusy()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController first;
        first.setClient(&client);
        ArchiveExportController second;
        second.setClient(&client);
        QVERIFY2(first.startExport(requestFor(target, false)).isEmpty(),
                 "first export did not start");
        QVERIFY(!second.startExport(requestFor(target, false)).isEmpty());
        first.cancel();
        QVERIFY2(second.startExport(requestFor(target, false)).isEmpty(),
                 "second export did not start after the first settled");
        second.cancel();
    }

    void cancelDuringMediaFetchAbortsWriter()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        QVERIFY(writeSentinel(target));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        request.overwriteConsent = true;
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        QCOMPARE(client.fetchedKey, QStringLiteral("export:1:$pic"));
        const quint64 fetchOp = client.fetchOp;
        QVERIFY(fetchOp != 0);

        controller.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.takeFirst().at(0).toBool());
        QVERIFY(client.cancelledOps.contains(fetchOp));
        QVERIFY(client.writerAborted);
        QCOMPARE(readAll(target), QStringLiteral("prior-archive-sentinel"));
        QCOMPARE(dirEntries(dir), QStringList{ QStringLiteral("archive.age") });
    }

    void editDuringMediaFetchOmitsMedia()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("archive.age"));
        FakeClient client;
        ArchiveExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &ArchiveExportController::finished);

        auto request = requestFor(target, true);
        request.rooms = request.rooms.mid(0, 1);
        QVERIFY2(controller.startExport(request).isEmpty(), "export did not start");
        client.emitPage({ row(QStringLiteral("$pic"), QStringLiteral("image"), 30,
                              QString(), QStringLiteral("export:1:$pic")) },
                        true);
        client.emitEdited(QStringLiteral("!a:x"), QStringLiteral("$pic"));
        client.deliverMedia(QByteArrayLiteral("PNGDATA!"));

        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.takeFirst().at(0).toBool());
        QCOMPARE(controller.mediaOmitted(), 1);
        QCOMPARE(client.mediaBytes, QByteArray());
        QVERIFY(!readAll(target).contains(QStringLiteral("PNGDATA!")));
    }
};

QTEST_MAIN(ArchiveExportControllerTest)
#include "ArchiveExportControllerTest.moc"
