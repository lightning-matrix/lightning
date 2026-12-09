#include "app/LogExport.h"
#include "backup/BackupFile.h"
#include "backup/BackupManifest.h"
#include "settings/SettingsPortable.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

using namespace backup;

namespace {

const QByteArray kKeys = QByteArrayLiteral(
    "-----BEGIN MEGOLM SESSION DATA-----\nnot a real encrypted key export\n"
    "-----END MEGOLM SESSION DATA-----");

QByteArray settingsDocument()
{
    settingsport::Document doc;
    doc.settings.insert(QStringLiteral("textScale"), 120);
    doc.settings.insert(QStringLiteral("reducedMotion"), true);
    doc.app = QStringLiteral("0.10.7");
    return settingsport::buildDocument(doc, QStringLiteral("2026-11-29T12:00:00Z"));
}

QByteArray withUnknownSetting(const QByteArray &document)
{
    QJsonObject root = QJsonDocument::fromJson(document).object();
    QJsonObject settings = root.value(QStringLiteral("settings")).toObject();
    settings.insert(QStringLiteral("notAnAllowedField"), 1);
    root.insert(QStringLiteral("settings"), settings);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

bool writeKeyFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const bool ok = file.write(bytes) == bytes.size();
    file.close();
    return ok;
}

QList<lightning::logexport::ZipEntry> readBundle(const QByteArray &zip, bool *ok)
{
    lightning::logexport::ZipLimits limits;
    limits.maxArchiveBytes = kMaxBundleBytes;
    limits.maxEntryBytes = kMaxKeyExportBytes;
    limits.maxTotalBytes = kMaxBundleBytes;
    limits.maxEntries = 3;
    limits.allowedNames = { QString::fromLatin1(kManifestEntryName),
                            QString::fromLatin1(kRoomKeysEntryName),
                            QString::fromLatin1(kSettingsEntryName) };
    limits.requiredNames = { QString::fromLatin1(kManifestEntryName),
                             QString::fromLatin1(kRoomKeysEntryName) };
    limits.perEntryBytes.insert(QString::fromLatin1(kManifestEntryName), kMaxManifestBytes);
    limits.perEntryBytes.insert(QString::fromLatin1(kRoomKeysEntryName), kMaxKeyExportBytes);
    limits.perEntryBytes.insert(QString::fromLatin1(kSettingsEntryName), kMaxSettingsBytes);
    return lightning::logexport::readZip(zip, limits, nullptr, ok);
}

const lightning::logexport::ZipEntry *findEntry(
    const QList<lightning::logexport::ZipEntry> &entries, const QString &name)
{
    for (const auto &entry : entries) {
        if (entry.name == name)
            return &entry;
    }
    return nullptr;
}

QByteArray readAll(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.readAll();
}

WriteRequest requestFor(const QString &target)
{
    WriteRequest request;
    request.targetPath = target;
    request.createdAt = QStringLiteral("2026-11-29T12:00:00Z");
    request.appVersion = QStringLiteral("0.10.7");
    request.scope = Scope::AllRooms;
    request.expectedTargetSet = snapshotTarget(target, &request.expectedTarget);
    request.writeKeys = [](const QString &path, QString *) { return writeKeyFile(path, kKeys); };
    return request;
}

QStringList leftovers(const QString &directory)
{
    return QDir(directory).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

bool ownerOnly(const QString &path)
{
    const QFileDevice::Permissions permissions = QFile::permissions(path);
    return !(permissions
             & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther));
}

}

class BackupFileTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init() { testing::setFault(testing::Fault::None); }
    void cleanup() { testing::setFault(testing::Fault::None); }

    void keysOnlyBundleRoundTripsThroughTheStrictParser()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        bool stagingPrivate = false;
        bool keyPrivate = false;
        QString stagingPath;

        WriteRequest request = requestFor(target);
        request.scope = Scope::SelectedRooms;
        request.selectedRoomCount = 2;
        request.writeKeys = [&](const QString &path, QString *) {
            stagingPath = QFileInfo(path).absolutePath();
            stagingPrivate = ownerOnly(stagingPath);
            return writeKeyFile(path, kKeys);
        };
        request.beforePublish = [&] {
            keyPrivate = ownerOnly(QDir(stagingPath).filePath(
                QString::fromLatin1(kRoomKeysEntryName)));
        };

        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.error.isEmpty());
        QVERIFY(!result.targetExisted);
        QVERIFY(!result.cleanupFailed);
        QVERIFY(stagingPrivate);
        QVERIFY(keyPrivate);
        QVERIFY(!stagingPath.isEmpty());
        QVERIFY(ownerOnly(target));
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        QCOMPARE(entries.size(), 2);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        const auto *manifestEntry = findEntry(entries, QString::fromLatin1(kManifestEntryName));
        QVERIFY(keys);
        QVERIFY(manifestEntry);
        QCOMPARE(keys->data, kKeys);

        const ParseResult parsed = parseManifest(manifestEntry->data);
        QVERIFY2(parsed.ok, qPrintable(parsed.error));
        QCOMPARE(parsed.manifest.scope, Scope::SelectedRooms);
        QCOMPARE(parsed.manifest.selectedRoomCount, qint64(2));
        QVERIFY(parsed.manifest.omissions.contains(Omission::MessageBodies));
        QVERIFY(parsed.manifest.omissions.contains(Omission::Media));
        QVERIFY(parsed.manifest.omissions.contains(Omission::Settings));
        QVERIFY(parsed.manifest.omissions.contains(Omission::UnselectedRooms));
        QCOMPARE(parsed.manifest.entries.size(), 1);
        QVERIFY(entryMatches(parsed.manifest.entries.first(), keys->data));
    }

    void settingsAreCheckedAndBoundIntoTheManifest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray settings = settingsDocument();
        WriteRequest request = requestFor(target);
        request.settings = settings;

        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::Ok);

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        QCOMPARE(entries.size(), 3);
        const auto *settingsEntry = findEntry(entries, QString::fromLatin1(kSettingsEntryName));
        const auto *manifestEntry = findEntry(entries, QString::fromLatin1(kManifestEntryName));
        QVERIFY(settingsEntry);
        QVERIFY(manifestEntry);
        QCOMPARE(settingsEntry->data, settings);

        const ParseResult parsed = parseManifest(manifestEntry->data);
        QVERIFY2(parsed.ok, qPrintable(parsed.error));
        QCOMPARE(parsed.manifest.entries.size(), 2);
        QVERIFY(!parsed.manifest.omissions.contains(Omission::Settings));
        for (const Entry &entry : parsed.manifest.entries) {
            const auto *zipEntry = findEntry(entries, entry.name);
            QVERIFY(zipEntry);
            QVERIFY(entryMatches(entry, zipEntry->data));
        }
    }

    void aSettingOutsideTheAllowListIsRefusedBeforeAnyWrite()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        WriteRequest request = requestFor(target);
        request.settings = withUnknownSetting(settingsDocument());
        bool writerRan = false;
        request.writeKeys = [&](const QString &path, QString *) {
            writerRan = true;
            return writeKeyFile(path, kKeys);
        };

        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::SettingsRejected);
        QVERIFY(!writerRan);
        QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(leftovers(dir.path()), QStringList{});
    }

    void anExistingTargetWithoutConsentIsUntouched()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        bool writerRan = false;

        WriteRequest request = requestFor(target);
        request.writeKeys = [&](const QString &path, QString *) {
            writerRan = true;
            return writeKeyFile(path, kKeys);
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetExists);
        QVERIFY(result.targetExisted);
        QVERIFY(!writerRan);
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void consentReplacesTheExistingTargetAfterTheCompleteBundleExists()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.targetExisted);
        QVERIFY(readAll(target) != QByteArrayLiteral("previous bundle"));

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        QVERIFY(findEntry(entries, QString::fromLatin1(kRoomKeysEntryName)));
    }

    void aFailedKeyWriterLeavesTheTargetByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.writeKeys = [](const QString &path, QString *) {
            QFile partial(path);
            if (!partial.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                return false;
            partial.write("partial key export");
            partial.close();
            return false;
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::KeyExportFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void cancellationAfterTheKeyWriterStopsCleansOnlyTheStaging()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        bool keep = true;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.keepGoing = [&] { return keep; };
        request.writeKeys = [&](const QString &path, QString *) {
            const bool written = writeKeyFile(path, kKeys);
            keep = false;
            return written;
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::WriteFailed);
        QCOMPARE(result.error, QStringLiteral("cancelled"));
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void diskFullDuringTheTemporaryWriteLeavesTheTargetByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        testing::setFault(testing::Fault::DiskFull);
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::WriteFailed);
        QCOMPARE(result.error, QStringLiteral("disk_full"));
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aFlushFailureLeavesTheTargetByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        testing::setFault(testing::Fault::Flush);
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::FlushFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aRenameFailureLeavesTheTargetByteIdentical()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        testing::setFault(testing::Fault::Rename);
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::RenameFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aSymlinkTargetIsRefusedAndTheVictimIsUntouched()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString victim = dir.filePath(QStringLiteral("victim"));
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(victim, QByteArrayLiteral("do not replace")));
        QVERIFY(QFile::link(victim, target));
        bool writerRan = false;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.writeKeys = [&](const QString &path, QString *) {
            writerRan = true;
            return writeKeyFile(path, kKeys);
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::SymlinkRefused);
        QVERIFY(!writerRan);
        QCOMPARE(readAll(victim), QByteArrayLiteral("do not replace"));
        QVERIFY(QFileInfo(target).isSymLink());
