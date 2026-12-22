#include <QDebug>
#include <QDir>
#include <QHash>
#include <QFile>
#include <QFileInfo>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <memory>

#if __has_include("backup/RecoveryBundleExportController.h")
#include "app/LogExport.h"
#include "app/RoomKeyExportController.h"
#include "backup/BackupManifest.h"
#include "backup/RecoveryBundleExportController.h"
#include "matrix/MockMatrixClient.h"
#define HAVE_RECOVERY_BUNDLE_EXPORT 1

class FakeExportClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    bool supportsRoomKeyExport() const override { return true; }

    quint64 exportRoomKeys(const QString &path, const QString &passphrase) override
    {
        Q_UNUSED(passphrase)
        ++allCalls;
        return scheduleWrite(path);
    }
    quint64 exportSelectedRoomKeys(const QString &path, const QString &passphrase,
                                   const QStringList &rooms) override
    {
        Q_UNUSED(passphrase)
        ++selectedCalls;
        selectedRooms = rooms;
        return scheduleWrite(path);
    }
    quint64 exportRoomKeysStrict(const QString &path,
                                 const QString &stagingDir,
                                 const QString &passphrase) override
    {
        Q_UNUSED(passphrase)
        ++strictAllCalls;
        sawStagingDir = QFileInfo(stagingDir).isDir();
        return scheduleWrite(path);
    }
    quint64 exportSelectedRoomKeysStrict(const QString &path,
                                         const QString &stagingDir,
                                         const QString &passphrase,
                                         const QStringList &rooms) override
    {
        Q_UNUSED(passphrase)
        ++strictSelectedCalls;
        strictSelectedRooms = rooms;
        sawStagingDir = QFileInfo(stagingDir).isDir();
        return scheduleWrite(path);
    }

    void finishHeld(bool ok, const QString &category = QString())
    {
        const quint64 op = heldOp;
        heldOp = 0;
        if (op)
            Q_EMIT roomKeyExportFinished(op, ok, ok ? 3 : 0, category);
    }

    int selectedCalls = 0;
    int allCalls = 0;
    int strictSelectedCalls = 0;
    int strictAllCalls = 0;
    QStringList selectedRooms;
    QStringList strictSelectedRooms;
    bool hold = false;
    bool writeOnStart = false;
    bool sawStagingDir = false;
    QString failCategory;
    quint64 heldOp = 0;
    QString lastPath;
    quint64 counter = 700;

private:
    void writeKeys(const QString &path) const
    {
        QFile file(path);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(QByteArrayLiteral("encrypted-room-key-export"));
            file.close();
        }
    }

    quint64 scheduleWrite(const QString &path)
    {
        const quint64 op = ++counter;
        lastPath = path;
        if (writeOnStart)
            writeKeys(path);
        if (hold) {
            heldOp = op;
            return op;
        }
        QTimer::singleShot(0, this, [this, path, op] {
            if (!failCategory.isEmpty()) {
                Q_EMIT roomKeyExportFinished(op, false, 0, failCategory);
                return;
            }
            if (!writeOnStart)
                writeKeys(path);
            Q_EMIT roomKeyExportFinished(op, true, 3, QString());
        });
        return op;
    }
};

// Process-wide state that outlives a backend object, like the Rust terminal
// registry and per-handle permits.
struct FakeExportWorld
{
    quint64 next = 1000;
    QHash<qint64, quint64> activeByHandle;
    QHash<quint64, QString> terminals;
    int destroyedBackends = 0;

    void finish(quint64 opId)
    {
        terminals.insert(opId, QStringLiteral("result"));
        for (auto it = activeByHandle.begin(); it != activeByHandle.end();) {
            if (it.value() == opId)
                it = activeByHandle.erase(it);
            else
                ++it;
        }
    }
};

class FakeExportBackend : public RecoveryBundleExportBackend
{
public:
    FakeExportBackend(std::shared_ptr<FakeExportWorld> world, qint64 handle)
        : m_world(std::move(world)), m_handle(handle)
    {
    }
    ~FakeExportBackend() override { ++m_world->destroyedBackends; }

    bool available() const override { return true; }

    quint64 startAll(const QString &filePath, const QString &stagingDir,
                     const QString &passphrase) override
    {
        Q_UNUSED(passphrase)
        return start(filePath, stagingDir, {});
    }
    quint64 startSelected(const QString &filePath, const QString &stagingDir,
                          const QString &passphrase,
                          const QStringList &roomIds) override
    {
        Q_UNUSED(passphrase)
        return start(filePath, stagingDir, roomIds);
    }
    QString takeTerminal(quint64 opId) override
    {
        return m_world->terminals.take(opId);
    }

    quint64 activeOp() const { return m_world->activeByHandle.value(m_handle); }
    void finishHeld(quint64 opId) { m_world->finish(opId); }

    bool hold = false;
    bool writeOnStart = true;
    bool lastPermitRefused = false;

private:
    quint64 start(const QString &path, const QString &stagingDir,
                  const QStringList &rooms)
    {
        const quint64 op = ++m_world->next;
        if (m_world->activeByHandle.contains(m_handle)) {
            lastPermitRefused = true;
            QTimer::singleShot(0, this, [this, op] {
                Q_EMIT finished(op, false, 0, QStringLiteral("already_running"));
            });
            return op;
        }
        m_world->activeByHandle.insert(m_handle, op);
        if (writeOnStart) {
            QFile file(path);
            if (file.open(QIODevice::WriteOnly)) {
                file.write(QByteArrayLiteral("encrypted-room-key-export"));
                file.close();
            }
        }
        if (!hold) {
            QTimer::singleShot(0, this, [this, op] {
                m_world->finish(op);
                Q_EMIT finished(op, true, 3, QString());
            });
        }
        Q_UNUSED(rooms)
        Q_UNUSED(stagingDir)
        return op;
    }

    std::shared_ptr<FakeExportWorld> m_world;
    qint64 m_handle = 0;
};
#endif

