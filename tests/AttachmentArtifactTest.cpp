#include "media/AttachmentArtifact.h"
#include "storage/PortableMode.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <memory>
#include <utility>

namespace {

QByteArray patternBytes(qint64 size, int seed)
{
    QByteArray bytes;
    bytes.resize(size);
    for (qint64 i = 0; i < size; ++i)
        bytes[int(i)] = char((i * 31 + seed * 17 + (i >> 8)) & 0xff);
    return bytes;
}

QString writeFile(const QString &dir, const QString &name,
                  const QByteArray &bytes)
{
    QFile file(QDir(dir).filePath(name));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return {};
    if (file.write(bytes) != bytes.size())
        return {};
    return file.fileName();
}

void useScratchRoot(const QTemporaryDir &root)
{
    lightning::portable::setMediaScratchRootOverrideForTest(root.path());
}

}

class AttachmentArtifactTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void sourceMutationAfterReadyKeepsOwnedBytes()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        const QByteArray original = patternBytes(5 * AttachmentArtifactStore::kChunkBytes + 17, 1);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"), original);
        QVERIFY(!path.isEmpty());

        const QString id = store.beginFromFile(path, QStringLiteral("application/octet-stream"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        QCOMPARE(failed.size(), 0);

        const QList<QVariant> args = ready.first();
        QCOMPARE(args.at(0).toString(), id);
        QCOMPARE(args.at(1).toULongLong(), quint64(1));
        QCOMPARE(args.at(2).toLongLong(), qint64(original.size()));
        QCOMPARE(args.at(3).toByteArray(),
                 QCryptographicHash::hash(original, QCryptographicHash::Sha256).toHex());

        const QByteArray replacement =
            patternBytes(original.size(), 42);
        QFile mutated(path);
        QVERIFY(mutated.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(mutated.write(replacement), replacement.size());
        mutated.close();

        auto reader = store.openReader(id, 1);
        QVERIFY(reader);
        QCOMPARE(reader->readAll(), original);
    }

    void removedOptionalArtifactNeverReachesItsWorker()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        store.setWorkPermits(permits);
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        const QString removed = store.beginFromBytes("discarded", {});
        const QString kept = store.beginFromBytes("retained", {});
        QVERIFY(!removed.isEmpty() && !kept.isEmpty());
        QCOMPARE(permits->optionalQueued(), 2);

        QVERIFY(store.release(removed));
        QCOMPARE(permits->optionalQueued(), 1);
        permits->setOptionalLimit(1);
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        QCOMPARE(ready.first().at(0).toString(), kept);
        QTRY_COMPARE_WITH_TIMEOUT(permits->optionalActive(), 0, 5000);
        QCOMPARE(store.ownedFileCountForTest(), 1);
    }

    void unreadableSourceFailsAndLeavesNoOwnedFile()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        const QString id = store.beginFromFile(
            QDir(root.path()).filePath(QStringLiteral("missing.bin")),
            QStringLiteral("image/png"));
        QVERIFY(!id.isEmpty());

        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 5000);
        QCOMPARE(failed.first().at(0).toString(), id);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("unreadable"));
        QCOMPARE(ready.size(), 0);
        QCOMPARE(store.ownedFileCountForTest(), 0);
        QVERIFY(!store.openReader(id, 1));
    }

    void shortCopyFailsAndLeavesNoOwnedFile()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        const QByteArray bytes =
            patternBytes(4 * AttachmentArtifactStore::kChunkBytes, 2);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"), bytes);
        QVERIFY(!path.isEmpty());
        store.setShortReadAfterForTest(2 * AttachmentArtifactStore::kChunkBytes);

        const QString id = store.beginFromFile(path, QStringLiteral("application/octet-stream"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 5000);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("short-read"));
        QCOMPARE(ready.size(), 0);
        QCOMPARE(store.ownedFileCountForTest(), 0);
        QVERIFY(!store.openReader(id, 1));
    }

    void fileGrowingAfterBeginFailsInsteadOfTruncating()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        QSemaphore entered;
        QSemaphore proceed;
        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        const QByteArray original =
            patternBytes(2 * AttachmentArtifactStore::kChunkBytes, 11);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"),
                                       original);
        QVERIFY(!path.isEmpty());
        bool blocked = false;
        store.setChunkHookForTest([&](qint64) {
            if (blocked)
                return;
            blocked = true;
            entered.release();
            proceed.acquire();
        });

        const QString id = store.beginFromFile(
            path, QStringLiteral("application/octet-stream"));
        QVERIFY(!id.isEmpty());
        QVERIFY(entered.tryAcquire(1, 5000));

        QFile grow(path);
        QVERIFY(grow.open(QIODevice::WriteOnly | QIODevice::Append));
        QCOMPARE(grow.write(QByteArrayLiteral("grown")), qint64(5));
        grow.close();
        proceed.release();

        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 5000);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("source-changed"));
        QCOMPARE(ready.size(), 0);
        QCOMPARE(store.ownedFileCountForTest(), 0);
        QVERIFY(!store.openReader(id, 1));
    }

    void cancelAfterWorkerFinishedEmitsNoReadyAndLeavesNoFile()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        const QByteArray firstBytes = patternBytes(2048, 12);
        const QByteArray secondBytes =
            patternBytes(2 * AttachmentArtifactStore::kChunkBytes, 13);
        const QString id = store.beginFromBytes(firstBytes,
                                                QStringLiteral("image/png"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        auto reader = store.openReader(id, 1);
        QVERIFY(reader);

        QSemaphore workerDone;
        qint64 remaining = secondBytes.size();
        store.setChunkHookForTest([&](qint64 chunkBytes) {
            remaining -= chunkBytes;
            if (remaining <= 0)
                workerDone.release();
        });

        QCOMPARE(store.newRevision(id, secondBytes), quint64(2));
        QVERIFY(workerDone.tryAcquire(1, 5000));
        store.cancel(id);

        QTest::qWait(200);
        QCOMPARE(ready.size(), 1);
        QCOMPARE(failed.size(), 0);
        QCOMPARE(reader->readAll(), firstBytes);
        reader.reset();
        QTRY_COMPARE_WITH_TIMEOUT(store.ownedFileCountForTest(), 0, 5000);
        QVERIFY(!store.openReader(id, 2));
    }

    void cancelDuringSlowCopyLeavesNoFileAndNoLateReady()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        QSemaphore entered;
        QSemaphore release;
        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        store.setChunkHookForTest([&](qint64) {
            entered.release();
            release.acquire();
        });
        const QByteArray bytes =
            patternBytes(4 * AttachmentArtifactStore::kChunkBytes, 3);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"), bytes);
        QVERIFY(!path.isEmpty());

        const QString id = store.beginFromFile(path, QStringLiteral("application/octet-stream"));
        QVERIFY(!id.isEmpty());
        QVERIFY(entered.tryAcquire(1, 5000));
        store.cancel(id);
        release.release();

        QTRY_COMPARE_WITH_TIMEOUT(store.ownedFileCountForTest(), 0, 5000);
        QTest::qWait(100);
        QCOMPARE(ready.size(), 0);
        QCOMPARE(store.ownedFileCountForTest(), 0);
    }

    void cancelKeepsAdmissionReservedUntilWorkerRetires()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        QSemaphore entered;
        QSemaphore release;
        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        store.setChunkHookForTest([&](qint64) {
            entered.release();
            release.acquire();
        });
        const QByteArray firstBytes =
            patternBytes(AttachmentArtifactStore::kChunkBytes, 10);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"),
                                       firstBytes);
        QVERIFY(!path.isEmpty());

        QStringList ids;
        ids << store.beginFromFile(path, QStringLiteral("application/octet-stream"));
        QVERIFY(!ids.last().isEmpty());
        QVERIFY(entered.tryAcquire(1, 5000));
        for (int i = 1; i < AttachmentArtifactStore::kMaxPendingCopies; ++i) {
            const QString id = store.beginFromBytes(
                patternBytes(16 + i, i), QStringLiteral("image/png"));
            QVERIFY(!id.isEmpty());
            ids << id;
        }
        QCOMPARE(ids.size(), qsizetype(AttachmentArtifactStore::kMaxPendingCopies));
        QVERIFY(store.beginFromBytes(QByteArrayLiteral("over"), QStringLiteral("text/plain"))
                    .isEmpty());

        for (const QString &id : std::as_const(ids))
            store.cancel(id);
        QVERIFY(store.beginFromBytes(QByteArrayLiteral("still full"),
                                     QStringLiteral("text/plain"))
                    .isEmpty());

        store.setChunkHookForTest({});
        release.release();
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            const QString id = store.beginFromBytes(QByteArrayLiteral("accepted"),
                                                    QStringLiteral("text/plain"));
            if (id.isEmpty())
                return false;
            store.release(id);
            return true;
        })(), 5000);
        QCOMPARE(ready.size(), 0);
        QCOMPARE(failed.size(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(store.ownedFileCountForTest(), 0, 5000);
    }

    void clearingAccountCancelsQueuedCopiesButKeepsRunningPermit()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        QSemaphore entered;
        QSemaphore release;
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(1);
        AttachmentArtifactStore store;
        store.setWorkPermits(permits);
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QSignalSpy failed(&store, &AttachmentArtifactStore::failed);
        store.setChunkHookForTest([&](qint64) {
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            store.setChunkHookForTest({});
            release.release();
        });
        QVERIFY(!store.beginFromBytes(patternBytes(AttachmentArtifactStore::kChunkBytes, 3),
                                      QStringLiteral("application/octet-stream")).isEmpty());
        QVERIFY(entered.tryAcquire(1, 5000));
        QVERIFY(!store.beginFromBytes(QByteArrayLiteral("queued"),
                                      QStringLiteral("text/plain")).isEmpty());
        QCOMPARE(permits->optionalActive(), 1);
        QCOMPARE(permits->optionalQueued(), 1);
        store.clearAccount();
        QCOMPARE(permits->optionalActive(), 1);
        QCOMPARE(permits->optionalQueued(), 0);
        store.setChunkHookForTest({});
        release.release();
        QTRY_COMPARE_WITH_TIMEOUT(permits->optionalActive(), 0, 5000);
        QCOMPARE(ready.size(), 0);
        QCOMPARE(failed.size(), 0);
        QCOMPARE(store.ownedFileCountForTest(), 0);

        const QString next = store.beginFromBytes(QByteArrayLiteral("new account"),
                                                   QStringLiteral("text/plain"));
        QVERIFY(!next.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        QCOMPARE(ready.first().at(0).toString(), next);
    }

    void anotherStoreCannotResolveTheId()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore first;
        AttachmentArtifactStore second;
        QSignalSpy ready(&first, &AttachmentArtifactStore::ready);
        const QByteArray bytes = patternBytes(4096, 4);
        const QString id = first.beginFromBytes(bytes, QStringLiteral("image/png"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);

        QVERIFY(!second.openReader(id, 1));
        QVERIFY(!second.release(id));
        second.cancel(id);

        auto reader = first.openReader(id, 1);
        QVERIFY(reader);
        QCOMPARE(reader->readAll(), bytes);
    }

    void clearAccountRemovesEveryOwnedFile()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        QStringList ids;
        for (int i = 0; i < 3; ++i) {
            const QString id = store.beginFromBytes(
                patternBytes(1024 + i, i), QStringLiteral("image/png"));
            QVERIFY(!id.isEmpty());
            ids << id;
        }
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 3, 5000);
        QVERIFY(store.ownedFileCountForTest() >= 3);

        store.clearAccount();
        QCOMPARE(store.ownedFileCountForTest(), 0);
        for (const QString &id : std::as_const(ids)) {
            QVERIFY(!store.openReader(id, 1));
            QVERIFY(!store.release(id));
        }
    }

    void copyUsesBoundedChunks()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        QList<qint64> chunks;
        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        store.setChunkHookForTest(
            [&](qint64 chunkBytes) { chunks.append(chunkBytes); });
        const qint64 size = 6 * AttachmentArtifactStore::kChunkBytes + 17;
        const QByteArray bytes = patternBytes(size, 5);
        const QString path = writeFile(source.path(), QStringLiteral("source.bin"), bytes);
        QVERIFY(!path.isEmpty());

        const QString id = store.beginFromFile(path, QStringLiteral("application/octet-stream"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);

        QVERIFY(!chunks.isEmpty());
        qint64 maximum = 0;
        qint64 total = 0;
        for (qint64 chunk : std::as_const(chunks)) {
            maximum = qMax(maximum, chunk);
            total += chunk;
        }
        QVERIFY(maximum <= AttachmentArtifactStore::kChunkBytes);
        QVERIFY(maximum < size);
        QCOMPARE(total, size);
        QCOMPARE(chunks.size(), qsizetype((size + AttachmentArtifactStore::kChunkBytes - 1)
                                          / AttachmentArtifactStore::kChunkBytes));

        auto reader = store.openReader(id, 1);
        QVERIFY(reader);
        QCOMPARE(reader->readAll(), bytes);
    }

    void newRevisionReplacesAndFreesTheUnreferencedOldOne()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        const QByteArray firstBytes = patternBytes(2048, 6);
        const QByteArray secondBytes = patternBytes(3072, 7);
        const QString id = store.beginFromBytes(firstBytes, QStringLiteral("image/png"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);

        QCOMPARE(store.newRevision(id, secondBytes), quint64(2));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 2, 5000);
        QCOMPARE(ready.at(1).at(1).toULongLong(), quint64(2));
        QVERIFY(!store.openReader(id, 1));

        auto reader = store.openReader(id, 2);
        QVERIFY(reader);
        QCOMPARE(reader->readAll(), secondBytes);
    }

    void retainedRevisionOutlivesStoreAndAccountClear()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        const QByteArray bytes = patternBytes(2048, 11);
        std::shared_ptr<const void> lease;
        QString path;
        {
            AttachmentArtifactStore store;
            QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
            const QString id = store.beginFromBytes(bytes, QStringLiteral("image/png"));
            QVERIFY(!id.isEmpty());
            QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
            path = store.pathFor(id, 1);
            lease = store.retainRevision(id, 1);
            QVERIFY(lease);
            store.clearAccount();
            QVERIFY(QFileInfo::exists(path));
        }
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), bytes);
        file.close();
        lease.reset();
        QVERIFY(!QFileInfo::exists(path));
    }

    void openReaderKeepsTheOldRevisionUntilItIsClosed()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        useScratchRoot(root);
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });

        AttachmentArtifactStore store;
        QSignalSpy ready(&store, &AttachmentArtifactStore::ready);
        const QByteArray firstBytes = patternBytes(2048, 8);
        const QByteArray secondBytes = patternBytes(3072, 9);
        const QString id = store.beginFromBytes(firstBytes, QStringLiteral("image/png"));
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        auto oldReader = store.openReader(id, 1);
        QVERIFY(oldReader);

        QCOMPARE(store.newRevision(id, secondBytes), quint64(2));
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 2, 5000);
        QCOMPARE(oldReader->readAll(), firstBytes);
        auto secondOldReader = store.openReader(id, 1);
        QVERIFY(secondOldReader);
        QCOMPARE(secondOldReader->readAll(), firstBytes);

        oldReader.reset();
        secondOldReader.reset();
        QVERIFY(!store.openReader(id, 1));
    }
};

QTEST_GUILESS_MAIN(AttachmentArtifactTest)
#include "AttachmentArtifactTest.moc"