#else
        QSKIP("symlinks are not created on this platform");
#endif
    }

    void aSymlinkPlantedByTheKeyWriterIsNotFollowed()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QString victim = dir.filePath(QStringLiteral("victim"));
        QVERIFY(writeKeyFile(victim, QByteArrayLiteral("do not read or remove")));

        WriteRequest request = requestFor(target);
        request.writeKeys = [&](const QString &path, QString *) {
            return QFile::link(victim, path);
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::KeyExportFailed);
        QCOMPARE(readAll(victim), QByteArrayLiteral("do not read or remove"));
        QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("victim") });
#else
        QSKIP("symlinks are not created on this platform");
#endif
    }

    void aDestinationCreatedAfterChecksSurvivesWithoutConsent()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        bool created = false;

        WriteRequest request = requestFor(target);
        request.beforePublish = [&] {
            QFile late(target);
            if (late.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                late.write("late arrival");
                late.close();
                created = true;
            }
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetExists);
        QVERIFY(created);
        QVERIFY(result.targetExisted);
        QCOMPARE(readAll(target), QByteArrayLiteral("late arrival"));
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aSubstitutedStagingDirectoryIsNotCleaned()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        QString stagingPath;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.writeKeys = [&](const QString &path, QString *) {
            stagingPath = QFileInfo(path).absolutePath();
            const QString moved = stagingPath + QStringLiteral(".moved");
            if (!QDir().rename(stagingPath, moved))
                return false;
            if (!QDir().mkdir(stagingPath))
                return false;
            QFile decoy(QDir(stagingPath).filePath(
                QString::fromLatin1(kRoomKeysEntryName)));
            if (!decoy.open(QIODevice::WriteOnly))
                return false;
            decoy.write("not ours");
            decoy.close();
            return false;
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::StagingReplaced);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(target), before);
        QVERIFY(QFileInfo(QDir(stagingPath).filePath(
                              QString::fromLatin1(kRoomKeysEntryName)))
                    .exists());
    }

    void aPrivatePermissionFailureBeforePublicationPreservesTheTarget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        testing::setFault(testing::Fault::Permissions);
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::WriteFailed);
        QCOMPARE(result.error, QStringLiteral("permissions"));
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aTemporarySubstitutionAfterPreparationDoesNotEnterTheBundle()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray decoy = QByteArrayLiteral("decoy key bytes");
        QString substitutePath;
        QString movedPath;

        WriteRequest request = requestFor(target);
        request.beforePublish = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            const QString stagingPath = QDir(dir.path()).filePath(staging.first());
            const QStringList temps = QDir(stagingPath).entryList(
                { QStringLiteral(".destination.tmp-*") },
                QDir::Files | QDir::Hidden | QDir::System);
            if (temps.size() != 1)
                return;
            substitutePath = QDir(stagingPath).filePath(temps.first());
            movedPath = substitutePath + QStringLiteral(".moved");
            if (!QDir().rename(substitutePath, movedPath))
                return;
            QFile substitute(substitutePath);
            if (!substitute.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            substitute.write(decoy);
            substitute.close();
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(!substitutePath.isEmpty());
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(substitutePath), decoy);
        QVERIFY(QFileInfo(movedPath).exists());
        QVERIFY(!readAll(target).contains(decoy));

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        QVERIFY(keys);
        QCOMPARE(keys->data, kKeys);