namespace {

QObject *findNamed(QQuickItem *item, const QString &name)
{
    if (!item)
        return nullptr;
    if (item->objectName() == name)
        return item;
    for (QQuickItem *child : item->childItems()) {
        if (QObject *hit = findNamed(child, name))
            return hit;
    }
    return nullptr;
}

QObject *findIn(QObject *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    if (auto *item = qobject_cast<QQuickItem *>(root)) {
        if (QObject *hit = findNamed(item, name))
            return hit;
    }
    const QVariant content = root->property("contentItem");
    if (content.canConvert<QObject *>()) {
        if (QObject *hit = findIn(content.value<QObject *>(), name))
            return hit;
    }
    return root->findChild<QObject *>(name);
}

QStringList stagingEntries(const QString &root)
{
    return QDir(root).entryList(QDir::Dirs | QDir::Hidden
                                | QDir::NoDotAndDotDot);
}

QString accessibleName(QObject *object)
{
    if (!object)
        return {};
    return QQmlProperty(object, QStringLiteral("Accessible.name"),
                        qmlContext(object)).read().toString();
}

QObject *createFake(QQmlEngine *engine, const QByteArray &source)
{
    QQmlComponent component(engine);
    component.setData(source, QUrl(QStringLiteral("file:///fake.qml")));
    if (component.isError()) {
        qWarning() << component.errors();
        return nullptr;
    }
    QObject *object = component.create();
    if (object)
        object->setParent(engine);
    return object;
}

const char *kExportFake = R"(
import QtQml
QtObject {
    property bool available: true
    property bool busy: false
    property int collected: 0
    property string state: "idle"
    property string message: ""
    property bool resultOk: false
    property string resultMessage: ""
    property int minimumLength: 8
    property int requiredStrength: 3
    property int starts: 0
    property int lastRoomCount: 0
    property string lastScope: ""
    property string lastPassphrase: ""
    property bool replacedExisting: false
    function strength(text) {
        return text.length >= 16 ? 4 : text.length >= 12 ? 3 : 1
    }
    function localProblem(pass, confirmation) {
        if (pass.length === 0) return "empty"
        if (pass !== confirmation) return "mismatch"
        if (pass.length < 12) return "too_short"
        return ""
    }
    function targetExists(url) { return false }
    function suggestedFileName() { return "lightning-recovery.zip" }
    function start(target, pass, confirmation, scope, roomIds, settings, overwrite) {
        ++starts
        lastScope = scope
        lastRoomCount = roomIds.length
        lastPassphrase = pass
        replacedExisting = overwrite
        return true
    }
    function cancel() {}
    function clear() { state = "idle"; message = ""; resultMessage = ""; resultOk = false }
}
)";

const char *kRestoreFake = R"(
import QtQml
QtObject {
    property bool previewReady: false
    property bool busy: false
    property string state: "idle"
    property string message: ""
    property string keyState: "none"
    property string keyMessage: ""
    property string settingsState: "none"
    property string settingsMessage: ""
    property string bundleCreatedAt: "2026-11-30T10:00:00.000Z"
    property string bundleAppVersion: "0.11.0"
    property string bundleScope: "selected_rooms"
    property int bundleSelectedRoomCount: 2
    property bool bundleHasSettings: true
    property var settingChanges: [ { name: "textScale" } ]
    property int keyImported: 0
    property int keyTotal: 0
    property int confirms: 0
    property bool lastKeys: true
    property bool lastSettings: true
    property string lastPassphrase: ""
    function preview(url) { previewReady = true; return true }
    function confirm(pass, keys, settings) {
        ++confirms
        lastPassphrase = pass
        lastKeys = keys
        lastSettings = settings
        return true
    }
    function cancel() {}
    function clear() { previewReady = false; state = "idle"; message = "" }
}
)";

const char *kLegacyImportAppFake = R"(
import QtQml
QtObject {
    property bool loggedIn: true
    property string roomKeyImportState: ""
    property int roomKeyImportImportedCount: 0
    property int roomKeyImportTotalCount: 0
    property int roomKeyImportAffectedRoomCount: 0
    property string roomKeyImportLastMessage: ""
    property url lastImportUrl: ""
    property string lastImportPassphrase: ""
    property QtObject accounts: QtObject {
        property string activeUserId: "account-a"
    }
    property QtObject files: QtObject {
        property int nextRequestId: 0
        signal finished(int id, bool ok, var urls, string filter)
        function open(options) { return ++nextRequestId }
    }
    function finishChoosing(id, url) { files.finished(id, true, [url], "") }
    function switchAccount() { accounts.activeUserId = "account-b" }
    function defaultFileDialogFolder() { return "" }
    function importRoomKeys(url, passphrase) {
        lastImportUrl = url
        lastImportPassphrase = passphrase
    }
}
)";

const char *kDialogWindow = R"(
import QtQuick
import QtQuick.Window
import MatrixClient
Window {
    width: 520
    height: 720
    visible: true
    RecoveryBundleDialog { id: recoveryDialog }
}
)";

bool effectiveVisible(QObject *object)
{
    if (auto *item = qobject_cast<QQuickItem *>(object))
        return item->isVisible();
    return object && object->property("visible").toBool();
}

class LoadedDialog
{
public:
    explicit LoadedDialog(QQmlApplicationEngine *engine)
    {
        QSignalSpy created(engine, &QQmlApplicationEngine::objectCreated);
        engine->loadData(QByteArray(kDialogWindow),
                         QUrl(QStringLiteral("file:///dialog-window.qml")));
        if (created.isEmpty())
            created.wait(8000);
        m_window = engine->rootObjects().value(0);
        m_root = findIn(m_window, QStringLiteral("recoveryBundleDialog"));
    }
    QObject *root() const { return m_root; }
    QObject *window() const { return m_window; }
    QObject *find(const QString &name) const { return findIn(m_root, name); }
    bool open()
    {
        if (!m_root)
            return false;
        return QMetaObject::invokeMethod(m_root, "open")
            && QTest::qWaitFor([this] {
                   return m_root->property("visible").toBool();
               }, 8000);
    }

private:
    QObject *m_window = nullptr;
    QObject *m_root = nullptr;
};

}

class RecoveryBundleQmlTest : public QObject
{
    Q_OBJECT

private:
    QVariantList sampleRooms() const
    {
        return {
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!a:example.org") },
                         { QStringLiteral("name"), QStringLiteral("Alpha") } },
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!b:example.org") },
                         { QStringLiteral("name"), QStringLiteral("Beta") } },
        };
    }

