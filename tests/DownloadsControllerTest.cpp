
#include "app/DownloadsController.h"
#include "app/FileChooser.h"
#include "app/FileLauncher.h"
#include "app/SandboxEnvironment.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "media/MediaBridge.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QImage>
#include <QJsonObject>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#if defined(Q_OS_LINUX)
#include <sys/xattr.h>
#endif

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    struct Fetch { quint64 opId; QString key; };
    QList<Fetch> fetches;
    QList<quint64> cancels;
    bool acknowledgeCancels = true;

    bool supportsMediaBridge() const override { return true; }
    quint64 fetchMedia(const QString &mediaKey, int, int) override
    {
        const quint64 op = nextOp++;
        fetches.append({op, mediaKey});
        return op;
    }
    quint64 fetchMxcThumbnail(const QString &, int, int) override
    {
        return nextOp++;
    }
    void cancelMediaFetch(quint64 opId) override
    {
        cancels.append(opId);
        if (acknowledgeCancels)
            Q_EMIT operationCancelled(opId);
    }
    void finishCancel(quint64 opId) { Q_EMIT operationCancelled(opId); }
    void succeed(quint64 opId, const QByteArray &bytes,
                 const QString &mime =
                     QStringLiteral("application/octet-stream"),
                 const QString &filename = QString())
    {
        Q_EMIT mediaReady(opId, QString(), 0, bytes, mime, filename);
    }
    void fail(quint64 opId, const QString &category)
    {
        Q_EMIT mediaFailed(opId, QString(), 0, category);
    }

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
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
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

struct LaunchLog
{
    QList<QUrl> opened;
    QList<QPair<QString, QStringList>> started;
    QList<QUrl> shown;
    QStringList portalDirs;
    QStringList portalFiles;
    QStringList hostPathAsked;
    QString hostPath;
    bool fileManagerAnswers = true;
    bool portalAnswers = true;
    bool portalFileAnswers = true;
    bool startSucceeds = true;
};

FileLauncher::Hooks hooksFor(LaunchLog &log)
{
    FileLauncher::Hooks hooks;
    hooks.openUrl = [&log](const QUrl &url) {
        log.opened.append(url);
        return true;
    };
    hooks.startDetached = [&log](const QString &program,
                                 const QStringList &args) {
        log.started.append({program, args});
        return log.startSucceeds;
    };
    hooks.showItems = [&log](const QUrl &uri, std::function<void(bool)> done) {
        log.shown.append(uri);
        done(log.fileManagerAnswers);
    };
    hooks.portalOpenDirectory = [&log](const QString &path,
                                       std::function<void(bool)> done) {
        log.portalDirs.append(path);
        done(log.portalAnswers);
    };
    hooks.portalOpenFile = [&log](const QString &path,
                                  std::function<void(bool)> done) {
        log.portalFiles.append(path);
        done(log.portalFileAnswers);
    };
    hooks.documentHostPath = [&log](const QString &, const QString &docId,
                                    std::function<void(const QString &)> done) {
        log.hostPathAsked.append(docId);
        done(log.hostPath);
    };
    return hooks;
}

class FakeDocumentPortal
{
public:
    FakeDocumentPortal()
        : m_saved(qgetenv("XDG_RUNTIME_DIR")),
          m_had(qEnvironmentVariableIsSet("XDG_RUNTIME_DIR"))
    {
        m_root = QFileInfo(m_dir.path()).canonicalFilePath();
        qputenv("XDG_RUNTIME_DIR", m_root.toUtf8());
        QDir().mkpath(documentFolder());
    }
    ~FakeDocumentPortal()
    {
        if (m_had)
            qputenv("XDG_RUNTIME_DIR", m_saved);
        else
            qunsetenv("XDG_RUNTIME_DIR");
    }
    bool isValid() const { return m_dir.isValid() && !m_root.isEmpty(); }
    QString documentFolder() const
    {
        return m_root + QStringLiteral("/doc/fd37b80a");
    }
    QString file(const QString &leaf) const
    {
        return documentFolder() + QLatin1Char('/') + leaf;
    }

private:
    QTemporaryDir m_dir;
    QString m_root;
    QByteArray m_saved;
    bool m_had;
};

QString writeFile(const QString &dir, const QString &name,
                  const QByteArray &bytes = QByteArray("old"))
{
    const QString path = QDir(dir).filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(bytes);
    return path;
}

QByteArray readFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray pngBytes()
{
    QImage image(2, 2, QImage::Format_RGB32);
    image.fill(Qt::red);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly))
        return {};
    image.save(&buffer, "PNG");
    return bytes;
}

}

namespace {
constexpr auto kPendingDownloads = "downloads/pending";

QString pendingDownloadJson(const QString &mediaKey, const QString &rawName,
                            const QString &mime)
{
    QJsonObject entry;
    entry.insert(QStringLiteral("mediaKey"), mediaKey);
    entry.insert(QStringLiteral("rawName"), rawName);
    entry.insert(QStringLiteral("mime"), mime);
    entry.insert(QStringLiteral("asked"), false);
    entry.insert(QStringLiteral("fileName"), rawName);
    entry.insert(QStringLiteral("state"), QStringLiteral("saving"));
    return QString::fromUtf8(
        QJsonDocument(QJsonArray{entry}).toJson(QJsonDocument::Compact));
}
}

class DownloadsControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(m_config.isValid());
        qputenv("XDG_CONFIG_HOME", m_config.path().toUtf8());
        // No bus: a real portal hook that slips past the fakes must not
        // reach (or D-Bus activate) the desktop's portals.
        qputenv("DBUS_SESSION_BUS_ADDRESS",
                QByteArrayLiteral("unix:path=/nonexistent/lightning-test-bus"));
    }

    void showInFolderAsksTheFileManagerFirstOnLinux()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir.path(), QStringLiteral("a.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QSignalSpy how(&launcher, &FileLauncher::revealFinished);
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.shown, QList<QUrl>{QUrl::fromLocalFile(path)});
        QVERIFY(log.portalDirs.isEmpty());
        QVERIFY(log.opened.isEmpty());
        QCOMPARE(how.count(), 1);
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("file-manager"));
    }

    void withoutAFileManagerTheLinuxRevealFallsBackInOrder()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir.path(), QStringLiteral("a.pdf"));
        LaunchLog log;
        log.fileManagerAnswers = false;
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QSignalSpy how(&launcher, &FileLauncher::revealFinished);
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.portalDirs, QStringList{QFileInfo(path).absoluteFilePath()});
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("portal"));

        log.portalAnswers = false;
        log.portalDirs.clear();
        how.clear();
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.opened,
                 QList<QUrl>{QUrl::fromLocalFile(QFileInfo(path).absolutePath())});
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("folder"));
    }

    void windowsSelectsTheFileInExplorer()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir.path(), QStringLiteral("a.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::Windows, hooksFor(log));
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.started.size(), 1);
        QCOMPARE(log.started.at(0).first, QStringLiteral("explorer.exe"));
        QCOMPARE(log.started.at(0).second,
                 (QStringList{QStringLiteral("/select,"),
                              QDir::toNativeSeparators(
                                  QFileInfo(path).absoluteFilePath())}));
        QVERIFY(log.shown.isEmpty());
    }

    void macOSRevealsTheFileInFinder()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir.path(), QStringLiteral("a.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::MacOS, hooksFor(log));
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.started.size(), 1);
        QCOMPARE(log.started.at(0).first, QStringLiteral("/usr/bin/open"));
        QCOMPARE(log.started.at(0).second,
                 (QStringList{QStringLiteral("-R"),
                              QFileInfo(path).absoluteFilePath()}));
    }

    void openHandsTheFileToTheDesktopAndAMissingFileToNobody()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir.path(), QStringLiteral("a.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QVERIFY(launcher.openFile(path));
        QCOMPARE(log.opened, QList<QUrl>{QUrl::fromLocalFile(path)});
        log.opened.clear();
        QVERIFY(!launcher.openFile(dir.path() + QStringLiteral("/gone.pdf")));
        QVERIFY(!launcher.showInFolder(dir.path() + QStringLiteral("/gone.pdf")));
        QVERIFY(log.opened.isEmpty());
        QVERIFY(log.shown.isEmpty());
    }

    void showInFolderHandsAPortalFileToThePortalNotByName()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        const QString path = writeFile(portal.documentFolder(),
                                       QStringLiteral("report.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QSignalSpy how(&launcher, &FileLauncher::revealFinished);
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.portalDirs, QStringList{path});
        QVERIFY(log.shown.isEmpty());
        QVERIFY(log.opened.isEmpty());
        QCOMPARE(how.count(), 1);
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("portal"));
    }

    void withoutThePortalAPortalFileIsShownByItsRealPathOrNotAtAll()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        const QString path = writeFile(portal.documentFolder(),
                                       QStringLiteral("report.pdf"));
        LaunchLog log;
        log.portalAnswers = false;
        log.hostPath = QStringLiteral("/home/someone/Downloads/report.pdf");
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QSignalSpy how(&launcher, &FileLauncher::revealFinished);
        QVERIFY(launcher.showInFolder(path));
        QCOMPARE(log.hostPathAsked, QStringList{QStringLiteral("fd37b80a")});
        QCOMPARE(log.shown, QList<QUrl>{QUrl::fromLocalFile(log.hostPath)});
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("file-manager"));

        log.hostPath.clear();
        log.shown.clear();
        how.clear();
        QString reported;
        QVERIFY(launcher.showInFolder(path, [&reported](const QString &h) {
            reported = h;
        }));
        QVERIFY(log.shown.isEmpty());
        QVERIFY(log.opened.isEmpty());
        QCOMPARE(how.at(0).at(0).toString(), QStringLiteral("failed"));
        QCOMPARE(reported, QStringLiteral("failed"));
    }

    void openHandsAPortalFileToTheOpenUriPortal()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        const QString path = writeFile(portal.documentFolder(),
                                       QStringLiteral("report.pdf"));
        LaunchLog log;
        FileLauncher launcher(FileLauncher::Platform::Linux, hooksFor(log));
        QVERIFY(launcher.openFile(path));
        QCOMPARE(log.portalFiles, QStringList{path});
        QVERIFY(log.opened.isEmpty());
        log.portalFiles.clear();
        log.portalFileAnswers = false;
        QVERIFY(launcher.openFile(path));
        QCOMPARE(log.portalFiles, QStringList{path});
        QCOMPARE(log.opened, QList<QUrl>{QUrl::fromLocalFile(path)});
    }

    void aPortalSaveNamesTheFileNotTheDocumentId()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.settings->setAlwaysAskWhereToSave(true);
        f.answer = QUrl::fromLocalFile(portal.file(QStringLiteral("report.pdf")));
        f.downloads->download(QStringLiteral("$report"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "pdf");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QVariantMap item = f.downloads->items().value(0).toMap();
        QCOMPARE(readFile(portal.file(QStringLiteral("report.pdf"))),
                 QByteArray("pdf"));
        QCOMPARE(item.value(QStringLiteral("fileName")).toString(),
                 QStringLiteral("report.pdf"));
        QCOMPARE(item.value(QStringLiteral("folderName")).toString(), QString());
        QCOMPARE(f.log.hostPathAsked, QStringList{QStringLiteral("fd37b80a")});
        QCOMPARE(item.value(QStringLiteral("canOpen")).toBool(), true);

        f.log.portalAnswers = false;
        const int id = item.value(QStringLiteral("id")).toInt();
        QVERIFY(f.downloads->showInFolder(id));
        item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("revealFailed")).toBool(), true);
        QVERIFY(f.log.opened.isEmpty());
        f.log.portalAnswers = true;
        QVERIFY(f.downloads->showInFolder(id));
        item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("revealFailed")).toBool(), false);

        QVERIFY(f.downloads->open(id));
        QCOMPARE(f.log.portalFiles,
                 QStringList{portal.file(QStringLiteral("report.pdf"))});
    }

    void thePortalsRealFolderIsNamedWhenItSaysOne()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.log.hostPath = QStringLiteral("/home/someone/Downloads/report.pdf");
        f.answer = QUrl::fromLocalFile(portal.file(QStringLiteral("report.pdf")));
        f.downloads->saveAs(QStringLiteral("$report"),
                            QStringLiteral("report.pdf"),
                            QStringLiteral("application/pdf"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "pdf");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("folderName")).toString(),
                 QStringLiteral("Downloads"));
    }

    void aRiskyPortalFileIsNeverOpenedEither()
    {
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.answer = QUrl::fromLocalFile(portal.file(QStringLiteral("setup.exe")));
        f.downloads->saveAs(QStringLiteral("$setup"), QStringLiteral("setup.exe"),
                            QStringLiteral("application/x-msdownload"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "MZ");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        const QVariantMap item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("canOpen")).toBool(), false);
        const int id = item.value(QStringLiteral("id")).toInt();
        QVERIFY(!f.downloads->open(id));
        QVERIFY(f.log.portalFiles.isEmpty());
        QVERIFY(f.log.opened.isEmpty());
        QVERIFY(f.downloads->showInFolder(id));
        QCOMPARE(f.log.portalDirs,
                 QStringList{portal.file(QStringLiteral("setup.exe"))});
    }

    void theDefaultReaderTakesTheHostPathFromThePortalsAttribute()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("the document portal is Linux only");
#else
        FakeDocumentPortal portal;
        QVERIFY(portal.isValid());
        const QString path = writeFile(portal.documentFolder(),
                                       QStringLiteral("report.pdf"));
        FileLauncher launcher(FileLauncher::Platform::Linux,
                              FileLauncher::Hooks{});
        QString host = QStringLiteral("unset");
        launcher.resolveHostPath(path, [&host](const QString &h) { host = h; });
        QTRY_COMPARE(host, QString());

        const QByteArray value("/home/someone/Downloads/report.pdf");
        if (::setxattr(QFile::encodeName(path).constData(),
                       "user.document-portal.host-path", value.constData(),
                       static_cast<size_t>(value.size()), 0)
            != 0)
            QSKIP("this filesystem refuses user extended attributes");
        host = QStringLiteral("unset");
        launcher.resolveHostPath(path, [&host](const QString &h) { host = h; });
        QCOMPARE(host, QString::fromUtf8(value));
