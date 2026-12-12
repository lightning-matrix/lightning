#include "backup/PortableBackupController.h"

#include "app/LogExport.h"
#include "app/SettingsManager.h"
#include "backup/BackupManifest.h"
#include "settings/SettingsPortable.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace {

class FakeImporter : public PortableBackupKeyImporter
{
public:
    using PortableBackupKeyImporter::PortableBackupKeyImporter;

    bool canImport() const override { return can; }
    bool startImport(quint64 opId, const QByteArray &encryptedKeys,
                     const QString &passphrase) override
    {
        ++calls;
        lastOp = opId;
        lastKeys = encryptedKeys;
        lastPassphrase = passphrase;
        return can;
    }
    bool startAuthenticate(quint64 opId, const QByteArray &encryptedKeys,
                           const QString &passphrase) override
    {
        ++authCalls;
        lastAuthOp = opId;
        lastKeys = encryptedKeys;
        lastPassphrase = passphrase;
        return canAuthenticate;
    }

    void emitStarted() { Q_EMIT started(lastOp); }
    void emitProgress(int imported, int total)
    {
        Q_EMIT progress(lastOp, imported, total);
    }
    void emitFinished(int imported, int total, int affected = 0,
                      const QStringList &roomIds = {})
    {
        Q_EMIT finished(lastOp, imported, total, affected, roomIds);
    }
    void emitFinishedFor(quint64 opId, int imported, int total, int affected = 0,
                         const QStringList &roomIds = {})
    {
        Q_EMIT finished(opId, imported, total, affected, roomIds);
    }
    void emitFailed(const QString &category) { Q_EMIT failed(lastOp, category); }
    void emitFailedFor(quint64 opId, const QString &category)
    {
        Q_EMIT failed(opId, category);
    }
    void emitAuthenticated() { Q_EMIT authenticated(lastAuthOp); }
    void emitAuthenticationFailed(const QString &category)
    {
        Q_EMIT authenticationFailed(lastAuthOp, category);
    }

    bool can = true;
    bool canAuthenticate = true;
    int calls = 0;
    int authCalls = 0;
    quint64 lastOp = 0;
    quint64 lastAuthOp = 0;
    QByteArray lastKeys;
    QString lastPassphrase;
};

class FakeBackend
{
public:
    bool start(quint64 opId, const QString &path, const QString &passphrase,
               bool authenticateOnly)
    {
        ++starts;
        lastOp = opId;
        lastPath = path;
        lastPassphrase = passphrase;
        lastAuthenticateOnly = authenticateOnly;
        return canStart;
    }

    bool canStart = true;
    bool active = false;
    int starts = 0;
    quint64 lastOp = 0;
    QString lastPath;
    QString lastPassphrase;
    bool lastAuthenticateOnly = false;
};

QByteArray validKeyExport(quint32 rounds = 500000, char ciphertext = 'c')
{
    QByteArray raw;
    raw.append(char(1));
    raw.append(QByteArray(16, 's'));
    raw.append(QByteArray(16, 'i'));
    raw.append(char((rounds >> 24) & 0xFF));
    raw.append(char((rounds >> 16) & 0xFF));
    raw.append(char((rounds >> 8) & 0xFF));
    raw.append(char(rounds & 0xFF));
    raw.append(QByteArray(8, ciphertext));
    raw.append(QByteArray(32, 'm'));
    return QByteArrayLiteral("-----BEGIN MEGOLM SESSION DATA-----\n")
        + raw.toBase64()
        + QByteArrayLiteral("\n-----END MEGOLM SESSION DATA-----");
}

QByteArray settingsDocument(const QVariantMap &values)
{
    settingsport::Document doc;
    doc.settings = values;
    doc.app = QStringLiteral("test");
    return settingsport::buildDocument(doc,
                                       QStringLiteral("2026-11-30T10:00:00.000Z"));
}

QByteArray recoveryBundle(const QByteArray &keys,
                          const QByteArray &settings = QByteArray())
{
    backup::Manifest manifest;
    manifest.createdAt = QStringLiteral("2026-11-30T10:00:00.000Z");
    manifest.appVersion = QStringLiteral("0.11.0");
    manifest.scope = backup::Scope::AllRooms;
    manifest.selectedRoomCount = 0;
    manifest.omissions = { backup::Omission::MessageBodies,
                           backup::Omission::Media };
    if (settings.isEmpty())
        manifest.omissions.append(backup::Omission::Settings);

    backup::Entry entry;
    if (!backup::makeEntry(QString::fromLatin1(backup::kRoomKeysEntryName),
                           keys, &entry))
        return {};
    manifest.entries.append(entry);
    if (!settings.isEmpty()) {
        if (!backup::makeEntry(QString::fromLatin1(backup::kSettingsEntryName),
                               settings, &entry))
            return {};
        manifest.entries.append(entry);
    }

    const QByteArray manifestBytes = backup::buildManifest(manifest);
    if (manifestBytes.isEmpty())
        return {};
    QList<lightning::logexport::ZipEntry> entries;
    entries.append({ QString::fromLatin1(backup::kManifestEntryName),
                     manifestBytes });
    entries.append({ QString::fromLatin1(backup::kRoomKeysEntryName), keys });
    if (!settings.isEmpty())
        entries.append({ QString::fromLatin1(backup::kSettingsEntryName),
                         settings });
    return lightning::logexport::writeZip(entries, QDateTime::currentDateTimeUtc());
}