private Q_SLOTS:
    void initTestCase()
    {
        QCoreApplication::setApplicationVersion(QStringLiteral("0.11.0-test"));
    }

    void settingsSectionOffersRecoveryBundleWithHonestScope()
    {
        QQmlApplicationEngine engine;
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("SettingsRecoveryBundleCard"));
        if (created.isEmpty())
            QVERIFY(created.wait(8000));
        QObject *root = engine.rootObjects().value(0);
        QVERIFY(root);

        QVERIFY2(findIn(root, QStringLiteral("recoveryBundleCard")),
                 "The recovery-bundle card did not load");
        QObject *hint = findIn(root, QStringLiteral("recoveryBundleHint"));
        QVERIFY(hint);
        const QString shortCopy = hint->property("text").toString();
        QVERIFY2(shortCopy.contains(QStringLiteral("room keys are encrypted"))
                     && shortCopy.contains(QStringLiteral("settings are readable"))
                     && shortCopy.contains(QStringLiteral("No messages or media")),
                 qPrintable(shortCopy));
        QObject *info = findIn(root, QStringLiteral("recoveryBundleInfo"));
        QVERIFY(info);
        const QString copy = info->property("text").toString();
        QVERIFY2(copy.contains(QStringLiteral("not a full offline archive")),
                 qPrintable(copy));
        QVERIFY2(copy.contains(QStringLiteral("message history")), qPrintable(copy));
        QVERIFY2(copy.contains(QStringLiteral("media")), qPrintable(copy));
        QVERIFY2(copy.contains(QStringLiteral("homeserver")), qPrintable(copy));
        QVERIFY2(copy.contains(QStringLiteral("Only the room keys are encrypted")),
                 qPrintable(copy));
        QVERIFY2(copy.contains(QStringLiteral("readable without the passphrase")),
                 qPrintable(copy));

        QObject *backup = findIn(root, QStringLiteral("recoveryBundleBackupButton"));
        QObject *restore = findIn(root, QStringLiteral("recoveryBundleRestoreButton"));
        QVERIFY(backup);
        QVERIFY(restore);
        QVERIFY(backup->property("text").toString().contains(
            QStringLiteral("Back up this account")));
        QVERIFY(restore->property("text").toString().contains(
            QStringLiteral("Restore recovery bundle")));
    }

    void emptySelectedScopeCannotStartAnExport()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY2(dialog.root(), "RecoveryBundleDialog did not load");
        QObject *bundle = createFake(&engine, QByteArray(kExportFake));
        QVERIFY(bundle);
        QVERIFY(dialog.root()->setProperty("bundle", QVariant::fromValue(bundle)));

        QObject *all = dialog.find(QStringLiteral("recoveryBundleAllRoomsButton"));
        QObject *selected =
            dialog.find(QStringLiteral("recoveryBundleSelectedRoomsButton"));
        QVERIFY(all);
        QVERIFY(selected);
        QVERIFY(dialog.root()->setProperty("allRooms", false));

        QVERIFY(dialog.root()->property("selectedEmpty").toBool());
        QObject *error = dialog.find(QStringLiteral("recoveryBundleEmptyScopeError"));
        QVERIFY(error);
        QVERIFY(error->property("text").toString().contains(
            QStringLiteral("does not export everything")));
        QVERIFY(!accessibleName(error).isEmpty());

        QObject *create = dialog.find(QStringLiteral("recoveryBundleCreateButton"));
        QVERIFY(create);
        QVERIFY(!create->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));
        QCOMPARE(bundle->property("starts").toInt(), 0);
    }

    void exportNeedsPreviewAndClearsThePassphrase()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QObject *bundle = createFake(&engine, QByteArray(kExportFake));
        QVERIFY(bundle);
        dialog.root()->setProperty("bundle", QVariant::fromValue(bundle));
        dialog.root()->setProperty("rooms", sampleRooms());
        dialog.root()->setProperty(
            "target", QUrl::fromLocalFile(dir.filePath(QStringLiteral("out.zip"))));

        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QObject *create = dialog.find(QStringLiteral("recoveryBundleCreateButton"));
        QVERIFY(pass);
        QVERIFY(confirm);
        QVERIFY(create);
        const QString secret = QStringLiteral("correct horse battery staple");
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);

        QVERIFY2(!create->property("enabled").toBool(),
                 "the bundle can be created without previewing it");
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));
        QVERIFY(create->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));

        QCOMPARE(bundle->property("starts").toInt(), 1);
        QCOMPARE(bundle->property("lastScope").toString(), QStringLiteral("all"));
        QCOMPARE(bundle->property("lastPassphrase").toString(), secret);
        QVERIFY(pass->property("text").toString().isEmpty());
        QVERIFY(confirm->property("text").toString().isEmpty());
    }

    void restoreRequiresPreviewAndReportsKeysAndSettingsSeparately()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(restore);
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));
        dialog.root()->setProperty("mode", QStringLiteral("restore"));

        QObject *previewPanel = dialog.find(QStringLiteral("recoveryBundleRestorePreview"));
        QVERIFY(previewPanel);
        QVERIFY(dialog.root()->setProperty(
            "restorePath",
            QUrl::fromLocalFile(QStringLiteral("/tmp/bundle.zip"))));
        QTRY_VERIFY(dialog.root()->property("restorePreviewReady").toBool());
        QVERIFY(restore->property("previewReady").toBool());

        QObject *meta = dialog.find(QStringLiteral("recoveryBundleRestoreMeta"));
        QVERIFY(meta);
        QVERIFY(meta->property("text").toString().contains(QStringLiteral("selected room")));

        restore->setProperty("keyState", QStringLiteral("success"));
        restore->setProperty("keyMessage",
                             QStringLiteral("Imported 12 room keys."));
        restore->setProperty("settingsState", QStringLiteral("failed"));
        restore->setProperty("settingsMessage",
                             QStringLiteral("The portable settings could not be fully applied."));
        restore->setProperty("state", QStringLiteral("partial"));
        restore->setProperty("message",
                             QStringLiteral("Room keys were imported, but the "
                                            "portable settings could not be fully restored."));

        QObject *keyResult = dialog.find(QStringLiteral("recoveryBundleKeyResult"));
        QObject *settingsResult =
            dialog.find(QStringLiteral("recoveryBundleSettingsResult"));
        QObject *overall = dialog.find(QStringLiteral("recoveryBundleOverallResult"));
        QVERIFY(keyResult);
        QVERIFY(settingsResult);
        QVERIFY(overall);
        QVERIFY(keyResult->property("text").toString().contains(
            QStringLiteral("room keys")));
        QVERIFY(settingsResult->property("text").toString().contains(
            QStringLiteral("settings")));
        QVERIFY(overall->property("text").toString().contains(
            QStringLiteral("could not be fully restored")));
        QCOMPARE(accessibleName(keyResult),
                 keyResult->property("text").toString());
        QCOMPARE(accessibleName(settingsResult),
                 settingsResult->property("text").toString());
        QCOMPARE(accessibleName(overall),
                 overall->property("text").toString());

        restore->setProperty("keyState", QStringLiteral("failed"));
        restore->setProperty(
            "keyMessage",
            QStringLiteral("The passphrase is incorrect or the key export is corrupted."));
        restore->setProperty("settingsState", QStringLiteral("skipped"));
        restore->setProperty(
            "settingsMessage",
            QStringLiteral("The passphrase is incorrect, so portable settings "
                           "were not changed."));
        restore->setProperty("state", QStringLiteral("failed"));
        restore->setProperty(
            "message",
            QStringLiteral("The passphrase is incorrect or the key export is corrupted."));
        QVERIFY(settingsResult->property("text").toString().contains(
            QStringLiteral("portable settings were not changed")));
        QCOMPARE(accessibleName(settingsResult),
                 settingsResult->property("text").toString());
    }

    void legacyImportPanelDropsThePreviousAccountsResultOnAccountChange()
    {
        QQmlApplicationEngine engine;
        QObject *fakeApp = createFake(&engine, QByteArray(kLegacyImportAppFake));
        QVERIFY(fakeApp);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), fakeApp);

        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("RoomKeyImportPanel"));
        if (created.isEmpty())
            QVERIFY(created.wait(8000));
        QObject *panel = engine.rootObjects().value(0);
        QVERIFY(panel);
        QObject *status = panel->findChild<QObject *>(
            QStringLiteral("roomKeyImportStatus"));
        QObject *fileName = panel->findChild<QObject *>(
            QStringLiteral("roomKeyImportFileName"));
        QObject *chooser = panel->findChild<QObject *>(
            QStringLiteral("roomKeyImportFileDialog"));
        QVERIFY(status);
        QVERIFY(fileName);
        QVERIFY(chooser);

        fakeApp->setProperty("roomKeyImportImportedCount", 5);
        fakeApp->setProperty("roomKeyImportAffectedRoomCount", 2);
        fakeApp->setProperty("roomKeyImportState", QStringLiteral("done"));
        QVERIFY(QMetaObject::invokeMethod(fakeApp, "roomKeyImportStateChanged"));
        QTRY_VERIFY(status->property("text").toString().contains(
            QStringLiteral("Room-key import complete")));

        panel->setProperty("selectedFileUrl",
                           QUrl::fromLocalFile(QStringLiteral(
                               "/tmp/account-a-keys.txt")));
        panel->setProperty("selectedFileName",
                           QStringLiteral("account-a-keys.txt"));
        QCOMPARE(fileName->property("text").toString(),
                 QStringLiteral("account-a-keys.txt"));
        QVERIFY(QMetaObject::invokeMethod(chooser, "open"));
        QCOMPARE(chooser->property("requestId").toInt(), 1);

        fakeApp->setProperty("roomKeyImportState", QString());
        QVERIFY(QMetaObject::invokeMethod(fakeApp, "roomKeyImportStateChanged"));
        QTRY_COMPARE(status->property("text").toString(), QString());
        QCOMPARE(panel->property("selectedFileName").toString(), QString());
        QVERIFY(panel->property("selectedFileUrl").toUrl().isEmpty());
        QCOMPARE(fileName->property("text").toString(),
                 QStringLiteral("(no file selected)"));
        QVERIFY(QMetaObject::invokeMethod(fakeApp, "finishChoosing",
            Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(QUrl::fromLocalFile(
                QStringLiteral("/tmp/late-a-keys.txt"))))));
        QVERIFY(panel->property("selectedFileUrl").toUrl().isEmpty());
    }

    void recoveryBundleIgnoresAChooserReplyFromThePreviousAccount()
    {
        QQmlApplicationEngine engine;
        QObject *fakeApp = createFake(&engine, QByteArray(kLegacyImportAppFake));
        QVERIFY(fakeApp);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), fakeApp);
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(restore);
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "openRestore"));
        QTRY_VERIFY(dialog.root()->property("opened").toBool());
        QObject *chooser = dialog.find(QStringLiteral("recoveryBundleOpenDialog"));
        QVERIFY(chooser);
        QVERIFY(QMetaObject::invokeMethod(chooser, "open"));
        QCOMPARE(chooser->property("requestId").toInt(), 1);

        QVERIFY(QMetaObject::invokeMethod(fakeApp, "switchAccount"));
        QVERIFY(QMetaObject::invokeMethod(fakeApp, "finishChoosing",
            Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(QUrl::fromLocalFile(
                QStringLiteral("/tmp/late-a-bundle.zip"))))));
        QTRY_VERIFY(!dialog.root()->property("visible").toBool());
        QVERIFY(!restore->property("previewReady").toBool());
        QCOMPARE(dialog.root()->property("chosenFileName").toString(), QString());
    }

    void restoreConfirmsTheChosenOperationsAndClearsThePassphrase()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(restore);
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));
        dialog.root()->setProperty("mode", QStringLiteral("restore"));
        QVERIFY(dialog.root()->setProperty(
            "restorePath",
            QUrl::fromLocalFile(QStringLiteral("/tmp/bundle.zip"))));

        QObject *pass = dialog.find(QStringLiteral("recoveryBundleRestorePassphrase"));
        QVERIFY(pass);
        pass->setProperty("text", QStringLiteral("secret passphrase"));
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startRestore"));
        QCOMPARE(restore->property("confirms").toInt(), 1);
        QVERIFY(restore->property("lastKeys").toBool());
        QVERIFY(restore->property("lastSettings").toBool());
        QVERIFY(pass->property("text").toString().isEmpty());

        dialog.root()->setProperty("restoreRoomKeys", false);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startRestore"));
        QCOMPARE(restore->property("confirms").toInt(), 2);
        QVERIFY(!restore->property("lastKeys").toBool());
    }

    void cancellationCopyIsVisibleAndAccessible()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(restore);
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));
        dialog.root()->setProperty("mode", QStringLiteral("restore"));

        restore->setProperty("state", QStringLiteral("canceled"));
        restore->setProperty(
            "message", QStringLiteral("Restoring was canceled. The room-key "
                                      "import may still finish; it will not be "
                                      "retried."));
        QObject *overall = dialog.find(QStringLiteral("recoveryBundleOverallResult"));
        QVERIFY(overall);
        QVERIFY(overall->property("text").toString().contains(
            QStringLiteral("canceled")));
        QCOMPARE(accessibleName(overall),
                 overall->property("text").toString());
    }

    void openedDialogExposesScopePreviewAndResults()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        QObject *bundle = createFake(&engine, QByteArray(kExportFake));
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(bundle);
        QVERIFY(restore);
        dialog.root()->setProperty("bundle", QVariant::fromValue(bundle));
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));

        dialog.root()->setProperty("allRooms", false);
        QObject *error = dialog.find(QStringLiteral("recoveryBundleEmptyScopeError"));
        QVERIFY(error);
        QTRY_VERIFY(effectiveVisible(error));
        QVERIFY(error->property("text").toString().contains(
            QStringLiteral("does not export everything")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        dialog.root()->setProperty("allRooms", true);
        dialog.root()->setProperty("rooms", sampleRooms());
        dialog.root()->setProperty(
            "target", QUrl::fromLocalFile(dir.filePath(QStringLiteral("out.zip"))));
        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QVERIFY(pass);
        QVERIFY(confirm);
        pass->setProperty("text", QStringLiteral("correct horse battery staple"));
        confirm->setProperty("text", QStringLiteral("correct horse battery staple"));
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));
        QObject *create = dialog.find(QStringLiteral("recoveryBundleCreateButton"));
        QVERIFY(create);
        QTRY_VERIFY(effectiveVisible(create));

        dialog.root()->setProperty("mode", QStringLiteral("restore"));
        restore->setProperty(
            "settingChanges",
            QVariantList{
                QVariantMap{ { QStringLiteral("group"), QStringLiteral("Appearance") },
                             { QStringLiteral("name"), QStringLiteral("textScale") },
                             { QStringLiteral("from"), 100 },
                             { QStringLiteral("to"), 120 } },
            });
        QVERIFY(dialog.root()->setProperty(
            "restorePath",
            QUrl::fromLocalFile(QStringLiteral("/tmp/bundle.zip"))));
        QTRY_VERIFY(dialog.root()->property("restorePreviewReady").toBool());
        QObject *meta = dialog.find(QStringLiteral("recoveryBundleRestoreMeta"));
        QVERIFY(meta);
        QTRY_VERIFY(effectiveVisible(meta));

        restore->setProperty("keyState", QStringLiteral("success"));
        restore->setProperty("keyMessage", QStringLiteral("Imported 12 room keys."));
        restore->setProperty("settingsState", QStringLiteral("failed"));
        restore->setProperty("settingsMessage",
                             QStringLiteral("The portable settings could not be fully applied."));
        QObject *keyResult = dialog.find(QStringLiteral("recoveryBundleKeyResult"));
        QObject *settingsResult =
            dialog.find(QStringLiteral("recoveryBundleSettingsResult"));
        QVERIFY(keyResult);
        QVERIFY(settingsResult);
        QTRY_VERIFY(effectiveVisible(keyResult));
        QTRY_VERIFY(effectiveVisible(settingsResult));

        restore->setProperty("keyState", QStringLiteral("failed"));
        restore->setProperty(
            "keyMessage",
            QStringLiteral("The passphrase is incorrect or the key export is corrupted."));
        restore->setProperty("settingsState", QStringLiteral("skipped"));
        restore->setProperty(
            "settingsMessage",
            QStringLiteral("The passphrase is incorrect, so portable settings "
                           "were not changed."));
        QTRY_VERIFY(effectiveVisible(settingsResult));
        QVERIFY(settingsResult->property("text").toString().contains(
            QStringLiteral("portable settings were not changed")));
    }

    void replacementConsentIsExplicitAfterTheFailedAttempt()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        QObject *bundle = createFake(&engine, QByteArray(kExportFake));
        QVERIFY(bundle);
        dialog.root()->setProperty("bundle", QVariant::fromValue(bundle));
        dialog.root()->setProperty("rooms", sampleRooms());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.zip"));
        dialog.root()->setProperty("target", QUrl::fromLocalFile(path));
        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QVERIFY(pass);
        QVERIFY(confirm);
        const QString secret = QStringLiteral("correct horse battery staple");
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));

        QFile appeared(path);
        QVERIFY(appeared.open(QIODevice::WriteOnly));
        appeared.write(QByteArrayLiteral("appeared after selection"));
        appeared.close();

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));
        QCOMPARE(bundle->property("starts").toInt(), 1);
        QVERIFY(!bundle->property("replacedExisting").toBool());
        QFile intact(path);
        QVERIFY(intact.open(QIODevice::ReadOnly));
        QCOMPARE(intact.readAll(), QByteArrayLiteral("appeared after selection"));

        bundle->setProperty("state", QStringLiteral("needs_overwrite"));
        QObject *warning = dialog.find(QStringLiteral("recoveryBundleReplaceWarning"));
        QObject *create = dialog.find(QStringLiteral("recoveryBundleCreateButton"));
        QObject *replace = dialog.find(QStringLiteral("recoveryBundleReplaceButton"));
        QVERIFY(warning);
        QVERIFY(create);
        QVERIFY(replace);
        QTRY_VERIFY(effectiveVisible(warning));
        QTRY_VERIFY(effectiveVisible(replace));
        QVERIFY(!effectiveVisible(create));
        QVERIFY(warning->property("text").toString().contains(
            QStringLiteral("untouched")));
        QVERIFY(warning->property("text").toString().contains(
            QStringLiteral("out.zip")));

        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "replaceExisting"));
        QCOMPARE(bundle->property("starts").toInt(), 2);
        QVERIFY(bundle->property("replacedExisting").toBool());

        dialog.root()->setProperty("replaceConsent", true);
        dialog.root()->setProperty(
            "target", QUrl::fromLocalFile(dir.filePath(QStringLiteral("other.zip"))));
        QVERIFY(!dialog.root()->property("replaceConsent").toBool());
    }

    void replaceConsentIsUsableImmediatelyWithoutRetypingOrRechoosing()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        QObject *bundle = createFake(&engine, QByteArray(kExportFake));
        QVERIFY(bundle);
        dialog.root()->setProperty("bundle", QVariant::fromValue(bundle));
        dialog.root()->setProperty("rooms", sampleRooms());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.zip"));
        {
            QFile prior(path);
            QVERIFY(prior.open(QIODevice::WriteOnly));
            prior.write(QByteArrayLiteral("prior bundle"));
            prior.close();
        }
        const QUrl target = QUrl::fromLocalFile(path);
        dialog.root()->setProperty("target", target);
        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QVERIFY(pass);
        QVERIFY(confirm);
        const QString secret = QStringLiteral("correct horse battery staple");
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));
        QCOMPARE(bundle->property("starts").toInt(), 1);
        QVERIFY(!bundle->property("replacedExisting").toBool());
        QVERIFY(pass->property("text").toString().isEmpty());
        QVERIFY(confirm->property("text").toString().isEmpty());
        {
            QFile intact(path);
            QVERIFY(intact.open(QIODevice::ReadOnly));
            QCOMPARE(intact.readAll(), QByteArrayLiteral("prior bundle"));
        }

        bundle->setProperty("state", QStringLiteral("needs_overwrite"));
        QObject *replace = dialog.find(QStringLiteral("recoveryBundleReplaceButton"));
        QVERIFY(replace);
        QTRY_VERIFY(effectiveVisible(replace));
        QVERIFY(dialog.root()->property("previewShown").toBool());
        QCOMPARE(dialog.root()->property("target").toUrl(), target);
        QTRY_VERIFY2(replace->property("enabled").toBool(),
                     "Replace consent is disabled right after the refusal");

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "replaceExisting"));
        QCOMPARE(bundle->property("starts").toInt(), 2);
        QVERIFY(bundle->property("replacedExisting").toBool());
        QCOMPARE(bundle->property("lastPassphrase").toString(), secret);
        QCOMPARE(dialog.root()->property("target").toUrl(), target);
    }

    void restorePreviewListsValidatedSettingChanges()
    {
        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        QObject *restore = createFake(&engine, QByteArray(kRestoreFake));
        QVERIFY(restore);
        dialog.root()->setProperty("restore", QVariant::fromValue(restore));
        dialog.root()->setProperty("mode", QStringLiteral("restore"));
        restore->setProperty(
            "settingChanges",
            QVariantList{
                QVariantMap{ { QStringLiteral("group"), QStringLiteral("Appearance") },
                             { QStringLiteral("name"), QStringLiteral("textScale") },
                             { QStringLiteral("from"), 100 },
                             { QStringLiteral("to"), 120 } },
                QVariantMap{ { QStringLiteral("group"), QStringLiteral("Layout") },
                             { QStringLiteral("name"), QStringLiteral("messageLayout") },
                             { QStringLiteral("from"), 0 },
                             { QStringLiteral("to"), 2 } },
            });
        QVERIFY(dialog.root()->setProperty(
            "restorePath",
            QUrl::fromLocalFile(QStringLiteral("/tmp/bundle.zip"))));
        QTRY_VERIFY(dialog.root()->property("restorePreviewReady").toBool());

        QObject *list = dialog.find(QStringLiteral("recoveryBundleSettingChanges"));
        QVERIFY(list);
        auto *listItem = qobject_cast<QQuickItem *>(list);
        QVERIFY(listItem);
        QObject *row = nullptr;
        QTRY_VERIFY((row = findNamed(listItem,
                                     QStringLiteral("recoveryBundleSettingChange"))));
        const QString text = row->property("text").toString();
        QVERIFY(text.contains(QStringLiteral("textScale")));
        QVERIFY(text.contains(QStringLiteral("100")));
        QVERIFY(text.contains(QStringLiteral("120")));
        QCOMPARE(accessibleName(row), text);
        QCOMPARE(row->property("textFormat").toInt(), int(Qt::PlainText));
    }