#else
        QSKIP("temporary files cannot be renamed while open on this platform");
#endif
    }

    void aSubstitutedStagingDirectoryWithAKeyIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        QString stagingPath;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.writeKeys = [&](const QString &path, QString *) {
            stagingPath = QFileInfo(path).absolutePath();
            const QString moved = stagingPath + QStringLiteral(".moved");
            if (!QDir().rename(stagingPath, moved))
                return false;
            if (!QDir().mkdir(stagingPath))
                return false;
            QFile decoy(QDir(stagingPath).filePath(
                QString::fromLatin1(kRoomKeysEntryName)));
            if (!decoy.open(QIODevice::WriteOnly))
                return false;
            decoy.write("regular substitute key file");
            decoy.close();
            return true;
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::StagingReplaced);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(readAll(QDir(stagingPath).filePath(QString::fromLatin1(kRoomKeysEntryName))),
                 QByteArrayLiteral("regular substitute key file"));
    }

    void aCancellationAfterFlushLeavesTheDestinationAlone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        bool keep = true;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.keepGoing = [&] { return keep; };
        request.beforePublish = [&] { keep = false; };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::WriteFailed);
        QCOMPARE(result.error, QStringLiteral("cancelled"));
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });
    }

    void aStagingSubstitutionBetweenPreparationAndPublishIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        QString stagingPath;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.beforePublish = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            stagingPath = QDir(dir.path()).filePath(staging.first());
            const QString moved = stagingPath + QStringLiteral(".moved");
            if (!QDir().rename(stagingPath, moved))
                return;
            if (!QDir().mkdir(stagingPath))
                return;
            QFile decoy(QDir(stagingPath).filePath(
                QString::fromLatin1(kRoomKeysEntryName)));
            if (!decoy.open(QIODevice::WriteOnly))
                return;
            decoy.write("decoy key");
            decoy.close();
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(!stagingPath.isEmpty());
        QCOMPARE(result.status, WriteStatus::TemporaryChanged);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(readAll(QDir(stagingPath).filePath(QString::fromLatin1(kRoomKeysEntryName))),
                 QByteArrayLiteral("decoy key"));
    }

    void anExchangeAfterConsentButBeforeStartIsNotReplaced()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const QString moved = target + QStringLiteral(".moved");
        const QByteArray replacement = QByteArrayLiteral("replacement bytes");
        QVERIFY(QDir().rename(target, moved));
        QVERIFY(writeKeyFile(target, replacement));

        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetChanged);
        QCOMPARE(result.error, QStringLiteral("target_changed"));
        QCOMPARE(readAll(target), replacement);
        QCOMPARE(readAll(moved), QByteArrayLiteral("previous bundle"));
    }

    void aLateDestinationAfterConsentButBeforeStartIsNotReplaced()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("late arrival")));

        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetExists);
        QCOMPARE(readAll(target), QByteArrayLiteral("late arrival"));
    }

    void anExchangedConfirmedDestinationIsNotReplaced()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QString moved = target + QStringLiteral(".moved");
        const QByteArray replacement = QByteArrayLiteral("replacement bytes");

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.beforePublish = [&] {
            if (!QDir().rename(target, moved))
                return;
            QFile file(target);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            file.write(replacement);
            file.close();
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetChanged);
        QCOMPARE(result.error, QStringLiteral("target_changed"));
        QCOMPARE(readAll(target), replacement);
        QCOMPARE(readAll(moved), QByteArrayLiteral("previous bundle"));
    }

    void aLateDestinationAfterAbsentCheckIsNotReplaced()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.beforePublish = [&] {
            QFile file(target);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            file.write("late arrival");
            file.close();
        };
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::TargetExists);
        QVERIFY(result.targetExisted);
        QCOMPARE(readAll(target), QByteArrayLiteral("late arrival"));
    }

    void anEarlyStagingAcquisitionFailureLeavesTheTargetAlone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);

        testing::setFault(testing::Fault::StagingAcquire);
        WriteRequest request = requestFor(target);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::StagingFailed);
        QCOMPARE(result.error, QStringLiteral("staging_acquire"));
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(target), before);
        QVERIFY(!QDir(dir.path())
                     .entryList({ QStringLiteral(".lightning-backup-*") },
                                QDir::Dirs | QDir::Hidden | QDir::System)
                     .isEmpty());
    }

    void aStagingExchangeBeforeRemovalIsNotDeleted()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        QString stagingPath;
        bool exchanged = false;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.beforeStagingRemoval = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            stagingPath = QDir(dir.path()).filePath(staging.first());
            const QString moved = stagingPath + QStringLiteral(".moved");
            if (!QDir().rename(stagingPath, moved))
                return;
            if (!QDir().mkdir(stagingPath))
                return;
            QFile decoy(QDir(stagingPath).filePath(
                QString::fromLatin1(kRoomKeysEntryName)));
            if (!decoy.open(QIODevice::WriteOnly))
                return;
            decoy.write("decoy key");
            decoy.close();
            exchanged = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(exchanged);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(QDir(stagingPath).filePath(QString::fromLatin1(kRoomKeysEntryName))),
                 QByteArrayLiteral("decoy key"));
        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        QVERIFY(findEntry(entries, QString::fromLatin1(kRoomKeysEntryName)));
    }

