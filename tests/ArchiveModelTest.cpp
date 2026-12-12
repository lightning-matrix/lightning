#include "backup/ArchiveModel.h"
#include "backup/ArchiveOpenController.h"

#include <QFileInfo>
#include <QSignalSpy>
#include <QTest>
#include <QThread>

#include <atomic>
#include <memory>

namespace {

QVariantMap messageRow(qint64 seq, const QString &body, qint64 mediaOrdinal = -1)
{
    return {
        { QStringLiteral("room_ordinal"), 0 },
        { QStringLiteral("seq"), seq },
        { QStringLiteral("event_id"), QStringLiteral("$ev%1").arg(seq) },
        { QStringLiteral("sender"), QStringLiteral("@ann:x") },
        { QStringLiteral("display_name"), QStringLiteral("Ann") },
        { QStringLiteral("timestamp"), seq * 10 },
        { QStringLiteral("body"), body },
        { QStringLiteral("media_ordinal"), mediaOrdinal },
        { QStringLiteral("redacted"), false },
        { QStringLiteral("undecryptable"), false },
    };
}

class FakeBackend final : public ArchiveIndexBackend
{
public:
    QString gen = QStringLiteral("g1");
    QVariantList roomList;
    QHash<qint64, QVariantList> messagesByRoom;
    QHash<qint64, QByteArray> mediaByOrdinal;
    QHash<qint64, qint64> forcedMediaSizes;
    int mediaCallCount = 0;
    bool staleOnce = false;
    QVariantList staleRows;

    QString generation() const override { return gen; }
    QVariantList rooms() override { return roomList; }
    QVariantMap coverage() override { return {{QStringLiteral("complete"), true}}; }

    QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit) override
    {
        QVariantList all = messagesByRoom.value(roomOrdinal);
        if (staleOnce) {
            staleOnce = false;
            const QVariantList captured = all;
            gen = QStringLiteral("g2");
            return captured.mid(static_cast<int>(offset), static_cast<int>(limit));
        }
        (void) staleRows;
        return all.mid(static_cast<int>(offset), static_cast<int>(limit));
    }

    QVariantList search(const QString &query, qint64 offset, qint64 limit) override
    {
        QVariantList hits;
        for (auto it = messagesByRoom.constBegin(); it != messagesByRoom.constEnd(); ++it) {
            for (const QVariant &row : it.value()) {
                if (row.toMap().value(QStringLiteral("body")).toString().contains(query, Qt::CaseInsensitive))
                    hits.append(row);
            }
        }
        return hits.mid(static_cast<int>(offset), static_cast<int>(limit));
    }

    QByteArray media(qint64 ordinal) override
    {
        ++mediaCallCount;
        return mediaByOrdinal.value(ordinal);
    }
    qint64 mediaSize(qint64 ordinal) override
    {
        if (forcedMediaSizes.contains(ordinal))
            return forcedMediaSizes.value(ordinal);
        return mediaByOrdinal.contains(ordinal) ? mediaByOrdinal.value(ordinal).size() : -1;
    }
    bool hasMedia(qint64 ordinal) override { return mediaByOrdinal.contains(ordinal); }
};

std::unique_ptr<FakeBackend> makeBackend(int messageCount)
{
    auto backend = std::make_unique<FakeBackend>();
    backend->roomList = QVariantList{
        QVariantMap{{QStringLiteral("ordinal"), 0},
                    {QStringLiteral("room_id"), QStringLiteral("!a:x")},
                    {QStringLiteral("name"), QStringLiteral("Alpha")},
                    {QStringLiteral("message_count"), messageCount},
                    {QStringLiteral("coverage"), QVariantMap{{QStringLiteral("complete"), true}}}},
        QVariantMap{{QStringLiteral("ordinal"), 1},
                    {QStringLiteral("room_id"), QStringLiteral("!b:x")},
                    {QStringLiteral("name"), QStringLiteral("Beta")},
                    {QStringLiteral("message_count"), 2},
                    {QStringLiteral("coverage"), QVariantMap{{QStringLiteral("complete"), false}}}},
    };
    QVariantList rows;
    for (int i = 0; i < messageCount; ++i)
        rows.append(messageRow(i, QStringLiteral("message %1").arg(i), i == 3 ? 0 : -1));
    backend->messagesByRoom.insert(0, rows);
    backend->messagesByRoom.insert(1, QVariantList{
        messageRow(0, QStringLiteral("beta needle one")),
        messageRow(1, QStringLiteral("beta two")),
    });
    backend->messagesByRoom[0].replace(1, messageRow(1, QStringLiteral("alpha needle two"), -1));
    backend->mediaByOrdinal.insert(0, QByteArray("\x89PNG\r\n\x1a\nbytes", 14));
    return backend;
}

} // namespace

class ArchiveModelTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void pagedRoomLoadsInBounds()
    {
        ArchiveModel model;
        model.setBackend(makeBackend(250));
        QCOMPARE(model.rowCount(), 50);
        QVERIFY(model.canFetchMore({}));
        int guard = 0;
        while (model.canFetchMore({}) && guard++ < 10)
            model.fetchMore({});
        QCOMPARE(model.rowCount(), 250);
        QVERIFY(!model.canFetchMore({}));
        QCOMPARE(model.data(model.index(0), ArchiveModel::BodyRole).toString(), QStringLiteral("message 0"));
        QCOMPARE(model.data(model.index(249), ArchiveModel::BodyRole).toString(), QStringLiteral("message 249"));
        QCOMPARE(model.data(model.index(0), ArchiveModel::TimestampRole).toLongLong(), 0);
        QCOMPARE(model.data(model.index(3), ArchiveModel::HasMediaRole).toBool(), true);
    }

    void searchFindsAcrossRoomsAndClears()
    {
        ArchiveModel model;
        model.setBackend(makeBackend(10));
        model.search(QStringLiteral("needle"));
        QVERIFY(model.searching());
        QCOMPARE(model.rowCount(), 2);
        model.clearSearch();
        QVERIFY(!model.searching());
        QCOMPARE(model.rowCount(), 10);
        model.selectRoom(1);
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.data(model.index(0), ArchiveModel::BodyRole).toString(), QStringLiteral("beta needle one"));
    }

    void missingRoomAndMediaAreEmpty()
    {
        ArchiveModel model;
        model.setBackend(makeBackend(5));
        model.selectRoom(99);
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(model.mediaBytes(99).isEmpty());
        QVERIFY(model.mediaBytes(-1).isEmpty());
        model.selectRoom(0);
        // Row 3 references media ordinal 0, which exists in the fake.
        QCOMPARE(model.data(model.index(3), ArchiveModel::HasMediaRole).toBool(), true);
        const QByteArray bytes = model.mediaBytes(0);
        QVERIFY(bytes.startsWith("\x89PNG"));
    }

    void staleGenerationDiscardsFetchedRows()
    {
        auto backend = makeBackend(120);
        FakeBackend *raw = backend.get();
        ArchiveModel model;
        model.setBackend(std::move(backend));
        QCOMPARE(model.generation(), QStringLiteral("g1"));
        // The next page fetch simulates a close/reopen mid-flight.
        raw->staleOnce = true;
        model.selectRoom(1);
        // reload() under the new generation replaces the stale rows.
        QCOMPARE(model.generation(), QStringLiteral("g2"));
        QCOMPARE(model.rowCount(), 50);
        QCOMPARE(model.currentRoom(), 0);
        for (int i = 0; i < model.rowCount(); ++i) {
            const QString body = model.data(model.index(i), ArchiveModel::BodyRole).toString();
            QVERIFY(!body.contains(QStringLiteral("beta")));
        }
    }

    void noLiveActionsOnModel()
    {
        const QMetaObject *meta = &ArchiveModel::staticMetaObject;
        for (int i = 0; i < meta->methodCount(); ++i) {
            const QByteArray name = meta->method(i).methodSignature().toLower();
            QVERIFY(!name.contains("send"));
            QVERIFY(!name.contains("edit"));
            QVERIFY(!name.contains("react"));
            QVERIFY(!name.contains("trust"));
            QVERIFY(!name.contains("fetchremote"));
            QVERIFY(!name.contains("preview"));
        }
    }

    void controllerFailureLeavesNoScratch()
    {
        ArchiveOpenController controller;
        QSignalSpy failed(&controller, &ArchiveOpenController::failed);
        controller.openArchive(QStringLiteral("/nonexistent/archive.age"), QStringLiteral("pw"));
        QVERIFY(failed.wait(10000));
        QVERIFY(!controller.opened());
        QVERIFY(!controller.error().isEmpty());
        QVERIFY(controller.scratchPath().isEmpty());
        QVERIFY(controller.generation().isEmpty());
    }

    void controllerCancelDuringOpenRemovesScratch()
    {
        ArchiveOpenController controller;
        auto entered = std::make_shared<std::atomic_bool>(false);
        controller.setOpenHookForTest(
            [entered](const QString &, const QString &,
                      const std::shared_ptr<std::atomic_bool> &cancelled) {
                entered->store(true);
                while (!cancelled->load())
                    QThread::msleep(5);
                return false;
            });
        QSignalSpy cancelled(&controller, &ArchiveOpenController::openCancelled);
        QSignalSpy failed(&controller, &ArchiveOpenController::failed);
        controller.openArchive(QStringLiteral("/anywhere.age"), QStringLiteral("pw"));
        QVERIFY(controller.busy());
        while (!entered->load())
            QThread::msleep(5);
        controller.cancelOpen();
        QVERIFY(cancelled.wait(10000));
        QVERIFY(failed.isEmpty());
        QVERIFY(!controller.busy());
        QVERIFY(!controller.opened());
        QVERIFY(controller.scratchPath().isEmpty());
    }

    void indexKeyHexHandlesWordsWithTheHighBitSet()
    {
        const QByteArray hex = ArchiveOpenController::keyHexForWords(
            quint64(0xFFFFFFFFFFFFFFFFull), quint64(0x8000000000000000ull), quint64(0), quint64(1));
        const QByteArray expected = QByteArray(16, 'f')
            + QByteArray("8000000000000000") + QByteArray(16, '0') + QByteArray(15, '0')
            + QByteArray("1");
        QCOMPARE(hex.size(), 64);
        QCOMPARE(hex, expected);
    }

    void controllerCloseDuringHookOpenLeavesNoHandle()
    {
        ArchiveOpenController controller;
        auto entered = std::make_shared<std::atomic_bool>(false);
        auto release = std::make_shared<std::atomic_bool>(false);
        controller.setOpenHookForTest(
            [entered, release](const QString &, const QString &,
                               const std::shared_ptr<std::atomic_bool> &) {
                entered->store(true);
                while (!release->load())
                    QThread::msleep(5);
                return true;
            });
        QSignalSpy opened(&controller, &ArchiveOpenController::archiveOpened);
        QSignalSpy cancelled(&controller, &ArchiveOpenController::openCancelled);
        controller.openArchive(QStringLiteral("/anywhere.age"), QStringLiteral("pw"));
        while (!entered->load())
            QThread::msleep(5);
        controller.closeArchive();
        release->store(true);
        QVERIFY(cancelled.wait(10000));
        QCOMPARE(opened.count(), 0);
        QVERIFY(!controller.opened());
        QVERIFY(!controller.busy());
        QVERIFY(controller.scratchPath().isEmpty());
    }

    void controllerDestructorDuringHookOpenRemovesScratch()
    {
        auto entered = std::make_shared<std::atomic_bool>(false);
        auto controller = std::make_unique<ArchiveOpenController>();
        controller->setOpenHookForTest(
            [entered](const QString &, const QString &,
                      const std::shared_ptr<std::atomic_bool> &cancelFlag) {
                entered->store(true);
                while (!cancelFlag->load())
                    QThread::msleep(5);
                return false;
            });
        controller->openArchive(QStringLiteral("/anywhere.age"), QStringLiteral("pw"));
        while (!entered->load())
            QThread::msleep(5);
        const QString scratch = controller->scratchPath();
        QVERIFY(!scratch.isEmpty());
        controller.reset();
        QVERIFY(!QFileInfo::exists(scratch));
    }

    void controllerOpensRealArchiveFixture()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("The real archive open needs the Rust backend.");
