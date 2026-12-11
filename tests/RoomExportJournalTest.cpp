#include "matrix/MatrixClient.h"
#include "models/RoomExportController.h"
#include "storage/AppDataPaths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <thread>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

namespace {

constexpr int kTimeoutMs = 5000;
const QString kRoom = QStringLiteral("!r:example.org");
const QString kAccount = QStringLiteral("@me:example.org");

// A walk client: pages and media outcomes are emitted by the test, so the
// export can be stopped deterministically while an attachment is in flight.
class JournalClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 startRoomExport(const QString &, int, qint64, qint64,
                            qint64) override
    {
        ++m_starts;
        m_op = m_next++;
        return m_op;
    }
    void cancelRoomExport(quint64 opId) override
    {
        Q_EMIT operationCancelled(opId);
    }
    bool supportsRoomExportWalk() const override { return true; }
    quint64 fetchMedia(const QString &, int, int) override
    {
        ++m_fetches;
        return m_fetchOp = m_next++;
    }
    void cancelMediaFetch(quint64 opId) override
    {
        Q_EMIT operationCancelled(opId);
    }

    void emitPage(const QVariantList &rows, bool done,
                  const QString &stopReason = QStringLiteral("start"))
    {
        // The walk delivers newest first; the controller reverses it.
        Q_EMIT roomExportPage(m_op, kRoom, rows, rows.size(), rows.size(), 0,
                              done, stopReason, false, 0);
    }
    quint64 op() const { return m_op; }
    void emitMediaFailed()
    {
        Q_EMIT mediaFailed(m_fetchOp, QString(), 0, QStringLiteral("network"));
    }

    int starts() const { return m_starts; }
    int fetches() const { return m_fetches; }

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return kAccount; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override
    {
        return id;
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override
    {
    }
    void redactEvent(const QString &, const QString &, const QString &) override
    {
    }
    void toggleReaction(const QString &, const QString &, const QString &) override
    {
    }
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

private:
    quint64 m_op = 0;
    quint64 m_fetchOp = 0;
    quint64 m_next = 100;
    int m_starts = 0;
    int m_fetches = 0;
};

QVariantMap textRow(const QString &id, const QString &body)
{
    return QVariantMap{
        { QStringLiteral("eventId"), id },
        { QStringLiteral("sender"), QStringLiteral("@a:example.org") },
        { QStringLiteral("senderName"), QStringLiteral("Ann") },
        { QStringLiteral("timestampMs"), qint64(1'700'000'000'000) },
        { QStringLiteral("kind"), QStringLiteral("text") },
        { QStringLiteral("body"), body },
    };
}

QVariantMap imageRow(const QString &id, const QString &mediaKey)
{
    QVariantMap row = textRow(id, QStringLiteral("a photo"));
    row.insert(QStringLiteral("kind"), QStringLiteral("image"));
    row.insert(QStringLiteral("filename"), QStringLiteral("photo.png"));
    row.insert(QStringLiteral("mimetype"), QStringLiteral("image/png"));
    row.insert(QStringLiteral("size"), qint64(2048));
    row.insert(QStringLiteral("mediaKey"), mediaKey);
    return row;
}

RoomExportController::Job htmlJob(const QString &target)
{
    RoomExportController::Job job;
    job.roomId = kRoom;
    job.filePath = target;
    job.format = roomexport::Format::Html;
    job.range = RoomExportController::Range::Latest;
    job.limit = 10;
    job.options.roomId = kRoom;
    job.options.roomName = QStringLiteral("The Lounge");
    job.options.exportedBy = kAccount;
    job.options.use24HourClock = true;
    job.options.includeAttachments = true;
    job.options.attachmentBudgetBytes = 1024 * 1024;
    return job;
}

QString journalFile()
{
    const QString root = matrix::app_data::accountRoot(kAccount);
    return root.isEmpty() ? QString()
                          : root + QStringLiteral("/export-journal.json");
}

QJsonArray journalEntries(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll())
        .object().value(QStringLiteral("entries")).toArray();
}
}

class RoomExportJournalTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_dataHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("room-export-journal-test"));
    }

    void init()
    {
        const QString path = journalFile();
        if (!path.isEmpty())
            QFile::remove(path);
    }

    void aCancelledExportKeepsALabeledPartialAndAResumableJournal_data()
    {
        QTest::addColumn<bool>("replacePartial");
        QTest::newRow("user-owned-partial") << false;
        QTest::newRow("foreign-replacement") << true;
    }

    void aCancelledExportKeepsALabeledPartialAndAResumableJournal()
    {
        QFETCH(bool, replacePartial);
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        const QString target = outDir.filePath(QStringLiteral("room.html"));
        const QString partial = outDir.filePath(
            QStringLiteral("room.partial.html"));

        QCOMPARE(controller.start(htmlJob(target)), QString());
        QCOMPARE(client.starts(), 1);
        // Newest first, as the walk sends them: the image is newer, so the
        // text row is written before the attachment fetch is issued.
        client.emitPage({ imageRow(QStringLiteral("$m2"),
                                   QStringLiteral("$media")),
                          textRow(QStringLiteral("$m1"),
                                  QStringLiteral("SECRET-BODY")) },
                        true);
        QTRY_VERIFY_WITH_TIMEOUT(client.fetches() >= 1, kTimeoutMs);
        QVERIFY(controller.busy());

        QSignalSpy finished(&controller, &RoomExportController::finished);
        controller.cancel();
        QVERIFY(!controller.busy());
        QCOMPARE(finished.count(), 1);
        QVERIFY2(QFile::exists(partial),
                 "the written rows were not kept under a partial name");
        QVERIFY(!QFile::exists(target));
        const QString journal = journalFile();
        QVERIFY2(!journal.isEmpty(), "the account root is unavailable");
        QVERIFY2(QFile::exists(journal),
                 "a cancelled export left no resumption record");
        const QJsonArray entries = journalEntries(journal);
        QCOMPARE(int(entries.size()), 1);
        const QJsonObject entry = entries.at(0).toObject();
        QCOMPARE(entry.value(QStringLiteral("partialPath")).toString(),
                 partial);
        QCOMPARE(entry.value(QStringLiteral("filePath")).toString(), target);
        QCOMPARE(entry.value(QStringLiteral("state")).toString(),
                 QStringLiteral("cancelled"));
        QVERIFY2(entry.value(QStringLiteral("written")).toInt() >= 1,
                 "the journal did not record the written rows");
        // No message content may reach the checkpoint.
        const QByteArray raw = QJsonDocument(QJsonObject{
            { QStringLiteral("entries"), entries } }).toJson();
        QVERIFY(!raw.contains(QByteArrayLiteral("SECRET-BODY")));
        QVERIFY(!raw.contains(QByteArrayLiteral("a photo")));
        QVERIFY(!raw.contains(QByteArrayLiteral("$media")));

        const QFileDevice::Permissions mode =
            QFileInfo(journal).permissions();
        QVERIFY2(mode.testFlag(QFileDevice::ReadOwner)
                     && mode.testFlag(QFileDevice::WriteOwner)
                     && !mode.testFlag(QFileDevice::ReadGroup)
                     && !mode.testFlag(QFileDevice::WriteGroup)
                     && !mode.testFlag(QFileDevice::ReadOther),
                 "the export journal is not private to the user");

        // The journal is not ownership evidence for a subsequently replaced
        // path, and the published partial is now a user-owned export.
        QByteArray retained;
        {
            QFile file(partial);
            QVERIFY(file.open(QIODevice::ReadOnly));
            retained = file.readAll();
            QVERIFY(retained.contains("SECRET-BODY"));
        }
        if (replacePartial) {
            QVERIFY(QFile::remove(partial));
            QFile file(partial);
            QVERIFY(file.open(QIODevice::WriteOnly));
            retained = QByteArray("unrelated replacement");
            QCOMPARE(file.write(retained), retained.size());
        }
        // A restarted controller offers the interrupted job.
        RoomExportController restarted;
        restarted.setClient(&client);
        QCOMPARE(restarted.property("resumableAvailable").toBool(), true);
        QCOMPARE(restarted.property("resumableSummary").toString(),
                 QStringLiteral("The Lounge"));

        QString error;
        const bool invoked = QMetaObject::invokeMethod(
            &restarted, "resumeInterrupted", Q_RETURN_ARG(QString, error));
        QVERIFY(invoked);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(client.starts(), 2);
        QSignalSpy done(&restarted, &RoomExportController::finished);
        client.emitPage({ textRow(QStringLiteral("$m1"),
                                  QStringLiteral("SECRET-BODY")) },
                        true);
        QTRY_VERIFY_WITH_TIMEOUT(done.count() > 0, kTimeoutMs);
        QVERIFY(done.at(0).at(0).toBool());
        QVERIFY(QFile::exists(target));
        QVERIFY2(!QFile::exists(journal),
                 "a completed export left a resumption record");
        QFile kept(partial);
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), retained);
    }

    void aCancelledExportChoosesAnUnusedPartialAndPreservesLateFinal()
    {
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());
        const QString target = outDir.filePath(QStringLiteral("room.html"));
        const QString partial = outDir.filePath(QStringLiteral("room.partial.html"));
        const QString numbered = outDir.filePath(QStringLiteral("room.partial (1).html"));
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(target)), QString());
        client.emitPage({ imageRow(QStringLiteral("$m2"), QStringLiteral("$media")),
                          textRow(QStringLiteral("$m1"), QStringLiteral("SECRET-BODY")) }, true);
        QTRY_COMPARE(client.fetches(), 1);
        // These paths appear only after private staging has begun.
        for (const QString &path : {target, partial, numbered}) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("foreign"), qint64(7));
        }
        controller.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(0).toBool());
        QVERIFY(!controller.busy());
        const auto entries = journalEntries(journalFile());
        QCOMPARE(entries.size(), 1);
        const QString published = entries.first().toObject()
                                      .value(QStringLiteral("partialPath")).toString();
        QCOMPARE(published, outDir.filePath(QStringLiteral("room.partial (2).html")));
        {
            QFile file(published);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QVERIFY(file.readAll().contains("SECRET-BODY"));
        }
        controller.discardInterrupted();
        QVERIFY(!QFile::exists(journalFile()));
        QVERIFY(QFile::exists(published));
        for (const QString &path : {target, partial, numbered}) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), QByteArray("foreign"));
        }
        QVERIFY(QDir(outDir.path()).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
        controller.cancel();
        QCOMPARE(finished.count(), 1);
    }