QString writeFile(const QString &directory, const QString &name,
                  const QByteArray &bytes)
{
    const QString path = QDir(directory).filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    if (file.write(bytes) != bytes.size())
        return {};
    file.close();
    return path;
}

void prepareController(PortableBackupController *controller, FakeImporter *importer,
                       SettingsManager *settings)
{
    controller->setImporter(importer);
    controller->setSettings(settings);
    controller->setAccountId(QStringLiteral("@alice:example.org"));
}

}

class PortableBackupControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("PortableBackupControllerTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                           m_configHome.path());
    }

    void cleanup() { QSettings().clear(); }

    void malformedBundleIsRejectedBeforeAnyImportOrMutation()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = writeFile(dir.path(), QStringLiteral("bad.zip"),
                                       QByteArrayLiteral("not a zip"));
        QVERIFY(!path.isEmpty());

        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QCOMPARE(controller.state(), QStringLiteral("invalid"));
        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QCOMPARE(controller.settingsState(), QStringLiteral("none"));
    }

    void overBudgetEnvelopeIsRejectedBeforeAnyImportOrMutation()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        const QByteArray keys = QByteArrayLiteral("keys");
        QList<lightning::logexport::ZipEntry> entries;
        entries.append({ QString::fromLatin1(backup::kManifestEntryName),
                         QByteArrayLiteral("{}") });
        entries.append({ QString::fromLatin1(backup::kRoomKeysEntryName), keys });
        entries.append({ QString::fromLatin1(backup::kSettingsEntryName),
                         QByteArray(settingsport::kMaxFileBytes + 1, 'x') });
        const QByteArray zip = lightning::logexport::writeZip(
            entries, QDateTime::currentDateTimeUtc());
        QVERIFY(!zip.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = writeFile(dir.path(), QStringLiteral("large.zip"), zip);
        QVERIFY(!path.isEmpty());

        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void malformedKeyArmorBlocksPreviewAndSettingsOnly()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            QByteArrayLiteral("not a Megolm export"),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        QVERIFY(!bundle.isEmpty());
        const QString path = writeFile(dir.path(), QStringLiteral("bad-keys.zip"),
                                       bundle);
        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QCOMPARE(controller.state(), QStringLiteral("invalid"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QVERIFY(!controller.confirm(QString(), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void overCeilingWorkFactorBlocksPreviewAndSettingsOnly()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(1000001),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        QVERIFY(!bundle.isEmpty());
        const QString path = writeFile(dir.path(), QStringLiteral("heavy.zip"), bundle);
        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QCOMPARE(controller.state(), QStringLiteral("invalid"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QVERIFY(!controller.confirm(QString(), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void bridgePreflightRejectionBlocksPreviewAndAllSdkWork()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setKeyPreflight([](const QByteArray &, QString *category) {
            *category = QStringLiteral("unsupported_work_factor");
            return false;
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QVERIFY(!controller.confirm(QStringLiteral("pass"), false, true));
        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void tamperedKeysAreRejectedByTheManifestDigest()
    {
        QSettings().clear();
        SettingsManager settings;
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        backup::Manifest manifest;
        manifest.createdAt = QStringLiteral("2026-11-30T10:00:00.000Z");
        manifest.appVersion = QStringLiteral("0.11.0");
        manifest.scope = backup::Scope::AllRooms;
        manifest.selectedRoomCount = 0;
        manifest.omissions = { backup::Omission::MessageBodies,
                               backup::Omission::Media,
                               backup::Omission::Settings };
        backup::Entry entry;
        QVERIFY(backup::makeEntry(
            QString::fromLatin1(backup::kRoomKeysEntryName),
            validKeyExport(500000, 'A'), &entry));
        manifest.entries.append(entry);
        const QByteArray manifestBytes = backup::buildManifest(manifest);
        QVERIFY(!manifestBytes.isEmpty());
        const QByteArray bundle = lightning::logexport::writeZip(
            { { QString::fromLatin1(backup::kManifestEntryName), manifestBytes },
              { QString::fromLatin1(backup::kRoomKeysEntryName),
                validKeyExport(500000, 'B') } },
            QDateTime::currentDateTimeUtc());
        QVERIFY(!bundle.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = writeFile(dir.path(), QStringLiteral("tampered.zip"),
                                       bundle);
        QVERIFY(!controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(!controller.previewReady());
        QCOMPARE(importer.calls, 0);
    }

    void validPreviewStillRequiresExplicitConfirm()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray keys = validKeyExport();
        const QByteArray bundle = recoveryBundle(
            keys, settingsDocument({ { QStringLiteral("textScale"), 125 },
                                     { QStringLiteral("reducedMotion"), true } }));
        QVERIFY(!bundle.isEmpty());
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(!path.isEmpty());

        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.previewReady());
        QCOMPARE(controller.state(), QStringLiteral("previewed"));
        QCOMPARE(controller.bundleAppVersion(), QStringLiteral("0.11.0"));
        QCOMPARE(controller.bundleScope(), QStringLiteral("all_rooms"));
        QVERIFY(controller.bundleHasSettings());
        QCOMPARE(controller.settingsRejectedCount(), 0);
        QCOMPARE(controller.settingsUnknownCount(), 0);
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
        QVERIFY(controller.settingChanges().size() > 0);
    }

    void wrongPassphraseChangesNoSettingsOrKeys()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("wrong"), true, true));
        QCOMPARE(importer.calls, 1);
        QCOMPARE(controller.state(), QStringLiteral("importing"));
        importer.emitFailed(QStringLiteral("bad_passphrase"));

        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsMessage(),
                 QStringLiteral("The passphrase is incorrect, so portable "
                                "settings were not changed."));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);
    }

    void failedKeyImportExplainsTheSkippedSettingsOutcome()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("wrong"), true, true));
        importer.emitFailed(QStringLiteral("read_failed"));

        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QVERIFY(!controller.settingsMessage().isEmpty());
        QVERIFY(controller.settingsMessage().contains(
            QStringLiteral("settings were not changed")));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(settings.textScale(), 100);
    }

    void unavailableImporterExplainsTheSkippedSettingsOutcome()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        importer.can = false;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsMessage(),
                 QStringLiteral("Portable settings were not changed."));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void unavailableImporterLeavesKeysOnlySettingsMessageEmpty()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        importer.can = false;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, false));
        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("none"));
        QVERIFY(controller.settingsMessage().isEmpty());
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void keySuccessThenSettingsFailureIsPartialAndNotRolledBack()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        int applies = 0;
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setSettingsApplier([&applies](const QVariantMap &) {
            ++applies;
            return QStringList{ QStringLiteral("textScale") };
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitStarted();
        importer.emitProgress(2, 3);
        importer.emitFinished(3, 3, 2, { QStringLiteral("!room:example.org") });

        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.settingsState(), QStringLiteral("failed"));
        QCOMPARE(controller.state(), QStringLiteral("partial"));
        QCOMPARE(controller.keyImported(), 3);
        QCOMPARE(controller.keyTotal(), 3);
        QCOMPARE(controller.keyAffectedRooms(), 2);
        QCOMPARE(applies, 1);
        QCOMPARE(settings.textScale(), 100);
    }

    void settingsOnlyFailureNeverClaimsAKeyImport()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setSettingsApplier([](const QVariantMap &) {
            return QStringList{ QStringLiteral("textScale") };
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("authenticating"));
        importer.emitAuthenticated();
        QCOMPARE(controller.keyState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsState(), QStringLiteral("failed"));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QVERIFY(!controller.message().contains(QStringLiteral("Room keys")));
        QCOMPARE(settings.textScale(), 100);
    }

    void settingsOnlyInvalidAuthenticationChangesNothing()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("wrong"), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("authenticating"));
        importer.emitAuthenticationFailed(QStringLiteral("bad_passphrase"));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(controller.keyState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(settings.textScale(), 100);
    }

    void staleStandaloneTerminalCannotStartOrSettlePortableImport()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        PortableBackupImportAdapter adapter;
        adapter.setBackend([&backend] { return backend.canStart; },
                           [&backend](quint64 opId, const QString &path,
                                      const QString &passphrase, bool auth) {
                               return backend.start(opId, path, passphrase, auth);
                           });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        const quint64 standalone =
            adapter.startStandaloneImport(QStringLiteral("/tmp/standalone.txt"),
                                          QStringLiteral("pass"));
        QVERIFY(standalone != 0);
        QCOMPARE(backend.starts, 1);
        QVERIFY(!adapter.idle());
        backend.canStart = true;

        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(backend.starts, 1);
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsMessage(),
                 QStringLiteral("Portable settings were not changed."));
        QCOMPARE(settings.textScale(), 100);

        QSignalSpy finished(&adapter, &PortableBackupKeyImporter::finished);
        adapter.backendFinished(standalone, 5, 5, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().at(0).toULongLong(), standalone);
        QVERIFY(adapter.idle());
        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(settings.textScale(), 100);

        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(backend.starts, 2);
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        adapter.backendFinished(adapter.currentOp(), 2, 2, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
        QCOMPARE(settings.textScale(), 125);
    }

    void standaloneFailuresHaveOneProductionOwner()
    {
        const QString path = QFINDTESTDATA("../src/app/AppController.cpp");
        QVERIFY(!path.isEmpty());
        QFile source(path);
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray code = source.readAll();
        QCOMPARE(code.count("&RustSdkMatrixClient::roomKeyImportFailed"), 1);
    }

    void standaloneUiReceivesSynchronousDispatchFailure()
    {
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [] { return true; },
            [&adapter](quint64 opId, const QString &, const QString &, bool) {
                adapter.backendStarted(opId);
                adapter.backendProgress(opId, 0, 1);
                adapter.backendFailed(opId, QStringLiteral("import_failed"));
                return true;
            });
        quint64 uiOp = 0;
        QStringList states;
        QString failure;
        int progress = -1;
        connect(&adapter, &PortableBackupKeyImporter::started,
                this, [&uiOp, &states](quint64 opId) {
                    if (opId == uiOp)
                        states.append(QStringLiteral("importing"));
                });
        connect(&adapter, &PortableBackupKeyImporter::progress,
                this, [&uiOp, &progress](quint64 opId, int, int total) {
                    if (opId == uiOp)
                        progress = total;
                });
        connect(&adapter, &PortableBackupKeyImporter::failed,
                this, [&uiOp, &states, &failure](quint64 opId,
                                                const QString &category) {
                    if (opId != uiOp)
                        return;
                    states.append(QStringLiteral("failed"));
                    failure = category;
                    uiOp = 0;
                });

        uiOp = adapter.startStandaloneImport(QStringLiteral("/tmp/standalone.txt"),
                                             QStringLiteral("pass"));
        QVERIFY(uiOp != 0);
        QTRY_COMPARE(states.size(), 2);
        QCOMPARE(states, (QStringList{QStringLiteral("importing"),
                                      QStringLiteral("failed")}));
        QCOMPARE(progress, 1);
        QCOMPARE(failure, QStringLiteral("import_failed"));
        QCOMPARE(uiOp, quint64(0));
        QVERIFY(adapter.idle());
    }

    void standaloneUiUsesRecoveredTerminalAndIgnoresDuplicate()
    {
        FakeBackend backend;
        backend.active = true;
        bool lost = false;
        PortableBackupImportTerminal recovered;
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [&backend] { return backend.canStart; },
            [&backend](quint64 opId, const QString &path,
                       const QString &passphrase, bool auth) {
                return backend.start(opId, path, passphrase, auth);
            },
            [&backend] { return backend.active; },
            [&lost, &recovered](quint64) {
                return lost ? recovered : PortableBackupImportTerminal{};
            });

        quint64 uiOp = 0;
        int uiImported = 0;
        QString uiState;
        connect(&adapter, &PortableBackupKeyImporter::started,
                [&uiOp, &uiState](quint64 opId) {
                    if (opId == uiOp)
                        uiState = QStringLiteral("importing");
                });
        connect(&adapter, &PortableBackupKeyImporter::finished,
                [&uiOp, &uiImported, &uiState](quint64 opId, int imported,
                                               int, int, const QStringList &) {
                    if (opId != uiOp)
                        return;
                    uiState = QStringLiteral("done");
                    uiImported = imported;
                });
        connect(&adapter, &PortableBackupKeyImporter::failed,
                [&uiOp, &uiState](quint64 opId, const QString &) {
                    if (opId == uiOp)
                        uiState = QStringLiteral("failed");
                });

        uiOp = adapter.startStandaloneImport(QStringLiteral("/tmp/standalone.txt"),
                                             QStringLiteral("pass"));
        QVERIFY(uiOp != 0);
        adapter.backendStarted(uiOp);
        QCOMPARE(uiState, QStringLiteral("importing"));

        lost = true;
        backend.active = false;
        recovered.valid = true;
        recovered.ok = true;
        recovered.imported = 4;
        QTRY_COMPARE(uiState, QStringLiteral("done"));
        QCOMPARE(uiImported, 4);

        const quint64 oldOp = uiOp;
        lost = false;
        recovered = PortableBackupImportTerminal{};
        backend.active = true;
        uiOp = adapter.startStandaloneImport(QStringLiteral("/tmp/next.txt"),
                                             QStringLiteral("pass"));
        adapter.backendStarted(uiOp);
        QCOMPARE(uiState, QStringLiteral("importing"));
        adapter.backendFinished(oldOp, 99, 99, 99,
                                { QStringLiteral("!old:example.org") });
        adapter.backendFailed(oldOp, QStringLiteral("bad_passphrase"));
        QCOMPARE(uiState, QStringLiteral("importing"));
        QCOMPARE(uiImported, 4);
        adapter.backendFinished(uiOp, 2, 2, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(uiState, QStringLiteral("done"));
        QCOMPARE(uiImported, 2);
    }

    void retiredStagingIsReleasedByHandleRetirementWithoutTerminal()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        quint64 handleGeneration = 7;
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [&backend] { return backend.canStart; },
            [&backend](quint64 opId, const QString &path,
                       const QString &passphrase, bool auth) {
                return backend.start(opId, path, passphrase, auth);
            },
            {}, {}, [&handleGeneration] { return handleGeneration; });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString oldPath = backend.lastPath;
        QVERIFY(QFile::exists(oldPath));

        adapter.retire();
        ++handleGeneration;
        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString newPath = backend.lastPath;
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QVERIFY(QFile::exists(oldPath));
        QVERIFY(QFile::exists(newPath));

        adapter.releaseRetired(handleGeneration, true, 0);
        QVERIFY(QFile::exists(oldPath));
        adapter.releaseRetired(7, false, 0);
        QVERIFY(QFile::exists(oldPath));
        QVERIFY(QFile::exists(newPath));
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));

        adapter.releaseRetired(7, true, 0);
        QVERIFY(!QFile::exists(oldPath));
        QVERIFY(QFile::exists(newPath));
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));

        adapter.backendFinished(adapter.currentOp(), 1, 1, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
    }

    void retiredStagingAwaitsTheReaderReceiptNotHandleDestruction()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        quint64 handleGeneration = 11;
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [&backend] { return backend.canStart; },
            [&backend](quint64 opId, const QString &path,
                       const QString &passphrase, bool auth) {
                return backend.start(opId, path, passphrase, auth);
            },
            {}, {}, [&handleGeneration] { return handleGeneration; });
        bool readerStopped = false;
        QList<quint64> forgotten;
        adapter.setRetirementReceipts(
            [&readerStopped](quint64 receipt) {
                return receipt == 42 && readerStopped;
            },
            [&forgotten](quint64 receipt) { forgotten.append(receipt); });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString oldPath = backend.lastPath;
        const quint64 oldOp = adapter.currentOp();
        QVERIFY(QFile::exists(oldPath));

        adapter.retire();
        ++handleGeneration;
        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString newPath = backend.lastPath;
        QVERIFY(QFile::exists(oldPath));
        QVERIFY(QFile::exists(newPath));

        // The handle was destroyed without joining the old reader. Only the
        // receipt can release the old staging, and it has not fired yet.
        adapter.releaseRetired(11, false, 42);
        QTest::qWait(400);
        QVERIFY(QFile::exists(oldPath));
        QVERIFY(forgotten.isEmpty());
        QVERIFY(QFile::exists(newPath));
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QCOMPARE(settings.textScale(), 100);

        // The retired reader stops: the receipt releases only the old staging.
        readerStopped = true;
        QTRY_VERIFY(!QFile::exists(oldPath));
        QCOMPARE(forgotten.size(), 1);
        QCOMPARE(forgotten.first(), quint64(42));
        QVERIFY(QFile::exists(newPath));
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QCOMPARE(settings.textScale(), 100);

        // A terminal from the retired operation still cannot settle the new one.
        adapter.backendFinished(oldOp, 99, 99, 99,
                                { QStringLiteral("!old:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QCOMPARE(controller.settingsState(), QStringLiteral("none"));
        QCOMPARE(settings.textScale(), 100);

        adapter.backendFinished(adapter.currentOp(), 1, 1, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
    }

    void oldTerminalCannotSettleTheReplacementOperation()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        PortableBackupImportAdapter adapter;
        adapter.setBackend([&backend] { return backend.canStart; },
                           [&backend](quint64 opId, const QString &path,
                                      const QString &passphrase, bool auth) {
                               return backend.start(opId, path, passphrase, auth);
                           });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const quint64 oldOp = adapter.currentOp();
        const QString oldPath = backend.lastPath;
        adapter.retire();
        controller.setAccountId(QStringLiteral("@bob:example.org"));

        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const quint64 newOp = adapter.currentOp();
        QVERIFY(newOp != oldOp);

        adapter.backendFinished(oldOp, 99, 99, 99,
                                { QStringLiteral("!old:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QCOMPARE(controller.settingsState(), QStringLiteral("none"));
        QCOMPARE(settings.textScale(), 100);
        QVERIFY(!QFile::exists(oldPath));

        adapter.backendFinished(newOp, 2, 2, 1,
                                { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
    }

    void aLostTerminalIsReconciledFromTheDurableRecord()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        backend.active = true;
        bool lost = false;
        PortableBackupImportTerminal recovered;
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [&backend] { return backend.canStart; },
            [&backend](quint64 opId, const QString &path,
                       const QString &passphrase, bool auth) {
                return backend.start(opId, path, passphrase, auth);
            },
            [&backend] { return backend.active; },
            [&lost, &recovered](quint64) {
                return lost ? recovered : PortableBackupImportTerminal{};
            });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString staging = backend.lastPath;
        QVERIFY(QFile::exists(staging));

        // The terminal event is lost; the worker finished and left its durable
        // record behind.
        lost = true;
        backend.active = false;
        recovered.valid = true;
        recovered.ok = true;
        recovered.imported = 4;
        recovered.total = 4;
        recovered.affectedRooms = 1;
        recovered.roomIds = { QStringLiteral("!room:example.org") };
        QTRY_COMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
        QCOMPARE(settings.textScale(), 125);
        QVERIFY(adapter.idle());
        QVERIFY(!QFile::exists(staging));
    }

    void aLostTerminalWithoutRecordReleasesAndCleansUp()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        backend.active = true;
        PortableBackupImportAdapter adapter;
        adapter.setBackend(
            [&backend] { return backend.canStart; },
            [&backend](quint64 opId, const QString &path,
                       const QString &passphrase, bool auth) {
                return backend.start(opId, path, passphrase, auth);
            },
            [&backend] { return backend.active; },
            [](quint64) { return PortableBackupImportTerminal{}; });
        PortableBackupController controller;
        controller.setImporter(&adapter);
        controller.setSettings(&settings);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const QString staging = backend.lastPath;

        backend.active = false;
        QTRY_COMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(settings.textScale(), 100);
        QVERIFY(adapter.idle());
        QVERIFY(!QFile::exists(staging));
    }

    void retiringAccountARetainsItsSnapshotAndReleasesAccountB()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeBackend backend;
        QString oldPath;
        {
            PortableBackupImportAdapter adapter;
            adapter.setBackend([&backend] { return backend.canStart; },
                               [&backend](quint64 opId, const QString &path,
                                          const QString &passphrase, bool auth) {
                                   return backend.start(opId, path, passphrase, auth);
                               });
            PortableBackupController controller;
            controller.setImporter(&adapter);
            controller.setSettings(&settings);
            controller.setAccountId(QStringLiteral("@alice:example.org"));

            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QByteArray bundle = recoveryBundle(
                validKeyExport(),
                settingsDocument({ { QStringLiteral("textScale"), 125 } }));
            const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"),
                                           bundle);
            QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
            QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
            QCOMPARE(backend.starts, 1);
            oldPath = backend.lastPath;
            QVERIFY(QFile::exists(oldPath));
            const quint64 oldGeneration = adapter.generation();

            // Account A's SDK handle is retired before its terminal arrives.
            adapter.retire();
            controller.setAccountId(QStringLiteral("@bob:example.org"));
            QVERIFY(adapter.idle());
            QVERIFY(adapter.generation() > oldGeneration);
            QVERIFY(QFile::exists(oldPath));

            QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
            QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
            QCOMPARE(backend.starts, 2);
            QVERIFY(backend.lastPath != oldPath);
            adapter.backendFinished(adapter.currentOp(), 2, 2, 1,
                                    { QStringLiteral("!room:example.org") });
            QCOMPARE(controller.keyState(), QStringLiteral("success"));
            QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
            QCOMPARE(settings.textScale(), 125);

            // A duplicate terminal after settlement changes nothing.
            adapter.backendFinished(99, 99, 99, 9,
                                    { QStringLiteral("!other:example.org") });
            QCOMPARE(controller.keyState(), QStringLiteral("success"));
            QCOMPARE(settings.textScale(), 125);
            QVERIFY(QFile::exists(oldPath));
        }
        QVERIFY(!QFile::exists(oldPath));
    }

    void keyAndSettingsSuccessAreReportedTogether()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitFinished(4, 4, 1, { QStringLiteral("!room:example.org") });

        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
    }

    void settingsOnlyDoesNotCallTheSdkImporter()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("authenticating"));
        importer.emitAuthenticated();
        QCOMPARE(controller.keyState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
    }

    void cancelAfterAcceptedImportIsIndeterminateAndNeverReplays()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);

        controller.cancel();
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsMessage(),
                 QStringLiteral("Portable settings were not changed."));
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinished(2, 2, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);
    }

    void timeoutAfterAcceptedImportIsIndeterminateAndNeverReplays()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setImportTimeoutMs(20);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));

        QTRY_COMPARE(controller.state(), QStringLiteral("timed_out"));
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsMessage(),
                 QStringLiteral("Portable settings were not changed."));
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinished(1, 1, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("timed_out"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);
    }

    void duplicateCompletionIsSettledOnce()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        int applies = 0;
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setSettingsApplier([&applies](const QVariantMap &) {
            ++applies;
            return QStringList();
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));

        importer.emitFinished(3, 3, 1, { QStringLiteral("!room:example.org") });
        importer.emitFinished(99, 99, 9, { QStringLiteral("!other:example.org") });

        QCOMPARE(controller.keyImported(), 3);
        QCOMPARE(controller.keyTotal(), 3);
        QCOMPARE(controller.keyAffectedRooms(), 1);
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(applies, 1);
        QCOMPARE(importer.calls, 1);
    }

    void accountSwitchCannotApplyAPreviewedBundle()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QVERIFY(!controller.previewReady());
        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void accountSwitchDuringAcceptedImportRejectsTheLateResult()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        importer.emitFinished(2, 2, 1, { QStringLiteral("!room:example.org") });

        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);
    }

    void settingsOnlyFailureIsAFailureNotAPartialRestore()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        int applies = 0;
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setSettingsApplier([&applies](const QVariantMap &) {
            ++applies;
            return QStringList{ QStringLiteral("textScale") };
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("authenticating"));
        importer.emitAuthenticated();
        QCOMPARE(applies, 1);
        QCOMPARE(controller.keyState(), QStringLiteral("skipped"));
        QCOMPARE(controller.settingsState(), QStringLiteral("failed"));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QCOMPARE(controller.message(), controller.settingsMessage());
        QVERIFY(!controller.message().contains(
            QStringLiteral("Room keys were imported")));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 0);
    }

    void indeterminateImportRefusesASecondConfirm()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);

        controller.cancel();
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));

        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinished(2, 2, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(importer.calls, 1);
    }

    void indeterminateImportCannotBeDiscardedByOpeningAnotherBundle()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString first = writeFile(dir.path(), QStringLiteral("first.zip"), bundle);
        const QString second = writeFile(dir.path(), QStringLiteral("second.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(first)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        controller.cancel();
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));

        QVERIFY(!controller.preview(QUrl::fromLocalFile(second)));
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(importer.calls, 1);
        QCOMPARE(settings.textScale(), 100);
    }

    void detachedImportSurvivesCancelAndClearUntilTheTerminal_data()
    {
        QTest::addColumn<QString>("detach");
        QTest::newRow("explicit cancel") << QStringLiteral("cancel");
        QTest::newRow("timeout") << QStringLiteral("timeout");
    }

    void detachedImportSurvivesCancelAndClearUntilTheTerminal()
    {
        QFETCH(QString, detach);
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setImportTimeoutMs(20);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString first = writeFile(dir.path(), QStringLiteral("first.zip"), bundle);
        const QString second = writeFile(dir.path(), QStringLiteral("second.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(first)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);
        const quint64 acceptedOp = importer.lastOp;

        if (detach == QLatin1String("cancel")) {
            controller.cancel();
            QCOMPARE(controller.state(), QStringLiteral("canceled"));
        } else {
            QTRY_COMPARE(controller.state(), QStringLiteral("timed_out"));
        }
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QVERIFY(controller.previewReady());
        const QString heldState = controller.state();

        controller.clear();
        controller.cancel();
        controller.clear();
        QCOMPARE(controller.state(), heldState);
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.accountId(), QStringLiteral("@alice:example.org"));
        QVERIFY(controller.previewReady());

        QVERIFY(!controller.preview(QUrl::fromLocalFile(second)));
        QVERIFY(!controller.confirm(QStringLiteral("pass"), true, true));
        QCOMPARE(importer.calls, 1);
        QCOMPARE(importer.lastOp, acceptedOp);
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinishedFor(acceptedOp, 2, 2, 1,
                                 { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), heldState);
        QCOMPARE(controller.keyImported(), 2);
        QCOMPARE(controller.keyTotal(), 2);
        QCOMPARE(controller.keyAffectedRooms(), 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);

        importer.emitFinishedFor(acceptedOp, 9, 9, 3,
                                 { QStringLiteral("!other:example.org") });
        QCOMPARE(controller.keyImported(), 2);
        QCOMPARE(controller.keyAffectedRooms(), 1);

        controller.clear();
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QVERIFY(!controller.previewReady());
    }

    void keyOnlySuccessLeavesSettingsUntouched()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(controller.confirm(QStringLiteral("pass"), true, false));
        importer.emitFinished(5, 5, 2, { QStringLiteral("!room:example.org") });

        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(controller.keyImported(), 5);
        QCOMPARE(controller.keyTotal(), 5);
        QCOMPARE(controller.keyAffectedRooms(), 2);
        QCOMPARE(settings.textScale(), 100);
    }

    void confirmingNothingLeavesThePreviewUntouched()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));

        QVERIFY(!controller.confirm(QString(), false, false));
        QCOMPARE(controller.state(), QStringLiteral("previewed"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QCOMPARE(controller.settingsState(), QStringLiteral("none"));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(settings.textScale(), 100);
        QVERIFY(!controller.message().isEmpty());
    }

    void identicalSettingsPreviewAsNoChange()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(125);
        int writes = 0;
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setSettingsApplier([&writes](const QVariantMap &) {
            ++writes;
            return QStringList();
        });

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.settingChanges().isEmpty());
        QCOMPARE(controller.settingsRejectedCount(), 0);
        QCOMPARE(controller.settingsUnknownCount(), 0);

        QVERIFY(controller.confirm(QStringLiteral("pass"), false, true));
        QCOMPARE(importer.calls, 0);
        QCOMPARE(importer.authCalls, 1);
        QCOMPARE(controller.settingsState(), QStringLiteral("authenticating"));
        importer.emitAuthenticated();
        QCOMPARE(writes, 0);
        QCOMPARE(controller.settingsState(), QStringLiteral("unchanged"));
        QCOMPARE(controller.state(), QStringLiteral("unchanged"));
        QVERIFY(!controller.message().isEmpty());
        QCOMPARE(settings.textScale(), 125);
    }

    void duplicateKeyImportLeavesSettingsUntouched()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, false));
        importer.emitProgress(0, 4);
        QSignalSpy changed(&controller, &PortableBackupController::changed);
        changed.clear();
        importer.emitFinished(0, 4, 0);

        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(controller.keyTotal(), 4);
        QCOMPARE(controller.keyAffectedRooms(), 0);
        QCOMPARE(controller.keyState(), QStringLiteral("unchanged"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.state(), QStringLiteral("unchanged"));
        QVERIFY(!controller.keyMessage().isEmpty());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinished(0, 9, 0);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.keyTotal(), 4);
    }

    void duplicateKeyImportStillAppliesChangedSettings()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitProgress(0, 3);
        QSignalSpy changed(&controller, &PortableBackupController::changed);
        changed.clear();
        importer.emitFinished(0, 3, 0);

        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(controller.keyTotal(), 3);
        QCOMPARE(controller.keyAffectedRooms(), 0);
        QCOMPARE(controller.keyState(), QStringLiteral("unchanged"));
        QCOMPARE(controller.settingsState(), QStringLiteral("applied"));
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(settings.textScale(), 125);
        QCOMPARE(changed.count(), 1);

        importer.emitFinished(7, 7, 2);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.keyTotal(), 3);
        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(settings.textScale(), 125);
    }

    void duplicateKeyImportAfterDetachmentIsReported_data()
    {
        QTest::addColumn<QString>("detach");
        QTest::newRow("explicit cancel") << QStringLiteral("cancel");
        QTest::newRow("timeout") << QStringLiteral("timeout");
    }

    void duplicateKeyImportAfterDetachmentIsReported()
    {
        QFETCH(QString, detach);
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setImportTimeoutMs(20);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const quint64 acceptedOp = importer.lastOp;

        if (detach == QLatin1String("cancel")) {
            controller.cancel();
            QCOMPARE(controller.state(), QStringLiteral("canceled"));
        } else {
            QTRY_COMPARE(controller.state(), QStringLiteral("timed_out"));
        }
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        QSignalSpy changed(&controller, &PortableBackupController::changed);
        changed.clear();

        importer.emitFinishedFor(acceptedOp, 0, 2, 0);

        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(controller.keyTotal(), 2);
        QCOMPARE(controller.keyAffectedRooms(), 0);
        QCOMPARE(controller.keyState(), QStringLiteral("unchanged"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.state(),
                 detach == QLatin1String("cancel") ? QStringLiteral("canceled")
                                                   : QStringLiteral("timed_out"));
        QVERIFY(!controller.keyMessage().isEmpty());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(settings.textScale(), 100);

        importer.emitFinishedFor(acceptedOp, 5, 5, 1);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(controller.keyTotal(), 2);
        QCOMPARE(settings.textScale(), 100);
    }

    void accountSwitchAfterStartedRejectsTheLateResult()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitStarted();

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        importer.emitFinished(2, 2, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QCOMPARE(settings.textScale(), 100);
    }

    void accountSwitchAfterProgressRejectsTheLateFailure()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitStarted();
        importer.emitProgress(2, 4);
        QCOMPARE(controller.keyImported(), 2);

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        importer.emitFailed(QStringLiteral("bad_passphrase"));
        QCOMPARE(controller.keyState(), QStringLiteral("none"));
        QCOMPARE(controller.state(), QStringLiteral("idle"));
        QCOMPARE(controller.keyImported(), 0);
        QCOMPARE(settings.textScale(), 100);
    }

    void thePreviousAccountsLateCompletionCannotSettleTheNextAccountsImport()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const quint64 firstOp = importer.lastOp;

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        const quint64 secondOp = importer.lastOp;
        QVERIFY(firstOp != secondOp);
        QCOMPARE(importer.calls, 2);

        importer.emitFinishedFor(firstOp, 9, 9, 3,
                                 { QStringLiteral("!first:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));
        QCOMPARE(controller.keyImported(), 0);
        importer.emitFailedFor(firstOp, QStringLiteral("bad_passphrase"));
        QCOMPARE(controller.keyState(), QStringLiteral("importing"));

        importer.emitFinishedFor(secondOp, 2, 2, 1,
                                 { QStringLiteral("!second:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.keyImported(), 2);
        QCOMPARE(controller.keyTotal(), 2);
        QCOMPARE(controller.keyAffectedRooms(), 1);
    }

    void duplicateCompletionSettlesTheUiOnce()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        QSignalSpy changed(&controller, &PortableBackupController::changed);
        changed.clear();

        importer.emitFinished(3, 3, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(changed.count(), 1);
        importer.emitFinished(99, 99, 9, { QStringLiteral("!other:example.org") });
        QCOMPARE(changed.count(), 1);
        QCOMPARE(controller.keyImported(), 3);
        QCOMPARE(controller.keyAffectedRooms(), 1);
        QCOMPARE(controller.state(), QStringLiteral("success"));
    }

    void progressAndFailureAfterCompletionAreIgnored()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        importer.emitFinished(3, 3, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.state(), QStringLiteral("success"));

        importer.emitProgress(9, 9);
        importer.emitFailed(QStringLiteral("bad_passphrase"));
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QCOMPARE(controller.keyImported(), 3);
        QCOMPARE(controller.keyTotal(), 3);
        QCOMPARE(settings.textScale(), 125);
    }

    void timeoutThenSuccessThenFailureSettlesOnce()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);
        controller.setImportTimeoutMs(20);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));

        QTRY_COMPARE(controller.state(), QStringLiteral("timed_out"));
        QCOMPARE(controller.keyState(), QStringLiteral("indeterminate"));
        importer.emitFinished(2, 2, 1, { QStringLiteral("!room:example.org") });
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("timed_out"));

        importer.emitFailed(QStringLiteral("bad_passphrase"));
        QCOMPARE(controller.keyState(), QStringLiteral("success"));
        QCOMPARE(controller.state(), QStringLiteral("timed_out"));
        QCOMPARE(settings.textScale(), 100);
    }

    void cancelThenFailureReportsTheActualFailure()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(100);
        FakeImporter importer;
        PortableBackupController controller;
        prepareController(&controller, &importer, &settings);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray bundle = recoveryBundle(
            validKeyExport(),
            settingsDocument({ { QStringLiteral("textScale"), 125 } }));
        const QString path = writeFile(dir.path(), QStringLiteral("ok.zip"), bundle);
        QVERIFY(controller.preview(QUrl::fromLocalFile(path)));
        QVERIFY(controller.confirm(QStringLiteral("pass"), true, true));
        controller.cancel();

        importer.emitFailed(QStringLiteral("bad_passphrase"));
        QCOMPARE(controller.keyState(), QStringLiteral("failed"));
        QCOMPARE(controller.settingsState(), QStringLiteral("skipped"));
        QCOMPARE(controller.state(), QStringLiteral("canceled"));
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(importer.calls, 1);
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_GUILESS_MAIN(PortableBackupControllerTest)
#include "PortableBackupControllerTest.moc"