#ifdef HAVE_RECOVERY_BUNDLE_EXPORT
    void realControllerReplacementKeepsThenReplacesTheFile()
    {
        FakeExportClient client;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        dialog.root()->setProperty("bundle", QVariant::fromValue(&controller));
        dialog.root()->setProperty("rooms", sampleRooms());
        dialog.root()->setProperty("includeSettings", false);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.zip"));
        dialog.root()->setProperty("target", QUrl::fromLocalFile(path));
        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QVERIFY(pass);
        QVERIFY(confirm);
        const QString secret = QStringLiteral("correct horse battery staple");
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));

        QFile appeared(path);
        QVERIFY(appeared.open(QIODevice::WriteOnly));
        appeared.write(QByteArrayLiteral("appeared after selection"));
        appeared.close();

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(),
                                  QStringLiteral("needs_overwrite"), 8000);
        QFile intact(path);
        QVERIFY(intact.open(QIODevice::ReadOnly));
        QCOMPARE(intact.readAll(), QByteArrayLiteral("appeared after selection"));

        QObject *replace = dialog.find(QStringLiteral("recoveryBundleReplaceButton"));
        QVERIFY(replace);
        QTRY_VERIFY(effectiveVisible(replace));
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "replaceExisting"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QFile replaced(path);
        QVERIFY(replaced.open(QIODevice::ReadOnly));
        bool zipOk = false;
        lightning::logexport::readZip(replaced.readAll(), &zipOk);
        QVERIFY(zipOk);
    }

    void realControllerReplaceConsentNeedsNoRetypingOrNewDestination()
    {
        FakeExportClient client;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QQmlApplicationEngine engine;
        LoadedDialog dialog(&engine);
        QVERIFY(dialog.root());
        QVERIFY(dialog.open());
        dialog.root()->setProperty("bundle", QVariant::fromValue(&controller));
        dialog.root()->setProperty("rooms", sampleRooms());
        dialog.root()->setProperty("includeSettings", false);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.zip"));
        {
            QFile prior(path);
            QVERIFY(prior.open(QIODevice::WriteOnly));
            prior.write(QByteArrayLiteral("prior bundle"));
            prior.close();
        }
        const QUrl target = QUrl::fromLocalFile(path);
        dialog.root()->setProperty("target", target);
        QObject *pass = dialog.find(QStringLiteral("recoveryBundlePassphraseField"));
        QObject *confirm = dialog.find(QStringLiteral("recoveryBundleConfirmField"));
        QVERIFY(pass);
        QVERIFY(confirm);
        const QString secret = QStringLiteral("correct horse battery staple");
        pass->setProperty("text", secret);
        confirm->setProperty("text", secret);
        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "showPreview"));

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "startExport"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(),
                                  QStringLiteral("needs_overwrite"), 8000);
        {
            QFile intact(path);
            QVERIFY(intact.open(QIODevice::ReadOnly));
            QCOMPARE(intact.readAll(), QByteArrayLiteral("prior bundle"));
        }
        QVERIFY(pass->property("text").toString().isEmpty());
        QVERIFY(confirm->property("text").toString().isEmpty());

        QObject *replace = dialog.find(QStringLiteral("recoveryBundleReplaceButton"));
        QVERIFY(replace);
        QTRY_VERIFY(effectiveVisible(replace));
        QTRY_VERIFY2(replace->property("enabled").toBool(),
                     "Replace consent is disabled right after the refusal");
        QCOMPARE(dialog.root()->property("target").toUrl(), target);

        QVERIFY(QMetaObject::invokeMethod(dialog.root(), "replaceExisting"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QCOMPARE(dialog.root()->property("stagedPassphrase").toString(),
                 QString());
        QFile replaced(path);
        QVERIFY(replaced.open(QIODevice::ReadOnly));
        const QByteArray written = replaced.readAll();
        QVERIFY(written != QByteArrayLiteral("prior bundle"));
        bool zipOk = false;
        lightning::logexport::readZip(written, &zipOk);
        QVERIFY(zipOk);
    }

    void exportControllerRefusesAnEmptySelectedScope()
    {
        FakeExportClient client;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QUrl target =
            QUrl::fromLocalFile(dir.filePath(QStringLiteral("bundle.zip")));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(!controller.start(target, pass, pass,
                                  QStringLiteral("selected"), {}, false, false));
        QCOMPARE(client.strictSelectedCalls, 0);
        QCOMPARE(client.selectedCalls, 0);
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QVERIFY(controller.resultMessage().contains(
            QStringLiteral("at least one room")));
        QVERIFY(!QFileInfo::exists(target.toLocalFile()));
    }

    void exportControllerUsesStrictDispatchForBothScopes()
    {
        FakeExportClient client;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString pass = QStringLiteral("correct horse battery staple");
        const QList<QUrl> targets{
            QUrl::fromLocalFile(dir.filePath(QStringLiteral("all.zip"))),
            QUrl::fromLocalFile(dir.filePath(QStringLiteral("selected.zip"))),
        };
        QVERIFY(controller.start(targets[0], pass, pass,
                                 QStringLiteral("all"), {}, false, false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QCOMPARE(client.strictAllCalls, 1);
        QCOMPARE(client.allCalls, 0);
        QVERIFY(client.sawStagingDir);

        const QStringList rooms{ QStringLiteral("!a:example.org"),
                                 QStringLiteral("!b:example.org") };
        QVERIFY(controller.start(targets[1], pass, pass,
                                 QStringLiteral("selected"), rooms, false, false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QCOMPARE(client.strictSelectedCalls, 1);
        QCOMPARE(client.selectedCalls, 0);
        QCOMPARE(client.strictSelectedRooms, rooms);
        QVERIFY(client.sawStagingDir);
    }

    void strictStagingFailureLeavesTheDestinationUntouched()
    {
        FakeExportClient client;
        client.failCategory = QStringLiteral("permission_denied");
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        QFile existing(path);
        QVERIFY(existing.open(QIODevice::WriteOnly));
        existing.write(QByteArrayLiteral("prior destination"));
        existing.close();

        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("failed"),
                                  8000);
        QCOMPARE(client.strictSelectedCalls, 1);
        QFile unchanged(path);
        QVERIFY(unchanged.open(QIODevice::ReadOnly));
        QCOMPARE(unchanged.readAll(), QByteArrayLiteral("prior destination"));
    }

    void heldWriterKeepsStagingThroughTimeout()
    {
        FakeExportClient client;
        client.hold = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));
        controller.setExportTimeoutMs(30);

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QTRY_COMPARE(controller.state(), QStringLiteral("indeterminate"));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        QVERIFY(!QFileInfo::exists(path));

        client.finishHeld(true);
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
    }

    void heldWriterKeepsStagingAcrossAccountSwitch()
    {
        FakeExportClient client;
        client.hold = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        QVERIFY(!QFileInfo::exists(path));

        client.finishHeld(true);
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
    }

    void heldWriterCancelKeepsStagingUntilTheTerminal()
    {
        FakeExportClient client;
        client.hold = true;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);

        controller.cancel();
        QCOMPARE(controller.state(), QStringLiteral("cancelled"));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        QVERIFY(!QFileInfo::exists(path));

        client.finishHeld(true);
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(!controller.resultOk());
    }

    void unrelatedTerminalDoesNotSettleTheBundle()
    {
        FakeExportClient client;
        client.hold = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        const quint64 mine = client.heldOp;
        QVERIFY(mine != 0);
        Q_EMIT client.roomKeyExportFinished(mine + 100, true, 3, QString());
        QTest::qWait(20);
        QCOMPARE(controller.state(), QStringLiteral("exporting"));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        QVERIFY(!QFileInfo::exists(path));

        client.finishHeld(false, QStringLiteral("cancelled"));
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QVERIFY(!QFileInfo::exists(path));
    }

    void retiredAccountDoesNotBlockTheNextAccount()
    {
        FakeExportClient client;
        client.hold = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString targetA = dir.filePath(QStringLiteral("alice.zip"));
        const QString targetB = dir.filePath(QStringLiteral("bob.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(targetA), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        const quint64 aliceOp = client.heldOp;
        QVERIFY(aliceOp != 0);

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        QVERIFY(!controller.busy());
        client.hold = false;
        QVERIFY(controller.start(QUrl::fromLocalFile(targetB), pass, pass,
                                 QStringLiteral("all"), {}, false, false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QVERIFY(QFileInfo::exists(targetB));
        QVERIFY(!QFileInfo::exists(targetA));
        QCOMPARE(stagingEntries(root.path()).size(), 1);

        Q_EMIT client.roomKeyExportFinished(aliceOp, false, 0,
                                            QStringLiteral("cancelled"));
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QVERIFY(QFileInfo::exists(targetB));
        QVERIFY(!QFileInfo::exists(targetA));
    }

    void retiredBackendHandleDoesNotBlockTheNextAccount()
    {
        auto world = std::make_shared<FakeExportWorld>();
        RecoveryBundleExportController controller;
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString targetA = dir.filePath(QStringLiteral("alice.zip"));
        const QString targetB = dir.filePath(QStringLiteral("bob.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");

        auto backendA = std::make_unique<FakeExportBackend>(world, 1);
        FakeExportBackend *fakeA = backendA.get();
        controller.setBackend(std::move(backendA));
        fakeA->hold = true;
        QVERIFY(controller.start(QUrl::fromLocalFile(targetA), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        const quint64 aliceOp = fakeA->activeOp();
        QVERIFY(aliceOp != 0);
        fakeA->writeOnStart = false;
        fakeA->startSelected(dir.filePath(QStringLiteral("probe.txt")),
                             root.path(), QString(), { QStringLiteral("!a:b") });
        QVERIFY(fakeA->lastPermitRefused);

        // The whole backend handle is destroyed while its writer still runs;
        // a different handle takes over without waiting for it.
        auto backendB = std::make_unique<FakeExportBackend>(world, 2);
        FakeExportBackend *fakeB = backendB.get();
        controller.setBackend(std::move(backendB));
        QCOMPARE(world->destroyedBackends, 1);
        QVERIFY(!controller.busy());

        controller.setAccountId(QStringLiteral("@bob:example.org"));
        fakeB->hold = false;
        QVERIFY(controller.start(QUrl::fromLocalFile(targetB), pass, pass,
                                 QStringLiteral("all"), {}, false, false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QVERIFY(QFileInfo::exists(targetB));
        QVERIFY(!QFileInfo::exists(targetA));
        QCOMPARE(stagingEntries(root.path()).size(), 1);

        // The retired writer stops without its GUI terminal; the process-wide
        // terminal the replacement handle sees releases only A's staging.
        fakeB->finishHeld(aliceOp);
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
        QCOMPARE(controller.state(), QStringLiteral("success"));
        QVERIFY(controller.resultOk());
        QVERIFY(QFileInfo::exists(targetB));
        QVERIFY(!QFileInfo::exists(targetA));
    }

    void cancelAfterPublicationKeepsTheSuccessfulOutcome()
    {
        FakeExportClient client;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        QSemaphore published;
        QSemaphore release;
        controller.setCompletionGateForTest([&] {
            published.release();
            release.acquire();
        });

        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QTRY_VERIFY(published.available() > 0);
        controller.cancel();
        QCOMPARE(controller.state(), QStringLiteral("cancelling"));
        release.release();
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QVERIFY(controller.resultOk());
        QFile written(path);
        QVERIFY(written.open(QIODevice::ReadOnly));
        bool zipOk = false;
        lightning::logexport::readZip(written.readAll(), &zipOk);
        QVERIFY(zipOk);
    }

    void cancelDuringHeldPreparationKeepsTheDestination()
    {
        FakeExportClient client;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        QFile prior(path);
        QVERIFY(prior.open(QIODevice::WriteOnly));
        prior.write(QByteArrayLiteral("prior destination"));
        prior.close();

        QSemaphore entered;
        QSemaphore release;
        std::atomic<int> calls{0};
        controller.setPreparationGateForTest([&] {
            if (calls.fetch_add(1) == 0) {
                entered.release();
                release.acquire();
            }
        });

        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, true));
        QTRY_VERIFY(entered.available() > 0);
        controller.cancel();
        QCOMPARE(controller.state(), QStringLiteral("cancelling"));
        release.release();
        QTRY_COMPARE(controller.state(), QStringLiteral("cancelled"));
        QTRY_VERIFY(!controller.workerActive());
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());

        QFile unchanged(path);
        QVERIFY(unchanged.open(QIODevice::ReadOnly));
        QCOMPARE(unchanged.readAll(), QByteArrayLiteral("prior destination"));
    }

    void heldWriterPublishesOnlyAfterItsTerminal()
    {
        FakeExportClient client;
        client.hold = true;
        client.writeOnStart = true;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir root;
        QVERIFY(root.isValid());
        controller.setStagingRoot(root.path());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        const QString pass = QStringLiteral("correct horse battery staple");
        QVERIFY(controller.start(QUrl::fromLocalFile(path), pass, pass,
                                 QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") },
                                 false, false));
        QCOMPARE(stagingEntries(root.path()).size(), 1);
        QVERIFY(!QFileInfo::exists(path));

        client.finishHeld(true);
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QVERIFY(QFileInfo::exists(path));
        QTRY_VERIFY(stagingEntries(root.path()).isEmpty());
    }

    void overwriteRefusalLeavesTheFileThenReplaces()
    {
        FakeExportClient client;
        RecoveryBundleExportController controller;
        controller.setClient(&client);
        controller.setAccountId(QStringLiteral("@alice:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("bundle.zip"));
        QFile existing(path);
        QVERIFY(existing.open(QIODevice::WriteOnly));
        existing.write(QByteArrayLiteral("prior destination"));
        existing.close();

        const QString pass = QStringLiteral("correct horse battery staple");
        const QUrl target = QUrl::fromLocalFile(path);
        QVERIFY(controller.start(target, pass, pass, QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") }, false,
                                 false));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(),
                                  QStringLiteral("needs_overwrite"), 8000);
        QFile unchanged(path);
        QVERIFY(unchanged.open(QIODevice::ReadOnly));
        QCOMPARE(unchanged.readAll(), QByteArrayLiteral("prior destination"));

        QVERIFY(controller.start(target, pass, pass, QStringLiteral("selected"),
                                 { QStringLiteral("!a:example.org") }, false,
                                 true));
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), QStringLiteral("success"),
                                  8000);
        QFile replaced(path);
        QVERIFY(replaced.open(QIODevice::ReadOnly));
        bool zipOk = false;
        lightning::logexport::readZip(replaced.readAll(), &zipOk);
        QVERIFY(zipOk);
    }
#endif
};

QTEST_MAIN(RecoveryBundleQmlTest)
#include "RecoveryBundleQmlTest.moc"