#else
        ArchiveOpenController controller;
        QSignalSpy opened(&controller, &ArchiveOpenController::archiveOpened);
        QSignalSpy failed(&controller, &ArchiveOpenController::failed);
        controller.openArchive(
            QStringLiteral(LIGHTNING_SOURCE_DIR "/tests/fixtures/archive-viewer/test-archive.age"),
            QStringLiteral("archive-fixture-passphrase"));
        QVERIFY2(opened.wait(60000), qPrintable(controller.error()));
        QCOMPARE(failed.count(), 0);
        QVERIFY(controller.opened());
        QVERIFY(!controller.busy());
        QCOMPARE(controller.archiveId(), QStringLiteral("test-archive-1"));
        QCOMPARE(controller.rooms().size(), 2);
        QCOMPARE(controller.rooms().first().toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("Alpha"));
        const QVariantList messages = controller.page(0, 0, 10);
        QCOMPARE(messages.size(), 3);
        QCOMPARE(messages.first().toMap().value(QStringLiteral("body")).toString(),
                 QStringLiteral("ARCHIVE-SENTINEL-9173 hello"));
        QVERIFY(controller.hasMedia(0));
        const QString scratch = controller.scratchPath();
        QVERIFY(!scratch.isEmpty());
        controller.closeArchive();
        QVERIFY(!controller.opened());
        QVERIFY(controller.scratchPath().isEmpty());
        QVERIFY(!QFileInfo::exists(scratch));