#ifdef Q_OS_LINUX
    void linuxCommittedSourceSubstitutionIsNotPublished()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray decoy = QByteArrayLiteral("decoy key bytes");
        QString substitutePath;
        QString movedPath;
        bool substituted = false;

        WriteRequest request = requestFor(target);
        request.beforePublishCommit = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            const QString stagingPath = QDir(dir.path()).filePath(staging.first());
            const QStringList temps = QDir(stagingPath).entryList(
                { QStringLiteral(".publish.tmp-*") },
                QDir::Files | QDir::Hidden | QDir::System);
            if (temps.size() != 1)
                return;
            substitutePath = QDir(stagingPath).filePath(temps.first());
            movedPath = substitutePath + QStringLiteral(".moved");
            if (!QDir().rename(substitutePath, movedPath))
                return;
            QFile substitute(substitutePath);
            if (!substitute.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            substitute.write(decoy);
            substitute.close();
            substituted = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(substituted);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(substitutePath), decoy);
        QVERIFY(!readAll(target).contains(decoy));

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        QVERIFY(keys);
        QCOMPARE(keys->data, kKeys);
        QCOMPARE(readAll(movedPath), readAll(target));
    }
#endif

#ifdef Q_OS_WIN
    void windowsLateSourceSubstitutionIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray decoy = QByteArrayLiteral("decoy key bytes");
        QString substitutePath;
        bool substituted = false;

        WriteRequest request = requestFor(target);
        request.beforePublish = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            const QString stagingPath = QDir(dir.path()).filePath(staging.first());
            const QStringList temps = QDir(stagingPath).entryList(
                { QStringLiteral(".destination.tmp-*") },
                QDir::Files | QDir::Hidden | QDir::System);
            if (temps.size() != 1)
                return;
            substitutePath = QDir(stagingPath).filePath(temps.first());
            const QString moved = substitutePath + QStringLiteral(".moved");
            if (!QDir().rename(substitutePath, moved))
                return;
            QFile substitute(substitutePath);
            if (!substitute.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            substitute.write(decoy);
            substitute.close();
            substituted = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(substituted);
        QCOMPARE(result.status, WriteStatus::TemporaryChanged);
        QVERIFY(result.cleanupFailed);
        QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(readAll(substitutePath), decoy);
    }

    void windowsExchangedConfirmedDestinationIsPreserved()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QString moved = target + QStringLiteral(".moved");
        const QByteArray replacement = QByteArrayLiteral("replacement bytes");
        bool exchanged = false;

        WriteRequest request = requestFor(target);
        request.overwrite = true;
        request.beforePublish = [&] {
            if (!QDir().rename(target, moved))
                return;
            QFile file(target);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            file.write(replacement);
            file.close();
            exchanged = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(exchanged);
        QCOMPARE(result.status, WriteStatus::TargetChanged);
        QCOMPARE(readAll(target), replacement);
        QCOMPARE(readAll(moved), QByteArrayLiteral("previous bundle"));
    }

    void windowsCommittedSourceSubstitutionIsNotPublished()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray decoy = QByteArrayLiteral("decoy key bytes");
        QString substitutePath;
        QString movedPath;
        bool substituted = false;

        WriteRequest request = requestFor(target);
        request.beforePublishCommit = [&] {
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            const QString stagingPath = QDir(dir.path()).filePath(staging.first());
            const QStringList temps = QDir(stagingPath).entryList(
                { QStringLiteral(".publish.tmp-*") },
                QDir::Files | QDir::Hidden | QDir::System);
            if (temps.size() != 1)
                return;
            substitutePath = QDir(stagingPath).filePath(temps.first());
            movedPath = substitutePath + QStringLiteral(".moved");
            if (!QDir().rename(substitutePath, movedPath))
                return;
            QFile substitute(substitutePath);
            if (!substitute.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            substitute.write(decoy);
            substitute.close();
            substituted = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(substituted);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(substitutePath), decoy);
        QVERIFY(!QFileInfo::exists(movedPath));
        QVERIFY(!readAll(target).contains(decoy));

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        QVERIFY(keys);
        QCOMPARE(keys->data, kKeys);
    }

    void windowsSubstitutedCleanupEntryIsNotDeleted()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        const QByteArray decoy = QByteArrayLiteral("decoy key bytes");
        QString entryPath;
        QString movedPath;
        bool substituted = false;

        WriteRequest request = requestFor(target);
        request.beforeEntryRemoval = [&](const QString &name) {
            if (substituted || name != QString::fromLatin1(kRoomKeysEntryName))
                return;
            const QStringList staging = QDir(dir.path()).entryList(
                { QStringLiteral(".lightning-backup-*") },
                QDir::Dirs | QDir::Hidden | QDir::System);
            if (staging.size() != 1)
                return;
            const QString stagingPath = QDir(dir.path()).filePath(staging.first());
            entryPath = QDir(stagingPath).filePath(name);
            movedPath = entryPath + QStringLiteral(".moved");
            if (!QDir().rename(entryPath, movedPath))
                return;
            QFile substitute(entryPath);
            if (!substitute.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return;
            substitute.write(decoy);
            substitute.close();
            substituted = true;
        };
        const WriteResult result = writeBundle(request);
        QVERIFY(substituted);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(result.cleanupFailed);
        QCOMPARE(readAll(entryPath), decoy);
        QVERIFY(!QFileInfo::exists(movedPath));

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        QVERIFY(keys);
        QCOMPARE(keys->data, kKeys);
    }

    void windowsPublicationCommitsTheVerifiedSource()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("bundle.zip"));
        bool committed = false;

        WriteRequest request = requestFor(target);
        request.beforePublishCommit = [&] { committed = true; };
        const WriteResult result = writeBundle(request);
        QVERIFY(committed);
        QCOMPARE(result.status, WriteStatus::Ok);
        QVERIFY(!result.cleanupFailed);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("bundle.zip") });

        bool ok = false;
        const auto entries = readBundle(readAll(target), &ok);
        QVERIFY(ok);
        const auto *keys = findEntry(entries, QString::fromLatin1(kRoomKeysEntryName));
        QVERIFY(keys);
        QCOMPARE(keys->data, kKeys);
    }

    void windowsOwnerOnlyAclIsVerified()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("private-file"));
        QVERIFY(writeKeyFile(file, QByteArrayLiteral("x")));
        QVERIFY(testing::verifyPrivatePermissions(file, false));
        const QString folder = dir.filePath(QStringLiteral("private-dir"));
        QVERIFY(QDir().mkdir(folder));
        QVERIFY(testing::verifyPrivatePermissions(folder, true));
    }
#endif

    void stagingFailureDoesNotTouchAnExistingTarget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("exists.zip"));
        QVERIFY(writeKeyFile(target, QByteArrayLiteral("previous bundle")));
        const QByteArray before = readAll(target);
        const QString missingParent = dir.filePath(QStringLiteral("missing/exists.zip"));

        WriteRequest request = requestFor(missingParent);
        request.overwrite = true;
        const WriteResult result = writeBundle(request);
        QCOMPARE(result.status, WriteStatus::StagingFailed);
        QCOMPARE(readAll(target), before);
        QCOMPARE(leftovers(dir.path()), QStringList{ QStringLiteral("exists.zip") });
    }
};

QTEST_GUILESS_MAIN(BackupFileTest)

#include "BackupFileTest.moc"
