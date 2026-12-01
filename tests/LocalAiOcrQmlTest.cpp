#include <QtTest/QtTest>

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>

#include <functional>
#include <memory>

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "media/MediaVisibilityStore.h"

using lightning::ai::AiController;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::SourcePreparer;

namespace {

const QString kRoomId = QStringLiteral("!room:mock.local");
const QString kResultText = QStringLiteral("97x53");

class HoldPreparer final : public SourcePreparer
{
public:
    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        ++prepareCount;
        lastRoom = roomId;
        lastEvent = eventId;
        lastParams = params;
        if (!hold) {
            done(request(roomId, eventId, params), ErrorCode::None);
            return;
        }
        m_done = std::move(done);
        m_room = roomId;
        m_event = eventId;
        m_params = params;
    }

    void finish()
    {
        if (!m_done)
            return;
        auto done = std::move(m_done);
        m_done = nullptr;
        done(request(m_room, m_event, m_params), ErrorCode::None);
    }

    bool hold = false;
    int prepareCount = 0;
    QString lastRoom;
    QString lastEvent;
    QVariantMap lastParams;

private:
    static JobRequest request(const QString &roomId, const QString &eventId,
                              const QVariantMap &params)
    {
        JobRequest request;
        request.capability = Capability::Ocr;
        request.source.accountId = QStringLiteral("@alice:mock.local");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.source.contentHash = QByteArrayLiteral("ocr-qml-source");
        request.payload = QByteArray(97 * 53, '\0');
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("gray8"));
        request.payloadInfo.insert(QStringLiteral("width"), 97);
        request.payloadInfo.insert(QStringLiteral("height"), 53);
        request.payloadInfo.insert(QStringLiteral("stride"), 97);
        request.params = QJsonObject::fromVariantMap(params);
        return request;
    }

    std::function<void(std::optional<JobRequest>, ErrorCode)> m_done;
    QString m_room;
    QString m_event;
    QVariantMap m_params;
};

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 900
    height: 700
    visible: true

    ImageViewerOverlay { id: viewer }

    function openAt(list, index) { viewer.openAt(list, index) }
    function showAt(index) { viewer.showAt(index) }
    function isOpen() { return viewer.opened }
    function currentEvent() {
        return viewer.current !== null ? (viewer.current.eventId || "") : ""
    }
    function reveal(eventId) { SpoilerState.reveal(eventId) }
    function extractText() { viewer.extractText() }

    // A Popup's default property is contentData, not data.
    function menuObject() {
        for (var i = 0; i < viewer.contentData.length; ++i) {
            var d = viewer.contentData[i]
            if (d && d.objectName === "imageViewerContextMenu")
                return d
        }
        return null
    }
    function openMenu() {
        var m = menuObject()
        if (m)
            m.popup(Overlay.overlay, 20, 20)
    }
    function menuOpened() {
        var m = menuObject()
        return m ? m.opened : false
    }
    function menuItem(name) {
        var m = menuObject()
        if (!m || !m.opened)
            return null
        for (var i = 0; i < m.count; ++i) {
            var item = m.itemAt(i)
            if (item && item.objectName === name)
                return item
        }
        return null
    }
    function menuItemVisible(name) {
        var item = menuItem(name)
        return !!item && item.visible
    }
    function findNamed(item, name) {
        if (!item)
            return null
        if (item.objectName === name)
            return item
        for (var i = 0; i < item.children.length; ++i) {
            var hit = findNamed(item.children[i], name)
            if (hit)
                return hit
        }
        return null
    }
    function noticeText() {
        var label = findNamed(viewer.contentItem, "imageViewerOcrNotice")
        return label ? label.text : ""
    }
    function copyText() { viewer.copyOcrText() }
}
)QML";

QStringList g_messages;
QtMessageHandler g_previousHandler = nullptr;

void captureMessage(QtMsgType type, const QMessageLogContext &context,
                    const QString &message)
{
    g_messages.append(message);
    if (g_previousHandler)
        g_previousHandler(type, context, message);
}

} // namespace

class LocalAiOcrQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    QTemporaryDir m_imageDir;
    QString m_imageOne;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlEngine> m_engine;
    QQuickWindow *m_window = nullptr;
    QObject *m_root = nullptr;
    HoldPreparer *m_preparer = nullptr;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    AiController *ai() const
    {
        return qobject_cast<AiController *>(m_controller->ai());
    }

    void writeModel()
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/mock-model");
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonObject record{
            { QStringLiteral("id"), QStringLiteral("mock-model") },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), QStringLiteral("Mock model") },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("ocr") } },
            { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
                                      { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void loadScene()
    {
        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));
        m_controller->setCurrentRoomId(kRoomId);

        AiController *controller = ai();
        QVERIFY(controller);
        controller->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel();
        controller->modelManager()->rescan();
        controller->setEnabled(true);
        controller->setCapabilityEnabled(QStringLiteral("ocr"), true);
        controller->setLabsVisible(true);
        auto preparer = std::make_unique<HoldPreparer>();
        m_preparer = preparer.get();
        controller->registerPreparer(Capability::Ocr, std::move(preparer));

        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("local-ai-ocr-scene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }

    QVariant call(const char *name)
    {
        QVariant out;
        const bool ok = QMetaObject::invokeMethod(
            m_root, name, Q_RETURN_ARG(QVariant, out));
        if (!ok)
            return {};
        return out;
    }

    bool openImage(const QVariantMap &entry)
    {
        return QMetaObject::invokeMethod(
            m_root, "openAt",
            Q_ARG(QVariant, QVariant(QVariantList{ entry })),
            Q_ARG(QVariant, QVariant(0)));
    }

    bool openImages(const QVariantList &entries, int index)
    {
        return QMetaObject::invokeMethod(
            m_root, "openAt", Q_ARG(QVariant, QVariant(entries)),
            Q_ARG(QVariant, QVariant(index)));
    }

    void openMenu()
    {
        QMetaObject::invokeMethod(m_root, "openMenu");
        QTRY_VERIFY(call("menuOpened").toBool());
    }

    QQuickItem *menuItem(const QString &name)
    {
        QVariant out;
        QMetaObject::invokeMethod(m_root, "menuItem", Q_RETURN_ARG(QVariant, out),
                                  Q_ARG(QVariant, QVariant(name)));
        return qobject_cast<QQuickItem *>(out.value<QObject *>());
    }

    bool menuItemVisible(const QString &name)
    {
        QVariant out;
        QMetaObject::invokeMethod(m_root, "menuItemVisible",
                                  Q_RETURN_ARG(QVariant, out),
                                  Q_ARG(QVariant, QVariant(name)));
        return out.toBool();
    }

    QString noticeText()
    {
        return call("noticeText").toString();
    }

    static QVariantMap imageEntry(const QString &eventId, bool spoiler = false,
                                  const QString &imagePath = QString())
    {
        return QVariantMap{
            { QStringLiteral("row"), 0 },
            { QStringLiteral("mediaKey"), eventId },
            { QStringLiteral("eventId"), eventId },
            { QStringLiteral("filename"), eventId + QStringLiteral(".png") },
            { QStringLiteral("sender"), QStringLiteral("@bob:mock.local") },
            { QStringLiteral("senderId"), QStringLiteral("@bob:mock.local") },
            { QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc() },
            { QStringLiteral("mime"), QStringLiteral("image/png") },
            { QStringLiteral("httpUrl"),
              imagePath.isEmpty() ? QUrl{} : QUrl::fromLocalFile(imagePath) },
            { QStringLiteral("isImage"), true },
            { QStringLiteral("isVideo"), false },
            { QStringLiteral("isVisual"), true },
            { QStringLiteral("thumbAvailable"), false },
            { QStringLiteral("spoiler"), spoiler },
            { QStringLiteral("size"), qint64(10) },
        };
    }

    static bool filesContain(const QString &root, const QString &needle)
    {
        QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile file(it.next());
            if (!file.open(QIODevice::ReadOnly))
                continue;
            if (file.size() <= 4 * 1024 * 1024
                && file.readAll().contains(needle.toUtf8()))
                return true;
        }
        return false;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_imageDir.isValid());
        QImage first(8, 6, QImage::Format_ARGB32_Premultiplied);
        first.fill(Qt::white);
        m_imageOne = m_imageDir.path() + QStringLiteral("/one.png");
        QVERIFY(first.save(m_imageOne, "PNG"));
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        g_previousHandler = qInstallMessageHandler(captureMessage);
    }

    void cleanup()
    {
        if (m_controller && ai())
            ai()->clearAll();
        delete m_root;
        m_root = nullptr;
        m_window = nullptr;
        m_engine.reset();
        m_preparer = nullptr;
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
        QGuiApplication::clipboard()->clear();
        g_messages.clear();
    }

    void extractTextIsOfferedOnlyForAViewerEvent()
    {
        loadScene();
        QVERIFY(openImage(imageEntry(QStringLiteral("$visible"), false,
                                     m_imageOne)));
        QVERIFY(call("isOpen").toBool());
        openMenu();
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));

        // Gallery tiles and profile pictures have no event to attach a result to.
        QVERIFY(openImage(imageEntry(QString(), false, m_imageOne)));
        openMenu();
        QVERIFY(!menuItemVisible(QStringLiteral("viewerExtractText")));
    }

    void aSourceWithoutARenderedImageNeverReachesThePreparer()
    {
        loadScene();
        QVERIFY(openImage(imageEntry(QStringLiteral("$placeholder"))));
        QVERIFY(call("isOpen").toBool());
        openMenu();
        QVERIFY(!menuItemVisible(QStringLiteral("viewerExtractText")));
        QMetaObject::invokeMethod(m_root, "extractText");
        QTest::qWait(50);
        QCOMPARE(m_preparer->prepareCount, 0);
    }

    void extractTextUsesTheShownSourceAndReveal()
    {
        loadScene();
        QVERIFY(openImage(imageEntry(QStringLiteral("$shown"), false,
                                     m_imageOne)));
        openMenu();
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));
        QMetaObject::invokeMethod(m_root, "extractText");
        QTRY_COMPARE(m_preparer->prepareCount, 1);
        QCOMPARE(m_preparer->lastRoom, kRoomId);
        QCOMPARE(m_preparer->lastEvent, QStringLiteral("$shown"));
        QCOMPARE(m_preparer->lastParams.value(QStringLiteral("revealed")).toBool(),
                 true);
    }

    void aCoveredSpoilerHasNoActionUntilRevealed()
    {
        loadScene();
        const QVariantMap covered =
            imageEntry(QStringLiteral("$spoiler"), true, m_imageOne);
        QVERIFY(openImage(covered));
        QVERIFY(!call("isOpen").toBool());

        QMetaObject::invokeMethod(m_root, "reveal",
                                  Q_ARG(QVariant, QVariant(QStringLiteral("$spoiler"))));
        QVERIFY(openImage(covered));
        QVERIFY(call("isOpen").toBool());
        openMenu();
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));
    }

    void hiddenMediaAndCollapsedEmbedsRefuseTheAction()
    {
        loadScene();
        QVERIFY(openImage(imageEntry(QStringLiteral("$hidden"), false,
                                     m_imageOne)));
        openMenu();
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));

        m_controller->mediaVisibility()->setHidden(QStringLiteral("$hidden"), true);
        QTRY_VERIFY(!menuItemVisible(QStringLiteral("viewerExtractText")));
        m_controller->mediaVisibility()->setHidden(QStringLiteral("$hidden"), false);
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));

        m_controller->settings()->setCollapseEmbeds(true);
        QTRY_VERIFY(!menuItemVisible(QStringLiteral("viewerExtractText")));
        m_controller->settings()->setCollapseEmbeds(false);
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));
    }

    void aResultArrivingAfterTheImageChangedStaysWithItsSource()
    {
        loadScene();
        m_preparer->hold = true;
        const QVariantList entries{
            imageEntry(QStringLiteral("$first"), false, m_imageOne),
            imageEntry(QStringLiteral("$second")) };
        QVERIFY(openImages(entries, 0));
        openMenu();
        QTRY_VERIFY(menuItemVisible(QStringLiteral("viewerExtractText")));
        QMetaObject::invokeMethod(m_root, "extractText");
        QTRY_COMPARE(m_preparer->prepareCount, 1);

        QMetaObject::invokeMethod(m_root, "showAt",
                                  Q_ARG(QVariant, QVariant(1)));
        QCOMPARE(call("currentEvent").toString(), QStringLiteral("$second"));
        QTRY_VERIFY(!menuItemVisible(QStringLiteral("viewerExtractText")));
        QMetaObject::invokeMethod(m_root, "extractText");
        QTest::qWait(50);
        QCOMPARE(m_preparer->prepareCount, 1);

        m_preparer->finish();
        QTRY_COMPARE(ai()->result(QStringLiteral("$first"), QStringLiteral("ocr"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(ai()->result(QStringLiteral("$second"), QStringLiteral("ocr"))
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
        QCOMPARE(noticeText(), QString());

        QMetaObject::invokeMethod(m_root, "showAt",
                                  Q_ARG(QVariant, QVariant(0)));
        QCOMPARE(call("currentEvent").toString(), QStringLiteral("$first"));
        QTRY_COMPARE(noticeText(),
                     QStringLiteral("Text extracted — shown under the message"));

        QMetaObject::invokeMethod(m_root, "copyText");
        QCOMPARE(QGuiApplication::clipboard()->text(), kResultText);
        QVERIFY(QGuiApplication::clipboard()->mimeData()->hasText());
        QCOMPARE(noticeText(), QStringLiteral("Copied"));

        QMetaObject::invokeMethod(m_root, "showAt",
                                  Q_ARG(QVariant, QVariant(1)));
        QCOMPARE(noticeText(), QString());

        QMetaObject::invokeMethod(m_root, "showAt",
                                  Q_ARG(QVariant, QVariant(0)));
        QTRY_COMPARE(noticeText(),
                     QStringLiteral("Text extracted — shown under the message"));

        QVERIFY(!filesContain(m_dataHome.path(), kResultText));
        QVERIFY(!filesContain(m_configHome.path(), kResultText));
        QVERIFY(!g_messages.join(QLatin1Char('\n')).contains(kResultText));

        ai()->discard(QStringLiteral("$first"), QStringLiteral("ocr"));
        QTRY_COMPARE(noticeText(), QString());
    }
};

QTEST_MAIN(LocalAiOcrQmlTest)
#include "LocalAiOcrQmlTest.moc"
