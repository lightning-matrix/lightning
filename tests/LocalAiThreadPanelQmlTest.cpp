#include <QtTest/QtTest>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <functional>
#include <memory>

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"

using lightning::ai::AiController;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::SourcePreparer;

namespace {

const QString kRoomId = QStringLiteral("!general:mock.local");

class RecordingPreparer final : public SourcePreparer
{
public:
    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    bool acceptsCapturedSource() const override { return true; }
#endif

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        this->roomId = roomId;
        this->eventId = eventId;
        JobRequest request;
        request.capability = Capability::Translation;
        request.source.accountId = QStringLiteral("@alice:mock.local");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.source.contentHash = QByteArrayLiteral("hash");
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        done(request, ErrorCode::None);
    }

    QString roomId;
    QString eventId;
};

QQuickItem *itemByObjectName(QQuickItem *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    for (QQuickItem *child : root->childItems()) {
        if (QQuickItem *hit = itemByObjectName(child, name))
            return hit;
    }
    return nullptr;
}

QString firstThreadRootId(MockMatrixClient &client, const QString &roomId)
{
    for (const auto &event : client.timeline(roomId)) {
        if (!event.threadRootId.isEmpty())
            return event.threadRootId;
    }
    return {};
}

} // namespace

class LocalAiThreadPanelQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QQuickWindow> m_window;
    QQuickItem *m_panel = nullptr;
    QQuickItem *m_row = nullptr;
    RecordingPreparer *m_preparer = nullptr;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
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
              QJsonArray{ QStringLiteral("translation") } },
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

    AiController *ai() const
    {
        return qobject_cast<AiController *>(m_controller->ai());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
    }

    void cleanup()
    {
        m_window.reset();
        m_engine.reset();
        m_controller.reset();
        m_panel = nullptr;
        m_row = nullptr;
        m_preparer = nullptr;
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void aThreadRowUsesTheRealRoomIdAndDiscardsItsResult()
    {
        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString rootId = firstThreadRootId(*mock, kRoomId);
        QVERIFY(!rootId.isEmpty());
        m_controller->thread()->openThread(kRoomId, rootId);
        QTRY_COMPARE(m_controller->thread()->state(),
                     ThreadController::Ready);

        ai()->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel();
        ai()->modelManager()->rescan();
        ai()->setEnabled(true);
        ai()->setCapabilityEnabled(QStringLiteral("translation"), true);
        ai()->setLabsVisible(true);
        auto preparer = std::make_unique<RecordingPreparer>();
        m_preparer = preparer.get();
        ai()->registerPreparer(Capability::Translation, std::move(preparer));

        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("ThreadPanel"));
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_panel = qobject_cast<QQuickItem *>(m_engine->rootObjects().first());
        QVERIFY(m_panel);
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(460, 720);
        m_panel->setParentItem(m_window->contentItem());
        m_panel->setSize(QSizeF(460, 720));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));

        auto *list = m_panel->findChild<QQuickItem *>(
            QStringLiteral("threadReplyList"));
        QVERIFY(list);
        QTRY_VERIFY(list->property("count").toInt() > 1);
        for (int row = 0; row < list->property("count").toInt() && !m_row; ++row) {
            QQuickItem *item = nullptr;
            QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex",
                                              Q_RETURN_ARG(QQuickItem *, item),
                                              Q_ARG(int, row)));
            if (!item)
                continue;
            if (itemByObjectName(item, QStringLiteral("messageBody")))
                m_row = item;
        }
        QVERIFY(m_row);

        QVERIFY(QMetaObject::invokeMethod(
            m_row, "openContextMenu",
            Q_ARG(QVariant, m_row->width() / 2),
            Q_ARG(QVariant, m_row->height() / 2),
            Q_ARG(QVariant, false)));
        QQuickItem *translate = nullptr;
        QTRY_VERIFY((translate = m_row->findChild<QQuickItem *>(
                         QStringLiteral("localAiTranslateMenuItem"))));
        {
            auto *model = m_row->property("timelineModel").value<QObject *>();
            const QString event = m_row->property("menuEventId").toString();
            const QString paneId = m_controller->localAiPaneIdForModel(model);
            const QString viewRoot = m_row->property("aiViewRootId").toString();
            qInfo() << "local-ai diag"
                    << "state" << ai()->availability(QStringLiteral("translation"))
                    << "pane" << paneId << "view" << viewRoot << "event" << event
                    << "room" << m_controller->currentRoomId()
                    << "inThread" << m_row->property("inThreadPanel").toBool()
                    << "model" << model << "threadModel"
                    << m_controller->thread()->model()
                    << "canRunModel" << m_controller->canRunLocalAiForModel(
                           QStringLiteral("translation"), model, event)
                    << "canRunView" << ai()->canRunForEventInView(
                           paneId, viewRoot, QStringLiteral("translation"),
                           m_controller->currentRoomId(), event);
        }
        QVERIFY(translate->isVisible());
        const QString menuEventId = m_row->property("menuEventId").toString();
        QVERIFY(!menuEventId.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(translate, "triggered"));

        QTRY_COMPARE(m_preparer->roomId, kRoomId);
        QCOMPARE(m_preparer->eventId, menuEventId);

        QQuickItem *loader = nullptr;
        QTRY_VERIFY((loader = itemByObjectName(
                         m_row, QStringLiteral("localAiResultLoader_translation"))));
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QQuickItem *loaders = itemByObjectName(
            m_row, QStringLiteral("localAiResultLoaders"));
        QVERIFY(loaders);
        QCOMPARE(loaders->property("roomId").toString(), kRoomId);
        QCOMPARE(block->property("roomId").toString(), kRoomId);
        QCOMPARE(block->property("eventId").toString(), menuEventId);
        QQuickItem *discard = nullptr;
        QTRY_VERIFY((discard = itemByObjectName(
                         block, QStringLiteral("localAiDiscard"))));
        QVERIFY(QMetaObject::invokeMethod(discard, "clicked"));
        QTRY_VERIFY(!loader->property("active").toBool());
    }
};

QTEST_MAIN(LocalAiThreadPanelQmlTest)
#include "LocalAiThreadPanelQmlTest.moc"