#ifdef Q_OS_UNIX
    void failedPartialPublicationLeavesNoStagingOrFinalReplacement()
    {
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());
        const long nameMax = ::pathconf(QFile::encodeName(outDir.path()).constData(), _PC_NAME_MAX);
        if (nameMax < 32 || nameMax > 4096)
            QSKIP("Filesystem does not report a usable filename limit");
        const QString target = outDir.filePath(QString(int(nameMax) - 5, QLatin1Char('x'))
                                               + QStringLiteral(".html"));
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(target)), QString());
        client.emitPage({ imageRow(QStringLiteral("$m2"), QStringLiteral("$media")),
                          textRow(QStringLiteral("$m1"), QStringLiteral("body")) }, true);
        QTRY_COMPARE(client.fetches(), 1);
        {
            QFile file(target);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("foreign"), qint64(7));
        }
        // The extra .partial suffix exceeds NAME_MAX. Publication must fail
        // without ever committing the staging file over the selected target.
        controller.cancel();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(0).toBool());
        QFile file(target);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("foreign"));
        QVERIFY(!QFile::exists(journalFile()));
        QCOMPARE(QDir(outDir.path()).entryList(QDir::Files | QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{QFileInfo(target).fileName()});
    }
#endif

    void queuedOldWalkPageCannotCompleteReplacementJob()
    {
        JournalClient oldClient, replacement;
        RoomExportController controller;
        controller.setClient(&oldClient);
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());
        const QString oldPath = outDir.filePath(QStringLiteral("old.html"));
        const QString newPath = outDir.filePath(QStringLiteral("new.html"));
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(oldPath)), QString());
        const quint64 oldOp = oldClient.op();
        std::thread([&] {
            oldClient.emitPage({textRow(QStringLiteral("$old"), QStringLiteral("OLD-BODY"))}, true);
        }).join();
        controller.setClient(&replacement);
        QCOMPARE(controller.start(htmlJob(newPath)), QString());
        QCOMPARE(replacement.op(), oldOp);
        QCoreApplication::processEvents();
        QCOMPARE(finished.count(), 0);
        QVERIFY(controller.busy());
        replacement.emitPage({textRow(QStringLiteral("$new"), QStringLiteral("NEW-BODY"))}, true);
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QVERIFY(!QFile::exists(oldPath));
        QFile file(newPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        QVERIFY(bytes.contains("NEW-BODY"));
        QVERIFY(!bytes.contains("OLD-BODY"));
    }

    void failedFinalPlacementAfterStagingDoesNotRemoveDestination_data()
    {
        QTest::addColumn<bool>("directory");
        QTest::newRow("late-directory") << true;
        QTest::newRow("late-file") << false;
    }

    void failedFinalPlacementAfterStagingDoesNotRemoveDestination()
    {
        QFETCH(bool, directory);
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        QVERIFY(outDir.isValid());
        const QString target = outDir.filePath(QStringLiteral("room.html"));
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(target)), QString());
        client.emitPage({ imageRow(QStringLiteral("$m2"), QStringLiteral("$media")),
                          textRow(QStringLiteral("$m1"), QStringLiteral("body")) }, true);
        QTRY_COMPARE(client.fetches(), 1);
        if (directory) {
            QVERIFY(QDir().mkdir(target));
        } else {
            QFile file(target);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("foreign"), qint64(7));
        }
        client.emitMediaFailed();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().at(0).toBool());
        QCOMPARE(QFileInfo(target).isDir(), directory);
        if (!directory) {
            QFile file(target);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), QByteArray("foreign"));
        }
        QCOMPARE(QDir(outDir.path()).entryList(QDir::Files | QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{QStringLiteral("room.html")});
    }

    void aLogoutRetirementSettlesThePendingExportOnce()
    {
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        const QString target = outDir.filePath(QStringLiteral("logout.html"));
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(target)), QString());
        QVERIFY(controller.busy());

        client.logout();
        QVERIFY(!controller.busy());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().at(0).toBool(), false);
        QVERIFY(!QFileInfo::exists(target));

        client.emitPage({ textRow(QStringLiteral("$late"),
                                  QStringLiteral("late-body")) },
                        true);
        QTest::qWait(20);
        QCOMPARE(finished.count(), 1);
        QVERIFY(!QFileInfo::exists(target));
    }

    void aCancelDoesNotReplaceAnExistingFileAtTheTarget()
    {
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        const QString target = outDir.filePath(QStringLiteral("room.html"));
        const QString partial = outDir.filePath(
            QStringLiteral("room.partial.html"));
        const QByteArray sentinel = QByteArrayLiteral("the user's own file\n");
        QFile existing(target);
        QVERIFY(existing.open(QIODevice::WriteOnly));
        QCOMPARE(existing.write(sentinel), sentinel.size());
        existing.close();

        QCOMPARE(controller.start(htmlJob(target)), QString());
        client.emitPage({ imageRow(QStringLiteral("$m2"),
                                   QStringLiteral("$media")),
                          textRow(QStringLiteral("$m1"),
                                  QStringLiteral("SECRET-BODY")) },
                        true);
        QTRY_VERIFY_WITH_TIMEOUT(client.fetches() >= 1, kTimeoutMs);
        QVERIFY(controller.busy());
        controller.cancel();
        QVERIFY(!controller.busy());

        QFile kept(target);
        QVERIFY2(kept.exists(), "the target the user already had was removed");
        QVERIFY2(kept.open(QIODevice::ReadOnly), "the target was replaced");
        QCOMPARE(kept.readAll(), sentinel);
        QVERIFY2(!QFile::exists(partial),
                 "a cancelled export left a partial beside the user's file");
        QFile journal(journalFile());
        QVERIFY(!journal.exists());
    }

    void aFailedExportStaysResumableUntilTheUserDiscardsIt()
    {
        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QTemporaryDir outDir;
        const QString target = outDir.filePath(QStringLiteral("room.html"));

        QCOMPARE(controller.start(htmlJob(target)), QString());
        Q_EMIT client.roomExportFailed(client.op(), kRoom,
                                       QStringLiteral("network"));
        QVERIFY(!controller.busy());
        const QString journal = journalFile();
        QVERIFY(QFile::exists(journal));
        QCOMPARE(int(journalEntries(journal).size()), 1);

        RoomExportController restarted;
        restarted.setClient(&client);
        QCOMPARE(restarted.property("resumableAvailable").toBool(), true);
        QVERIFY(QMetaObject::invokeMethod(&restarted, "discardInterrupted"));
        QVERIFY(!QFile::exists(journal));
        QCOMPARE(restarted.property("resumableAvailable").toBool(), false);
    }

    void aStaleJournalEntryIsPruned()
    {
        const QString journal = journalFile();
        QVERIFY(!journal.isEmpty());
        QVERIFY(QDir().mkpath(QFileInfo(journal).absolutePath()));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const auto entry = [](const QString &room, qint64 updatedMs) {
            return QJsonObject{
                { QStringLiteral("account"), kAccount },
                { QStringLiteral("roomId"), room },
                { QStringLiteral("roomName"), QStringLiteral("Old") },
                { QStringLiteral("filePath"),
                  QStringLiteral("/tmp/") + room + QStringLiteral(".html") },
                { QStringLiteral("format"), QStringLiteral("html") },
                { QStringLiteral("range"), 1 },
                { QStringLiteral("state"), QStringLiteral("walking") },
                { QStringLiteral("startedMs"), double(updatedMs) },
                { QStringLiteral("updatedMs"), double(updatedMs) },
            };
        };
        const QJsonObject root{
            { QStringLiteral("version"), 1 },
            { QStringLiteral("entries"),
              QJsonArray{
                  entry(QStringLiteral("!old:example.org"), now - 30LL * 24 * 3600 * 1000),
                  entry(QStringLiteral("!fresh:example.org"), now) } },
        };
        QFile file(journal);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(root).toJson());
        file.close();

        JournalClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QCOMPARE(controller.property("resumableAvailable").toBool(), true);
        QCOMPARE(controller.property("resumableSummary").toString(),
                 QStringLiteral("Old"));
        const QJsonArray kept = journalEntries(journal);
        QCOMPARE(int(kept.size()), 1);
        QCOMPARE(kept.at(0).toObject().value(QStringLiteral("roomId")).toString(),
                 QStringLiteral("!fresh:example.org"));
    }
};

QTEST_GUILESS_MAIN(RoomExportJournalTest)
#include "RoomExportJournalTest.moc"