#endif
    }

    void aSandboxWithoutDownloadsAccessAlwaysAsks_data()
    {
        QTest::addColumn<bool>("flatpak");
        QTest::addColumn<QString>("filesystems");
        QTest::addColumn<bool>("snap");
        QTest::addColumn<bool>("blocked");
        QTest::newRow("not sandboxed") << false << "" << false << false;
        QTest::newRow("flatpak, nothing") << true << "" << false << true;
        QTest::newRow("flatpak, pipewire only")
            << true << "xdg-run/pipewire-0;" << false << true;
        QTest::newRow("flatpak, xdg-download")
            << true << "xdg-run/pipewire-0;xdg-download;" << false << false;
        QTest::newRow("flatpak, xdg-download:ro")
            << true << "xdg-download:ro;" << false << true;
        QTest::newRow("flatpak, home") << true << "home;" << false << false;
        QTest::newRow("flatpak, host:rw") << true << "host:rw;" << false << false;
        QTest::newRow("flatpak, revoked")
            << true << "xdg-download;!xdg-download;" << false << true;
        QTest::newRow("snap") << false << "" << true << true;
    }
    void aSandboxWithoutDownloadsAccessAlwaysAsks()
    {
        QFETCH(bool, flatpak);
        QFETCH(QString, filesystems);
        QFETCH(bool, snap);
        QFETCH(bool, blocked);
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = flatpak;
        sandbox.flatpakFilesystems = filesystems;
        sandbox.snap = snap;
        QCOMPARE(DownloadsController::sandboxBlocksDownloads(sandbox), blocked);
    }

    void hostSandboxReadsAnUnlinkedFlatpakInfo()
    {
#if defined(Q_OS_LINUX)
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString name = dir.filePath(QStringLiteral("flatpak-info"));
        writeFile(dir.path(), QStringLiteral("flatpak-info"),
                  "[Application]\nname=org.example.App\n\n[Context]\n"
                  "filesystems=xdg-run/pipewire-0;\n");
        QFile held(name);
        QVERIFY(held.open(QIODevice::ReadOnly));
        QVERIFY(QFile::remove(name));
        const DownloadsController::Sandbox sandbox =
            DownloadsController::hostSandbox(
                QStringLiteral("/proc/self/fd/%1").arg(held.handle()));
        QVERIFY(sandbox.flatpak);
        QCOMPARE(sandbox.appId, QStringLiteral("org.example.App"));
        QCOMPARE(sandbox.flatpakFilesystems,
                 QStringLiteral("xdg-run/pipewire-0;"));
        QVERIFY(DownloadsController::sandboxBlocksDownloads(sandbox));
#else
        QSKIP("Linux only");
#endif
    }

    void aLeakedFlatpakEnvironmentAloneDoesNotSandboxDownloads()
    {
        const QByteArray saved = qgetenv("FLATPAK_ID");
        const bool wasSet = qEnvironmentVariableIsSet("FLATPAK_ID");
        qputenv("FLATPAK_ID", QByteArrayLiteral("org.example.LightningTest"));
        QTemporaryDir dir;
        const DownloadsController::Sandbox sandbox =
            DownloadsController::hostSandbox(
                dir.filePath(QStringLiteral("no-such-flatpak-info")));
        if (wasSet)
            qputenv("FLATPAK_ID", saved);
        else
            qunsetenv("FLATPAK_ID");
        QVERIFY(!sandbox.flatpak);
        QVERIFY(!DownloadsController::sandboxBlocksDownloads(sandbox));
    }

    void sandboxDetectionReadsAnUnlinkedFlatpakInfo()
    {
#if defined(Q_OS_LINUX)
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString name = dir.filePath(QStringLiteral("flatpak-info"));
        writeFile(dir.path(), QStringLiteral("flatpak-info"),
                  "[Application]\nname=org.example.App\n\n[Context]\n"
                  "shared=network;ipc;\n"
                  "filesystems=xdg-run/pipewire-0;xdg-config/kdeglobals:ro;\n");
        QFile held(name);
        QVERIFY(held.open(QIODevice::ReadOnly));
        QVERIFY(QFile::remove(name));
        const QString unlinked =
            QStringLiteral("/proc/self/fd/%1").arg(held.handle());
        qInfo() << "QFileInfo::exists() on an unlinked file:"
                << QFileInfo::exists(unlinked);

        const sandboxenv::Detection d = sandboxenv::detect(
            sandboxenv::Environment{}, sandboxenv::readFileUngated(unlinked));
        QVERIFY(d.flatpak);
        QCOMPARE(d.appId, QStringLiteral("org.example.App"));
        QCOMPARE(d.flatpakFilesystems,
                 QStringLiteral("xdg-run/pipewire-0;xdg-config/kdeglobals:ro;"));
        QVERIFY(sandboxenv::pathPresent(unlinked));

        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = d.flatpak;
        sandbox.flatpakFilesystems = d.flatpakFilesystems;
        QVERIFY(DownloadsController::sandboxBlocksDownloads(sandbox));
#else
        QSKIP("Linux only");
#endif
    }

    void theContainerVariableAloneMeansFlatpak()
    {
        sandboxenv::Environment env;
        env.container = QStringLiteral("flatpak");
        QVERIFY(sandboxenv::detect(env, {}).flatpak);
        env.container = QStringLiteral("podman");
        QVERIFY(!sandboxenv::detect(env, {}).flatpak);
        sandboxenv::Environment snap;
        snap.snap = QStringLiteral("/snap/lightning/1");
        QVERIFY(!sandboxenv::detect(snap, {}).snap);
        snap.snapName = QStringLiteral("lightning");
        QVERIFY(sandboxenv::detect(snap, {}).snap);
    }

    void aPathReachesTheHostOnlyThroughAGrantThePortalOrTheAppsOwnFolder_data()
    {
        QTest::addColumn<QString>("filesystems");
        QTest::addColumn<QString>("relative");
        QTest::addColumn<bool>("reaches");
        QTest::newRow("no grant, home") << "" << "notes.txt" << false;
        QTest::newRow("no grant, Downloads") << "" << "Downloads/a.pdf" << false;
        QTest::newRow("no grant, own .var/app")
            << "" << ".var/app/org.example.App/a.pdf" << true;
        QTest::newRow("no grant, another app's .var/app")
            << "" << ".var/app/org.other.App/a.pdf" << false;
        QTest::newRow("xdg-download, Downloads")
            << "xdg-download;" << "Downloads/a.pdf" << true;
        QTest::newRow("xdg-download, home") << "xdg-download;" << "a.pdf" << false;
        QTest::newRow("xdg-download:ro") << "xdg-download:ro;" << "Downloads/a.pdf"
                                         << false;
        QTest::newRow("xdg-download revoked")
            << "xdg-download;!xdg-download;" << "Downloads/a.pdf" << false;
        QTest::newRow("xdg-download/sub") << "xdg-download/Lightning;"
                                          << "Downloads/Lightning/a.pdf" << true;
        QTest::newRow("xdg-download/sub, outside")
            << "xdg-download/Lightning;" << "Downloads/a.pdf" << false;
        QTest::newRow("home") << "home;" << "notes.txt" << true;
        QTest::newRow("~/Stuff") << "~/Stuff;" << "Stuff/a.pdf" << true;
        QTest::newRow("~/Stuff, elsewhere") << "~/Stuff;" << "Other/a.pdf" << false;
        QTest::newRow("xdg-config does not count")
            << "xdg-config/kdeglobals;" << ".config/kdeglobals" << false;
    }
    void aPathReachesTheHostOnlyThroughAGrantThePortalOrTheAppsOwnFolder()
    {
        QFETCH(QString, filesystems);
        QFETCH(QString, relative);
        QFETCH(bool, reaches);
        QTemporaryDir home;
        QVERIFY(home.isValid());
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.flatpakFilesystems = filesystems;
        sandbox.appId = QStringLiteral("org.example.App");
        sandbox.home = home.path();
        sandbox.xdgDirs.insert(QStringLiteral("xdg-download"),
                               home.path() + QStringLiteral("/Downloads"));
        const QString path = home.path() + QLatin1Char('/') + relative;
        QCOMPARE(DownloadsController::pathReachesHost(sandbox, path), reaches);
        QVERIFY(DownloadsController::pathReachesHost(
            DownloadsController::Sandbox{}, path));
    }

    void theHostGrantStopsAtFlatpaksReservedTrees_data()
    {
        QTest::addColumn<QString>("path");
        QTest::addColumn<bool>("reaches");
        QTest::newRow("home") << "/home/tester/notes.txt" << true;
        QTest::newRow("Silverblue home") << "/var/home/tester/a.pdf" << true;
        QTest::newRow("removable media") << "/run/media/tester/usb/a.pdf" << true;
        QTest::newRow("mnt") << "/mnt/data/a.pdf" << true;
        QTest::newRow("tmp") << "/tmp/a.pdf" << false;
        QTest::newRow("etc") << "/etc/a.conf" << false;
        QTest::newRow("root") << "/root/a.pdf" << false;
        QTest::newRow("var") << "/var/lib/a.pdf" << false;
        QTest::newRow("run") << "/run/user/1000/a.pdf" << false;
        QTest::newRow("boot") << "/boot/a" << false;
        QTest::newRow("lib64") << "/lib64/a" << false;
        QTest::newRow("usr") << "/usr/share/a" << false;
        QTest::newRow("app") << "/app/bin/a" << false;
    }
    void theHostGrantStopsAtFlatpaksReservedTrees()
    {
        QFETCH(QString, path);
        QFETCH(bool, reaches);
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.flatpakFilesystems = QStringLiteral("host;");
        sandbox.home = QStringLiteral("/home/tester");
        QCOMPARE(DownloadsController::pathReachesHost(sandbox, path), reaches);
    }

    void aSymlinkInsideAGrantIntoThePrivateTreeDoesNotReachTheHost()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir().mkpath(home.path() + QStringLiteral("/Downloads")));
        QVERIFY(QDir().mkpath(home.path() + QStringLiteral("/private")));
        QVERIFY(QFile::link(home.path() + QStringLiteral("/private"),
                            home.path() + QStringLiteral("/Downloads/escape")));
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.flatpakFilesystems = QStringLiteral("xdg-download;");
        sandbox.home = home.path();
        sandbox.xdgDirs.insert(QStringLiteral("xdg-download"),
                               home.path() + QStringLiteral("/Downloads"));
        QVERIFY(DownloadsController::pathReachesHost(
            sandbox, home.path() + QStringLiteral("/Downloads/a.pdf")));
        QVERIFY(!DownloadsController::pathReachesHost(
            sandbox, home.path() + QStringLiteral("/Downloads/escape/a.pdf")));
    }

    void aDocumentPortalPathReachesTheHost()
    {
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.home = QStringLiteral("/home/tester");
        QVERIFY(DownloadsController::pathReachesHost(
            sandbox, QStringLiteral("/run/flatpak/doc/514b5633/lt-test.png")));
        QVERIFY(!DownloadsController::pathReachesHost(
            sandbox, QStringLiteral("/tmp/lt-test.png")));
    }

    void aSaveIntoTheSandboxOnlyHomeIsRefusedNotReportedAsSaved()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.flatpakFilesystems = QStringLiteral("xdg-run/pipewire-0;");
        sandbox.appId = QStringLiteral("org.example.App");
        sandbox.home = home.path();
        Fixture f(home.path() + QStringLiteral("/Downloads"), sandbox);
        QVERIFY(f.downloads->asksWhereToSave());
        f.answer = QUrl::fromLocalFile(home.path() + QStringLiteral("/notes.txt"));

        f.downloads->saveAs(QStringLiteral("$doc"), QStringLiteral("notes.txt"),
                            QStringLiteral("text/plain"));
        QTRY_COMPARE(f.runnerCalls, 1);
        QTRY_COMPARE(f.downloads->items().size(), 1);
        const QVariantMap item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QVERIFY(item.value(QStringLiteral("message")).toString().contains(
            QStringLiteral("sandbox")));
        QCOMPARE(item.value(QStringLiteral("canOpen")).toBool(), false);
        QTest::qWait(20);
        QVERIFY(f.client.fetches.isEmpty());
        QVERIFY(!QFileInfo::exists(home.path() + QStringLiteral("/notes.txt")));
    }

    void aSaveIntoTheAppsOwnFolderIsAllowedInTheSandbox()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QString own = home.path() + QStringLiteral("/.var/app/org.example.App");
        QVERIFY(QDir().mkpath(own));
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.appId = QStringLiteral("org.example.App");
        sandbox.home = home.path();
        Fixture f(home.path() + QStringLiteral("/Downloads"), sandbox);
        f.answer = QUrl::fromLocalFile(own + QStringLiteral("/notes.txt"));
        f.downloads->saveAs(QStringLiteral("$doc"), QStringLiteral("notes.txt"),
                            QStringLiteral("text/plain"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "hello");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(readFile(own + QStringLiteral("/notes.txt")), QByteArray("hello"));
    }

    void aDownloadsFolderOnlyTheSandboxSeesIsNeverWrittenDirectly()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        DownloadsController::Sandbox sandbox;
        sandbox.flatpak = true;
        sandbox.flatpakFilesystems = QStringLiteral("xdg-download;");
        sandbox.home = home.path();
        sandbox.xdgDirs.insert(QStringLiteral("xdg-download"),
                               home.path() + QStringLiteral("/Downloads"));
        Fixture f(home.path() + QStringLiteral("/Elsewhere"), sandbox);
        QVERIFY(!f.downloads->asksWhereToSave());
        f.answer = QUrl();
        f.downloads->download(QStringLiteral("$pic"), QStringLiteral("a.png"),
                              QStringLiteral("image/png"));
        QTRY_COMPARE(f.runnerCalls, 1);
        QTest::qWait(20);
        QVERIFY(f.client.fetches.isEmpty());
        QVERIFY(!QFileInfo::exists(home.path() + QStringLiteral("/Elsewhere")));
    }

    void downloadSavesStraightToTheFolderAndNeverReplacesAFile()
    {
        QTemporaryDir dir;
        writeFile(dir.path(), QStringLiteral("report.pdf"), "first");
        Fixture f(dir.path());

        f.downloads->download(QStringLiteral("$report"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"));
        QCOMPARE(f.runnerCalls, 0);
        QCOMPARE(f.client.fetches.size(), 1);
        QVariantMap item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("state")).toString(),
                 QStringLiteral("saving"));

        f.client.succeed(f.client.fetches.at(0).opId, "second");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("fileName")).toString(),
                 QStringLiteral("report (1).pdf"));
        QCOMPARE(item.value(QStringLiteral("folderName")).toString(),
                 QFileInfo(dir.path()).fileName());
        QCOMPARE(item.value(QStringLiteral("canOpen")).toBool(), true);
        QCOMPARE(readFile(dir.path() + QStringLiteral("/report.pdf")),
                 QByteArray("first"));
        QCOMPARE(readFile(dir.path() + QStringLiteral("/report (1).pdf")),
                 QByteArray("second"));

        const int id = item.value(QStringLiteral("id")).toInt();
        QVERIFY(f.downloads->open(id));
        QCOMPARE(f.log.opened.size(), 1);
        QCOMPARE(QFileInfo(f.log.opened.at(0).toLocalFile()).canonicalFilePath(),
                 QFileInfo(dir.path() + QStringLiteral("/report (1).pdf"))
                     .canonicalFilePath());
        QVERIFY(f.downloads->showInFolder(id));
        QCOMPARE(f.log.shown.size(), 1);
    }

    void aNameWithoutAnExtensionGetsOneFromTheType()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$photo"), QStringLiteral("photo"),
                              QStringLiteral("image/jpeg"));
        f.client.succeed(f.client.fetches.at(0).opId, "jpeg");
        QTRY_VERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/photo.jpg")));
    }

    void anUnnamedDownloadIsNamedFromTheMessageTypeAndItsBytes()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$photo"), QString(), QString(),
                              QStringLiteral("m.image"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, pngBytes());
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QVERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/image.png")));
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("fileName")).toString(),
                 QStringLiteral("image.png"));
    }

    void aDownloadUsesTheNameTheMediaArrivesWith()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$photo"), QString(), QString(),
                              QStringLiteral("m.image"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, pngBytes(),
                         QStringLiteral("image/png"),
                         QStringLiteral("cat.png"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QVERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/cat.png")));
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("fileName")).toString(),
                 QStringLiteral("cat.png"));
    }

    void aFileThatCanRunCodeIsNeverOpened()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$setup"), QStringLiteral("setup.exe"),
                              QStringLiteral("application/x-msdownload"));
        f.client.succeed(f.client.fetches.at(0).opId, "MZ");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        const QVariantMap item = f.downloads->items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("risky")).toBool(), true);
        QCOMPARE(item.value(QStringLiteral("canOpen")).toBool(), false);
        const int id = item.value(QStringLiteral("id")).toInt();
        QVERIFY(!f.downloads->open(id));
        QVERIFY(f.log.opened.isEmpty());
        QVERIFY(f.downloads->showInFolder(id));
        QCOMPARE(f.log.shown.size(), 1);
    }

    void cancellingADownloadRemovesItWithoutAFailure()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        QSignalSpy cancelled(f.bridge.get(), &MediaBridge::saveCancelled);
        f.downloads->download(QStringLiteral("$big"), QStringLiteral("big.zip"),
                              QStringLiteral("application/zip"));
        const int id = f.downloads->items().value(0).toMap()
                           .value(QStringLiteral("id")).toInt();
        f.downloads->cancel(id);
        QCOMPARE(cancelled.count(), 1);
        QVERIFY(f.downloads->items().isEmpty());
        QCOMPARE(f.client.cancels.size(), 1);
        QVERIFY(QDir(dir.path()).entryList(QDir::Files).isEmpty());
    }

    void twoDownloadsStartedBackToBackBothComplete()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$a"), QStringLiteral("a.zip"),
                              QStringLiteral("application/zip"));
        f.downloads->download(QStringLiteral("$b"), QStringLiteral("b.zip"),
                              QStringLiteral("application/zip"));
        QCOMPARE(f.client.fetches.size(), 2);
        QCOMPARE(f.downloads->items().size(), 2);
        for (const QVariant &value : f.downloads->items()) {
            QCOMPARE(value.toMap().value(QStringLiteral("state")).toString(),
                     QStringLiteral("saving"));
        }

        f.client.succeed(f.client.fetches.at(0).opId, QByteArray("aaa"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(f.downloads->items().value(1).toMap()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("saving"));

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("bbb"));
        QTRY_COMPARE(f.downloads->items().value(1).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(readFile(dir.path() + QStringLiteral("/a.zip")),
                 QByteArray("aaa"));
        QCOMPARE(readFile(dir.path() + QStringLiteral("/b.zip")),
                 QByteArray("bbb"));
    }

    void aggregateDownloadProgressFollowsTheBatch()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        QSignalSpy progress(f.downloads.get(),
                            &DownloadsController::downloadProgressChanged);
        QVERIFY(!f.downloads->hasActiveDownloads());
        QCOMPARE(f.downloads->downloadProgress(), 0.0);

        f.downloads->download(QStringLiteral("$a"), QStringLiteral("a.zip"),
                              QStringLiteral("application/zip"));
        f.downloads->download(QStringLiteral("$b"), QStringLiteral("b.zip"),
                              QStringLiteral("application/zip"));
        QVERIFY(f.downloads->hasActiveDownloads());
        QCOMPARE(f.downloads->downloadProgress(), 0.0);
        QVERIFY(progress.count() >= 2);

        f.client.succeed(f.client.fetches.at(0).opId, QByteArray("aaa"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(f.downloads->downloadProgress(), 0.5);
        QVERIFY(f.downloads->hasActiveDownloads());

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("bbb"));
        QTRY_VERIFY(!f.downloads->hasActiveDownloads());
        QCOMPARE(f.downloads->downloadProgress(), 1.0);
    }

    void aggregateDownloadProgressResetsForTheNextBatchAndCountsEveryOutcome()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$a"), QStringLiteral("a.zip"),
                              QStringLiteral("application/zip"));
        f.downloads->download(QStringLiteral("$b"), QStringLiteral("b.zip"),
                              QStringLiteral("application/zip"));
        const int aId = f.downloads->items().value(0).toMap()
                            .value(QStringLiteral("id")).toInt();
        f.downloads->cancel(aId);
        QCOMPARE(f.downloads->downloadProgress(), 0.5);
        QVERIFY(f.downloads->hasActiveDownloads());

        f.client.fail(f.client.fetches.at(1).opId,
                      QStringLiteral("server_error"));
        QTRY_VERIFY(!f.downloads->hasActiveDownloads());
        QCOMPARE(f.downloads->downloadProgress(), 1.0);

        f.downloads->download(QStringLiteral("$c"), QStringLiteral("c.zip"),
                              QStringLiteral("application/zip"));
        QVERIFY(f.downloads->hasActiveDownloads());
        QCOMPARE(f.downloads->downloadProgress(), 0.0);
    }

    void aCachedDownloadKeepsItsProgressWhenAnotherStarts()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        // An audio row's prefetch leaves the bytes here; saving then writes
        // them without a fetch of its own.
        f.bridge->mediaSource(QStringLiteral("$a"), QStringLiteral("full"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, QByteArray("aaa"));
        QTRY_VERIFY(!f.bridge->cachedBytes(
                            QStringLiteral("full:$a")).isEmpty());

        f.downloads->download(QStringLiteral("$a"), QStringLiteral("a.wav"),
                              QStringLiteral("audio/wav"));
        QCOMPARE(f.client.fetches.size(), 1);
        // A cached save must be listed before it starts writing, or the row
        // loses its progress and cannot be cancelled.
        QVERIFY(f.bridge->savingKeys().contains(QStringLiteral("$a")));

        f.downloads->download(QStringLiteral("$b"), QStringLiteral("b.wav"),
                              QStringLiteral("audio/wav"));
        QCOMPARE(f.client.fetches.size(), 2);
        QCOMPARE(f.downloads->items().size(), 2);
        for (const QVariant &value : f.downloads->items()) {
            QCOMPARE(value.toMap().value(QStringLiteral("state")).toString(),
                     QStringLiteral("saving"));
        }
        QVERIFY(f.bridge->savingKeys().contains(QStringLiteral("$a")));
        QVERIFY(f.bridge->savingKeys().contains(QStringLiteral("$b")));

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("bbb"));
        const auto allDone = [&] {
            const QVariantList items = f.downloads->items();
            if (items.size() != 2)
                return false;
            for (const QVariant &value : items) {
                if (value.toMap().value(QStringLiteral("state")).toString()
                    != QLatin1String("done"))
                    return false;
            }
            return true;
        };
        QTRY_VERIFY(allDone());
        QVERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/a.wav")));
        QVERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/b.wav")));
    }

    void cancellingACachedDownloadLeavesAnotherDownloadRunning()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.bridge->mediaSource(QStringLiteral("$a"), QStringLiteral("full"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, QByteArray("aaa"));
        QTRY_VERIFY(!f.bridge->cachedBytes(
                            QStringLiteral("full:$a")).isEmpty());

        f.downloads->download(QStringLiteral("$a"), QStringLiteral("a.wav"),
                              QStringLiteral("audio/wav"));
        QVERIFY(f.bridge->savingKeys().contains(QStringLiteral("$a")));
        f.downloads->download(QStringLiteral("$b"), QStringLiteral("b.wav"),
                              QStringLiteral("audio/wav"));
        QCOMPARE(f.client.fetches.size(), 2);

        const int aId = f.downloads->items().value(0).toMap()
                            .value(QStringLiteral("id")).toInt();
        QSignalSpy cancelled(f.bridge.get(), &MediaBridge::saveCancelled);
        f.downloads->cancel(aId);
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(f.downloads->items().size(), 1);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("mediaKey")).toString(),
                 QStringLiteral("$b"));
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("saving"));
        QVERIFY(!f.bridge->savingKeys().contains(QStringLiteral("$a")));
        QVERIFY(f.bridge->savingKeys().contains(QStringLiteral("$b")));

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("bbb"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QVERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/b.wav")));
    }

    void aFailedDownloadLeavesNoFile()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$report"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.fail(f.client.fetches.at(0).opId,
                      QStringLiteral("server_error"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden
                                            | QDir::NoDotAndDotDot),
                 QStringList());
        QCOMPARE(f.client.fetches.size(), 1);
    }

    void aFailedDownloadIsRetriedAsAFreshFetch()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$report"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"));
        QCOMPARE(f.client.fetches.size(), 1);
        const quint64 firstOp = f.client.fetches.at(0).opId;
        f.client.fail(firstOp, QStringLiteral("server_error"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        const int id = f.downloads->items().value(0).toMap()
                           .value(QStringLiteral("id")).toInt();

        f.downloads->retry(id);
        QTRY_COMPARE(f.client.fetches.size(), 2);
        QVERIFY(f.client.fetches.at(1).opId != firstOp);
        QCOMPARE(f.downloads->items().size(), 1);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("saving"));

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("pdf"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(readFile(dir.path() + QStringLiteral("/report.pdf")),
                 QByteArray("pdf"));
    }

    void clearingRetiresEveryItemOfThePreviousAccount()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        QSignalSpy changed(f.downloads.get(), &DownloadsController::itemsChanged);
        f.downloads->download(QStringLiteral("$done"), QStringLiteral("a.zip"),
                              QStringLiteral("application/zip"));
        f.downloads->download(QStringLiteral("$busy"), QStringLiteral("b.zip"),
                              QStringLiteral("application/zip"));
        QCOMPARE(f.client.fetches.size(), 2);
        f.client.succeed(f.client.fetches.at(0).opId, QByteArray("bytes"));
        QCoreApplication::processEvents();
        QCOMPARE(f.downloads->items().size(), 2);
        changed.clear();
        f.downloads->clear();
        QVERIFY(f.downloads->items().isEmpty());
        QCOMPARE(changed.count(), 1);
        f.downloads->clear();
        QCOMPARE(changed.count(), 1);
        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("late"));
        QCoreApplication::processEvents();
        QVERIFY(f.downloads->items().isEmpty());
    }

    void alwaysAskOpensASaveDialogPrefilledWithTheNameAndType()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.settings->setAlwaysAskWhereToSave(true);
        QVERIFY(f.downloads->asksWhereToSave());
        f.answer = QUrl::fromLocalFile(dir.path() + QStringLiteral("/holiday"));

        f.downloads->download(QStringLiteral("$pic"), QStringLiteral("IMG_0042"),
                              QStringLiteral("image/jpeg"));
        QTRY_COMPARE(f.runnerCalls, 1);
        QCOMPARE(f.lastRequest.mode, FileChooser::Mode::SaveFile);
        QCOMPARE(f.lastRequest.currentName, QStringLiteral("IMG_0042.jpg"));
        QCOMPARE(f.lastRequest.nameFilters.value(0),
                 QStringLiteral("JPG file (*.jpg)"));
        QCOMPARE(f.lastRequest.selectedNameFilter,
                 QStringLiteral("JPG file (*.jpg)"));
        QCOMPARE(f.lastRequest.folder, QUrl::fromLocalFile(dir.path()));

        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "jpeg");
        QTRY_VERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/holiday.jpg")));
        QVERIFY(!QFileInfo::exists(dir.path() + QStringLiteral("/holiday")));
    }

    void saveAsOnLinuxWithoutAPortalAsksTheInAppChooserPrefilled()
    {
        QTemporaryDir dir;
        Fixture f(dir.path(), {}, true);
        QList<QPair<int, QVariantMap>> asked;
        QObject::connect(f.chooser.get(), &FileChooser::inAppRequested,
                         f.chooser.get(),
                         [&](int id, const QVariantMap &request) {
                             asked.append({id, request});
                         });
        f.downloads->saveAs(QStringLiteral("$doc"),
                            QStringLiteral("Quarterly report.pdf"),
                            QStringLiteral("application/pdf"));
        QTRY_COMPARE(asked.size(), 1);
        QCOMPARE(f.runnerCalls, 0);
        const QVariantMap request = asked.at(0).second;
        QCOMPARE(request.value(QStringLiteral("mode")).toString(),
                 QStringLiteral("save"));
        QCOMPARE(request.value(QStringLiteral("currentName")).toString(),
                 QStringLiteral("Quarterly report.pdf"));
        QCOMPARE(request.value(QStringLiteral("selectionLength")).toInt(), 16);
        const QVariantList filters =
            request.value(QStringLiteral("filters")).toList();
        QVERIFY(!filters.isEmpty());
        QCOMPARE(filters.at(0).toMap().value(QStringLiteral("raw")).toString(),
                 QStringLiteral("PDF file (*.pdf)"));
        QCOMPARE(request.value(QStringLiteral("filterIndex")).toInt(), 0);

        const QUrl chosen =
            QUrl::fromLocalFile(dir.path() + QStringLiteral("/Q3.pdf"));
        f.chooser->answerInApp(asked.at(0).first, true, {chosen},
                               QStringLiteral("PDF file (*.pdf)"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "%PDF");
        QTRY_VERIFY(QFileInfo::exists(dir.path() + QStringLiteral("/Q3.pdf")));
    }

    void switchingIntoAnAccountRestoresItsInterruptedDownloadBesideANewOne()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        const QString a = QStringLiteral("@a:one.example");
        const QString b = QStringLiteral("@b:two.example");
        QVERIFY(f.settings->saveSession(QStringLiteral("https://one.example"), a,
                                        QStringLiteral("ADEV"),
                                        QStringLiteral("token-a")));
        QVERIFY(f.settings->saveSession(QStringLiteral("https://two.example"), b,
                                        QStringLiteral("BDEV"),
                                        QStringLiteral("token-b")));
        f.settings->setAccountScopedValueFor(
            a, kPendingDownloads,
            pendingDownloadJson(QStringLiteral("$old"),
                                QStringLiteral("old.txt"),
                                QStringLiteral("text/plain")));
        f.settings->setAccountScopedValueFor(
            b, kPendingDownloads,
            pendingDownloadJson(QStringLiteral("$stale"),
                                QStringLiteral("stale.txt"),
                                QStringLiteral("text/plain")));
        f.settings->setActiveAccountUserId(a);
        f.settings->setActiveAccountUserId(b);
        QCOMPARE(f.settings->activeAccountUserId(), b);

        // AppController clears the old account's caches, then restores the
        // now-active account's interrupted downloads.
        f.downloads->clear();
        f.downloads->restoreForCurrentAccount();
        QCOMPARE(f.downloads->items().size(), 1);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("mediaKey")).toString(),
                 QStringLiteral("$stale"));

        f.downloads->download(QStringLiteral("$new"),
                              QStringLiteral("new.txt"),
                              QStringLiteral("text/plain"));
        QCOMPARE(f.client.fetches.size(), 1);
        f.client.fail(f.client.fetches.at(0).opId, QStringLiteral("network"));
        QTRY_COMPARE(f.downloads->items().size(), 2);
        QCOMPARE(f.downloads->items().value(1).toMap()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));

        DownloadsController resumed(f.bridge.get(), f.chooser.get(),
                                    f.launcher.get(),
                                    DownloadsController::Sandbox{});
        resumed.setSettings(f.settings.get());
        resumed.setDefaultFolderProvider([&dir] { return dir.path(); });
        QCOMPARE(resumed.items().size(), 2);
        QStringList keys;
        for (const QVariant &item : resumed.items())
            keys << item.toMap().value(QStringLiteral("mediaKey")).toString();
        QVERIFY(keys.contains(QStringLiteral("$stale")));
        QVERIFY(keys.contains(QStringLiteral("$new")));
        QVERIFY(!keys.contains(QStringLiteral("$old")));
    }

    void aChooserAnsweredAfterAnAccountSwitchWritesNothing()
    {
        QTemporaryDir dir;
        Fixture f(dir.path(), {}, true);
        QVERIFY(f.settings->saveSession(QStringLiteral("https://one.example"),
                                        QStringLiteral("@a:one.example"),
                                        QStringLiteral("ADEV"),
                                        QStringLiteral("token-a")));
        QVERIFY(f.settings->saveSession(QStringLiteral("https://two.example"),
                                        QStringLiteral("@b:two.example"),
                                        QStringLiteral("BDEV"),
                                        QStringLiteral("token-b")));
        f.settings->setAccountScopedValueFor(QStringLiteral("@b:two.example"),
                                             kPendingDownloads,
                                             QStringLiteral("keep-b"));
        f.settings->setActiveAccountUserId(QStringLiteral("@a:one.example"));
        QCOMPARE(f.settings->activeAccountUserId(),
                 QStringLiteral("@a:one.example"));

        QList<QPair<int, QVariantMap>> asked;
        QObject::connect(f.chooser.get(), &FileChooser::inAppRequested,
                         f.chooser.get(),
                         [&](int id, const QVariantMap &request) {
                             asked.append({id, request});
                         });
        f.downloads->saveAs(QStringLiteral("$doc"),
                            QStringLiteral("notes.txt"),
                            QStringLiteral("text/plain"));
        QTRY_COMPARE(asked.size(), 1);

        f.settings->setActiveAccountUserId(QStringLiteral("@b:two.example"));
        QCOMPARE(f.settings->activeAccountUserId(),
                 QStringLiteral("@b:two.example"));
        f.downloads->clear();

        const QUrl chosen =
            QUrl::fromLocalFile(dir.path() + QStringLiteral("/Q3.txt"));
        f.chooser->answerInApp(asked.at(0).first, true, {chosen}, QString());
        QTest::qWait(50);
        QVERIFY(f.client.fetches.isEmpty());
        QVERIFY(f.downloads->items().isEmpty());
        QCOMPARE(f.settings
                     ->accountScopedValueFor(QStringLiteral("@b:two.example"),
                                             kPendingDownloads, QString())
                     .toString(),
                 QStringLiteral("keep-b"));
        QVERIFY(!QFileInfo::exists(chosen.toLocalFile()));
    }

    void saveAsAlwaysAsksEvenWhenDownloadWouldNot()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        QVERIFY(!f.downloads->asksWhereToSave());
        f.answer = QUrl();
        f.downloads->saveAs(QStringLiteral("$doc"), QStringLiteral("notes.txt"),
                            QStringLiteral("text/plain"));
        QTRY_COMPARE(f.runnerCalls, 1);
        QCOMPARE(f.lastRequest.currentName, QStringLiteral("notes.txt"));
        QTest::qWait(20);
        QVERIFY(f.client.fetches.isEmpty());
        QVERIFY(f.downloads->items().isEmpty());
    }

    void retryAfterNetworkFailureRefetchesFromStart()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$report"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"));
        QCOMPARE(f.client.fetches.size(), 1);
        const quint64 firstOp = f.client.fetches.at(0).opId;
        f.client.fail(firstOp, QStringLiteral("network"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QVERIFY(QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden
                                           | QDir::NoDotAndDotDot).isEmpty());

        const int id = f.downloads->items().value(0).toMap()
                           .value(QStringLiteral("id")).toInt();
        f.downloads->retry(id);
        QTRY_COMPARE(f.client.fetches.size(), 2);
        QVERIFY(f.client.fetches.at(1).opId != firstOp);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("saving"));
        QVERIFY(QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden
                                           | QDir::NoDotAndDotDot).isEmpty());

        f.client.succeed(f.client.fetches.at(1).opId, QByteArray("pdf"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(readFile(dir.path() + QStringLiteral("/report.pdf")),
                 QByteArray("pdf"));
    }

    void anInterruptedDownloadIsRestoredWithItsHonestLimit()
    {
        QTemporaryDir dir;
        Fixture f(dir.path());
        f.settings->setAccountScopedValueFor(
            QString(), kPendingDownloads,
            pendingDownloadJson(QStringLiteral("$photo"),
                                QStringLiteral("photo.jpg"),
                                QStringLiteral("image/jpeg")));

        DownloadsController resumed(f.bridge.get(), f.chooser.get(),
                                    f.launcher.get(),
                                    DownloadsController::Sandbox{});
        resumed.setSettings(f.settings.get());
        resumed.setDefaultFolderProvider([&dir] { return dir.path(); });

        QCOMPARE(resumed.items().size(), 1);
        const QVariantMap item = resumed.items().value(0).toMap();
        QCOMPARE(item.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QVERIFY(item.value(QStringLiteral("message")).toString().contains(
            QStringLiteral("from the beginning")));

        const int id = item.value(QStringLiteral("id")).toInt();
        resumed.retry(id);
        QTRY_COMPARE(f.client.fetches.size(), 1);
        f.client.succeed(f.client.fetches.at(0).opId, "jpeg");
        QTRY_COMPARE(resumed.items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(resumed.items().size(), 1);
        QVERIFY(f.settings
                    ->accountScopedValueFor(QString(), kPendingDownloads,
                                            QString())
                    .toString()
                    .isEmpty());
    }

    void mixedSameKeySavesSettleTheirOwnRows_data()
    {
        QTest::addColumn<bool>("ackFirst");
        QTest::newRow("ack-first") << true;
        QTest::newRow("completion-first") << false;
    }

    void mixedSameKeySavesSettleTheirOwnRows()
    {
        QFETCH(bool, ackFirst);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Fixture f(dir.path());
        f.client.acknowledgeCancels = false;
        const QString key = QStringLiteral("$same");
        const QString mime = QStringLiteral("application/octet-stream");
        QSignalSpy terminals(f.bridge.get(), &MediaBridge::saveRequestFinished);
        QSignalSpy cancelled(f.bridge.get(), &MediaBridge::saveCancelled);
        f.downloads->download(key, QStringLiteral("a.bin"), mime);
        f.downloads->download(key, QStringLiteral("b.bin"), mime);
        QCOMPARE(f.client.fetches.size(), 2);
        QCOMPARE(f.downloads->items().size(), 2);
        const int idB = f.downloads->items().at(1).toMap()
                            .value(QStringLiteral("id")).toInt();
        const quint64 opA = f.client.fetches.at(0).opId;
        const quint64 opB = f.client.fetches.at(1).opId;
        f.bridge->cancelSave(key);
        f.bridge->cancelSave(key);
        QCOMPARE(f.client.cancels.size(), 2);
        QCOMPARE(terminals.count(), 0);
        if (ackFirst) {
            f.client.finishCancel(opA);
            QCOMPARE(f.downloads->items().size(), 1);
            QCOMPARE(f.downloads->items().first().toMap()
                         .value(QStringLiteral("id")).toInt(), idB);
            QCOMPARE(f.downloads->items().first().toMap()
                         .value(QStringLiteral("state")).toString(), QStringLiteral("saving"));
        }
        f.client.succeed(opB, "payload");
        QTRY_COMPARE(terminals.count(), ackFirst ? 2 : 1);
        if (!ackFirst) {
            QCOMPARE(f.downloads->items().size(), 2);
            QCOMPARE(f.downloads->items().at(0).toMap()
                         .value(QStringLiteral("state")).toString(), QStringLiteral("saving"));
            QCOMPARE(f.downloads->items().at(1).toMap()
                         .value(QStringLiteral("state")).toString(), QStringLiteral("done"));
            f.client.finishCancel(opA);
        }
        QCOMPARE(terminals.count(), 2);
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(f.downloads->items().size(), 1);
        QCOMPARE(f.downloads->items().first().toMap()
                     .value(QStringLiteral("id")).toInt(), idB);
        QCOMPARE(f.downloads->items().first().toMap()
                     .value(QStringLiteral("state")).toString(), QStringLiteral("done"));
        QCOMPARE(f.downloads->pathForTest(idB), dir.filePath(QStringLiteral("b.bin")));
        QCOMPARE(readFile(dir.filePath(QStringLiteral("b.bin"))), QByteArray("payload"));
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("a.bin"))));
        QVERIFY(f.bridge->savingKeys().isEmpty());
        f.client.succeed(opA, "late");
        f.client.finishCancel(opB);
        QCOMPARE(terminals.count(), 2);
    }

    void cancellingARowDoesNotCancelAnotherSaveOfTheSameKey()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Fixture f(dir.path());
        f.client.acknowledgeCancels = false;
        const QString key = QStringLiteral("$same");
        const QString mime = QStringLiteral("application/octet-stream");
        f.downloads->download(key, QStringLiteral("a.bin"), mime);
        f.downloads->download(key, QStringLiteral("b.bin"), mime);
        QCOMPARE(f.client.fetches.size(), 2);
        const int idA = f.downloads->items().at(0).toMap().value(QStringLiteral("id")).toInt();
        const int idB = f.downloads->items().at(1).toMap().value(QStringLiteral("id")).toInt();
        const quint64 opA = f.client.fetches.at(0).opId;
        const quint64 opB = f.client.fetches.at(1).opId;
        f.downloads->cancel(idA);
        QCOMPARE(f.client.cancels, QList<quint64>{opA});
        f.downloads->download(key, QStringLiteral("c.bin"), mime);
        QCOMPARE(f.client.fetches.size(), 3);
        const int idC = f.downloads->items().at(2).toMap().value(QStringLiteral("id")).toInt();
        f.client.succeed(f.client.fetches.at(2).opId, "third");
        f.client.succeed(opB, "second");
        QTRY_COMPARE(f.downloads->pathForTest(idB), dir.filePath(QStringLiteral("b.bin")));
        QTRY_COMPARE(f.downloads->pathForTest(idC), dir.filePath(QStringLiteral("c.bin")));
        f.client.finishCancel(opA);
        QCOMPARE(f.downloads->items().size(), 2);
        QCOMPARE(readFile(f.downloads->pathForTest(idB)), QByteArray("second"));
        QCOMPARE(readFile(f.downloads->pathForTest(idC)), QByteArray("third"));
        QVERIFY(f.bridge->savingKeys().isEmpty());
    }

    void aFailedRetryPersistsUntilTheDestinationReturns()
    {
        QTemporaryDir dir;
        const QString folder = dir.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir().mkpath(folder));
        Fixture f(folder);
        f.settings->setAccountScopedValueFor(
            QString(), kPendingDownloads,
            pendingDownloadJson(QStringLiteral("$doc"),
                                QStringLiteral("notes.txt"),
                                QStringLiteral("text/plain")));

        DownloadsController resumed(f.bridge.get(), f.chooser.get(),
                                    f.launcher.get(),
                                    DownloadsController::Sandbox{});
        resumed.setSettings(f.settings.get());
        resumed.setDefaultFolderProvider([folder] { return folder; });
        const int id = resumed.items().value(0).toMap()
                           .value(QStringLiteral("id"))
                           .toInt();
        resumed.retry(id);
        QTRY_COMPARE(f.client.fetches.size(), 1);
        QVERIFY(QDir().rmdir(folder));
        f.client.succeed(f.client.fetches.first().opId, "text");
        QTRY_COMPARE(resumed.items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(resumed.items().value(0).toMap()
                     .value(QStringLiteral("message")).toString(),
                 QStringLiteral("The destination folder is not available."));
        QCOMPARE(resumed.items().size(), 1);
        QVERIFY(f.settings
                    ->accountScopedValueFor(QString(), kPendingDownloads,
                                            QString())
                    .toString()
                    .contains(QStringLiteral("failed")));

        QVERIFY(QDir().mkpath(folder));
        resumed.retry(resumed.items().value(0).toMap()
                          .value(QStringLiteral("id"))
                          .toInt());
        QTRY_COMPARE(f.client.fetches.size(), 2);
        f.client.succeed(f.client.fetches.at(1).opId, "text");
        QTRY_COMPARE(resumed.items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(resumed.items().size(), 1);
    }

    void downloadRecordsPaneIdAndPreservesItAcrossRetry()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Fixture f(dir.path());
        f.downloads->download(QStringLiteral("$doc"),
                              QStringLiteral("report.pdf"),
                              QStringLiteral("application/pdf"),
                              QString(), QStringLiteral("p2"));
        QTRY_COMPARE(f.client.fetches.size(), 1);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("paneId")).toString(),
                 QStringLiteral("p2"));

        f.client.fail(f.client.fetches.at(0).opId, QStringLiteral("network"));
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        const int failedId = f.downloads->items().value(0).toMap()
                                 .value(QStringLiteral("id")).toInt();
        f.downloads->retry(failedId);
        QTRY_COMPARE(f.client.fetches.size(), 2);
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("paneId")).toString(),
                 QStringLiteral("p2"));
        f.client.succeed(f.client.fetches.at(1).opId, "pdf");
        QTRY_COMPARE(f.downloads->items().value(0).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(f.downloads->items().value(0).toMap()
                     .value(QStringLiteral("paneId")).toString(),
                 QStringLiteral("p2"));

        f.answer = QUrl::fromLocalFile(dir.filePath(QStringLiteral("saved.pdf")));
        f.downloads->saveAs(QStringLiteral("$doc2"),
                            QStringLiteral("saved.pdf"),
                            QStringLiteral("application/pdf"),
                            QString(), nullptr, QStringLiteral("p3"));
        QTRY_COMPARE(f.client.fetches.size(), 3);
        f.client.succeed(f.client.fetches.at(2).opId, "pdf");
        QTRY_COMPARE(f.downloads->items().value(1).toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(f.downloads->items().value(1).toMap()
                     .value(QStringLiteral("paneId")).toString(),
                 QStringLiteral("p3"));
    }


private:
    struct Fixture
    {
        explicit Fixture(const QString &folder,
                         const DownloadsController::Sandbox &sandbox = {},
                         bool linuxWithoutPortal = false)
        {
            bridge = std::make_unique<MediaBridge>();
            bridge->setClient(&client);
            settings = std::make_unique<SettingsManager>();
            settings->setAlwaysAskWhereToSave(false);
            settings->setDownloadFolder(QString());
            // Tests own the account explicitly; a saved account from another
            // case must not decide which pending key this one restores.
            settings->setActiveAccountUserId(QString());
            FileChooser::Environment env;
            env.linuxDesktop = linuxWithoutPortal;
            chooser = std::make_unique<FileChooser>(env);
            chooser->setQtRunner([this](const FileChooser::Request &request,
                                        bool, FileChooser::Completion done) {
                ++runnerCalls;
                lastRequest = request;
                if (answer.isEmpty())
                    done(false, {}, {});
                else
                    done(true, {answer}, request.selectedNameFilter);
            });
            launcher = std::make_unique<FileLauncher>(
                FileLauncher::Platform::Linux, hooksFor(log));
            downloads = std::make_unique<DownloadsController>(
                bridge.get(), chooser.get(), launcher.get(), sandbox);
            settings->setAccountScopedValueFor(QString(), kPendingDownloads,
                                               QString());
            downloads->setSettings(settings.get());
            downloads->setDefaultFolderProvider([folder] { return folder; });
        }
        ~Fixture()
        {
            downloads.reset();
            bridge.reset();
        }

        FakeClient client;
        LaunchLog log;
        std::unique_ptr<MediaBridge> bridge;
        std::unique_ptr<SettingsManager> settings;
        std::unique_ptr<FileChooser> chooser;
        std::unique_ptr<FileLauncher> launcher;
        std::unique_ptr<DownloadsController> downloads;
        int runnerCalls = 0;
        FileChooser::Request lastRequest;
        QUrl answer;
    };

    QTemporaryDir m_config;
};

QTEST_GUILESS_MAIN(DownloadsControllerTest)
#include "DownloadsControllerTest.moc"