#endif
    }

    void twoModelsAreIndependent()
    {
        ArchiveModel one;
        one.setBackend(makeBackend(3));
        ArchiveModel two;
        auto other = makeBackend(7);
        other->gen = QStringLiteral("other-gen");
        two.setBackend(std::move(other));
        one.search(QStringLiteral("needle"));
        QCOMPARE(one.rowCount(), 2);
        // The other model is untouched by the first model's search.
        QVERIFY(!two.searching());
        QCOMPARE(two.rowCount(), 7);
        QCOMPARE(two.generation(), QStringLiteral("other-gen"));
    }

    void replacingBackendClearsSearch()
    {
        ArchiveModel model;
        model.setBackend(makeBackend(10));
        model.search(QStringLiteral("needle"));
        QVERIFY(model.searching());
        QSignalSpy searchSpy(&model, &ArchiveModel::searchQueryChanged);
        auto second = makeBackend(4);
        second->gen = QStringLiteral("g-second");
        model.setBackend(std::move(second));
        QVERIFY(!model.searching());
        QVERIFY(model.searchQuery().isEmpty());
        QCOMPARE(searchSpy.count(), 1);
        QCOMPARE(model.generation(), QStringLiteral("g-second"));
        QCOMPARE(model.rowCount(), 4);
        QCOMPARE(model.data(model.index(0), ArchiveModel::BodyRole).toString(), QStringLiteral("message 0"));
        model.setBackend(makeBackend(2));
        QCOMPARE(searchSpy.count(), 1);
    }

    void overCapMediaIsNotLoaded()
    {
        auto backend = makeBackend(5);
        FakeBackend *raw = backend.get();
        raw->forcedMediaSizes.insert(0, 16 * 1024 * 1024 + 1);
        ArchiveModel model;
        model.setBackend(std::move(backend));
        QVERIFY(model.mediaBytes(0).isEmpty());
        QCOMPARE(raw->mediaCallCount, 0);
        raw->forcedMediaSizes.insert(0, 14);
        QVERIFY(!model.mediaBytes(0).isEmpty());
        QCOMPARE(raw->mediaCallCount, 1);
    }

    void missingMediaRowHasNoMedia()
    {
        auto backend = makeBackend(5);
        FakeBackend *raw = backend.get();
        raw->messagesByRoom[0].replace(4, messageRow(4, QStringLiteral("no media"), 7));
        ArchiveModel model;
        model.setBackend(std::move(backend));
        QCOMPARE(model.data(model.index(3), ArchiveModel::HasMediaRole).toBool(), true);
        QCOMPARE(model.data(model.index(4), ArchiveModel::MediaOrdinalRole).toLongLong(), 7);
        QCOMPARE(model.data(model.index(4), ArchiveModel::HasMediaRole).toBool(), false);
        QVERIFY(model.mediaBytes(7).isEmpty());
    }

    void controllerDestroyedBeforeModelIsSafe()
    {
        ArchiveModel model;
        auto *controller = new ArchiveOpenController;
        controller->setOpenHookForTest(
            [](const QString &, const QString &, const std::shared_ptr<std::atomic_bool> &) {
                return true;
            });
        QSignalSpy opened(controller, &ArchiveOpenController::archiveOpened);
        controller->openArchive(QStringLiteral("/anywhere.age"), QStringLiteral("pw"));
        QVERIFY(opened.wait(10000));
        model.setController(controller);
        QCOMPARE(model.generation(), QStringLiteral("test-1"));
        delete controller;
        model.selectRoom(0);
        QVERIFY(model.generation().isEmpty());
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(model.mediaBytes(0).isEmpty());
        model.search(QStringLiteral("needle"));
        QCOMPARE(model.rowCount(), 0);
    }

    void controllerOpenAndCloseSyncModel()
    {
        ArchiveOpenController controller;
        controller.setOpenHookForTest(
            [](const QString &, const QString &, const std::shared_ptr<std::atomic_bool> &) {
                return true;
            });
        ArchiveModel model;
        model.setController(&controller);
        QSignalSpy opened(&controller, &ArchiveOpenController::archiveOpened);
        controller.openArchive(QStringLiteral("/anywhere.age"), QStringLiteral("pw"));
        QVERIFY(opened.wait(10000));
        QCOMPARE(model.generation(), QStringLiteral("test-1"));
        model.search(QStringLiteral("needle"));
        QVERIFY(model.searching());
        controller.closeArchive();
        QVERIFY(model.generation().isEmpty());
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(!model.searching());
    }
};

QTEST_MAIN(ArchiveModelTest)
#include "ArchiveModelTest.moc"
