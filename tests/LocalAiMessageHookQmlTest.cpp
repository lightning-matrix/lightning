#include <QtTest/QtTest>

#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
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
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "media/MediaVisibilityStore.h"
#include "media/VoicePlaybackController.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "threads/ThreadController.h"

using lightning::ai::AiController;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::SourcePreparer;

namespace {

const QString kRoomId = QStringLiteral("!room:mock.local");

class TestPreparer final : public SourcePreparer
{
public:
    explicit TestPreparer(Capability capability)
        : m_capability(capability)
    {
    }

    bool accepts(const QString &roomId, const QString &eventId) const override
    {
        return !roomId.isEmpty() && !eventId.isEmpty();
    }

#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    bool acceptsCapturedSource() const override { return true; }

    void prepareForSource(
        const lightning::ai::SourceScope &source, const QString &roomId,
        const QString &eventId, const QVariantMap &params,
        std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        m_source = source;
        prepare(roomId, eventId, params, std::move(done));
    }

    const lightning::ai::SourceScope &source() const { return m_source; }
#endif

    void prepare(const QString &roomId, const QString &eventId,
                 const QVariantMap &params,
                 std::function<void(std::optional<JobRequest>, ErrorCode)> done) override
    {
        JobRequest request;
        request.capability = m_capability;
        request.source.accountId = QStringLiteral("@alice:mock.local");
        request.source.roomId = roomId;
        request.source.eventIds = { eventId };
        request.source.contentHash = QByteArrayLiteral("hash");
        request.payload = QByteArrayLiteral("hello");
        request.payloadInfo.insert(QStringLiteral("kind"), QStringLiteral("text"));
        request.params = QJsonObject::fromVariantMap(params);
        done(request, ErrorCode::None);
    }

private:
    Capability m_capability;
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
    lightning::ai::SourceScope m_source;
#endif
};

class FakeTimelineView : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool threadContext READ threadContext CONSTANT)
    Q_PROPERTY(QObject *timelineModel READ timelineModel CONSTANT)
    Q_PROPERTY(QString suppressRootEventId READ suppressRootEventId CONSTANT)

public:
    FakeTimelineView(bool threadContext, QObject *timelineModel,
                     const QString &rootEventId, QObject *parent = nullptr)
        : QObject(parent)
        , m_threadContext(threadContext)
        , m_timelineModel(timelineModel)
        , m_suppressRootEventId(rootEventId)
    {
    }

    bool threadContext() const { return m_threadContext; }
    QObject *timelineModel() const { return m_timelineModel; }
    QString suppressRootEventId() const { return m_suppressRootEventId; }

private:
    bool m_threadContext = false;
    QObject *m_timelineModel = nullptr;
    QString m_suppressRootEventId;
};

QQuickItem *findItem(QQuickItem *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    for (QQuickItem *child : root->childItems()) {
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

QString accessibleName(QQuickItem *item, const QString &name)
{
    return QQmlProperty::read(item, name, qmlContext(item)).toString();
}

} // namespace

class LocalAiMessageHookQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    QQuickItem *m_row = nullptr;
    QQuickWindow *m_window = nullptr;
    QString m_rowEventId = QStringLiteral("$event");
    QString m_threadRoot;
    QString m_threadRoom;
    QString m_roomId = QStringLiteral("!general:mock.local");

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
              QJsonArray{ QStringLiteral("translation"),
                          QStringLiteral("transcription") } },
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

    void loadRow(bool withPreparers, bool withTranscriptionPreparer = true,
                 bool threadView = false)
    {
        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));
        auto *mockForRow = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mockForRow);
        if (!threadView) {
            m_roomId = QStringLiteral("!general:mock.local");
            m_controller->setCurrentRoomId(m_roomId);
            QTRY_VERIFY_WITH_TIMEOUT(
                m_controller->timeline()->rowCount() > 0, 5000);
            m_rowEventId.clear();
            auto *model = m_controller->timeline();
            for (int row = 0; row < model->rowCount(); ++row) {
                const QString id =
                    model->index(row, 0).data(TimelineModel::EventIdRole).toString();
                if (!id.isEmpty() && !model->messageDetails(id).isEmpty()) {
                    m_rowEventId = id;
                    break;
                }
            }
            QVERIFY(!m_rowEventId.isEmpty());
        } else {
            m_controller->setCurrentRoomId(kRoomId);
        }

        QObject *threadModel = nullptr;
        if (threadView) {
            m_threadRoom = QStringLiteral("!general:mock.local");
            m_controller->setCurrentRoomId(m_threadRoom);
            auto *mock = m_controller->findChild<MockMatrixClient *>();
            QVERIFY(mock);
            for (const TimelineEvent &event : mock->timeline(m_threadRoom)) {
                if (!event.threadRootId.isEmpty()) {
                    m_threadRoot = event.threadRootId;
                    break;
                }
            }
            QVERIFY(!m_threadRoot.isEmpty());
            ThreadController *thread = m_controller->focusedPane()->thread();
            QVERIFY(thread);
            thread->openThread(m_threadRoom, m_threadRoot);
            QTRY_VERIFY_WITH_TIMEOUT(thread->active(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(thread->model()->rowCount() > 0, 5000);
            threadModel = thread->model();
            for (int row = 0; row < thread->model()->rowCount(); ++row) {
                const QString id = thread->model()
                                       ->index(row, 0)
                                       .data(TimelineModel::EventIdRole)
                                       .toString();
                if (!id.isEmpty()) {
                    m_rowEventId = id;
                    break;
                }
            }
            QVERIFY(!m_rowEventId.isEmpty());
        }

        ai()->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel();
        ai()->modelManager()->rescan();

        ai()->setEnabled(true);
        ai()->setCapabilityEnabled(QStringLiteral("translation"), true);
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);
        ai()->setLabsVisible(true);
        if (withPreparers) {
            ai()->registerPreparer(
                Capability::Translation,
                std::make_unique<TestPreparer>(Capability::Translation));
            if (withTranscriptionPreparer) {
                ai()->registerPreparer(
                    Capability::Transcription,
                    std::make_unique<TestPreparer>(Capability::Transcription));
            }
        }

        QVariantMap fixture;
        const auto roles = m_controller->timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            fixture.insert(QString::fromUtf8(it.value()), QVariant{});
        fixture.insert(QStringLiteral("isVirtual"), false);
        fixture.insert(QStringLiteral("isStateActivity"), false);
        fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        fixture.insert(QStringLiteral("showSenderIdentity"), true);
        fixture.insert(QStringLiteral("itemId"), QString{});
        fixture.insert(QStringLiteral("eventId"), m_rowEventId);
        fixture.insert(QStringLiteral("sender"),
                       QStringLiteral("@bob:mock.local"));
        fixture.insert(QStringLiteral("senderDisplayName"),
                       QStringLiteral("Bob"));
        fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("B"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("Original body"));
        fixture.insert(QStringLiteral("eventType"), 0);
        fixture.insert(QStringLiteral("status"), 0);
        fixture.insert(QStringLiteral("isOwn"), false);
        fixture.insert(QStringLiteral("replyToEventId"), QString{});
        fixture.insert(QStringLiteral("timestamp"),
                       QDateTime::currentDateTimeUtc());
        fixture.insert(QStringLiteral("isEncrypted"), false);
        fixture.insert(QStringLiteral("isDecrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), false);
        fixture.insert(QStringLiteral("redacted"), false);
        fixture.insert(QStringLiteral("isImage"), false);
        fixture.insert(QStringLiteral("isFile"), false);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("mxc://mock/voice"));
        fixture.insert(QStringLiteral("reactions"), QVariantList{});

        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        m_engine->rootContext()->setContextProperty(QStringLiteral("model"), fixture);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("MessageDelegate"));
        const auto objects = m_engine->rootObjects();
        QVERIFY(!objects.isEmpty());
        m_row = qobject_cast<QQuickItem *>(objects.first());
        QVERIFY(m_row);
        if (threadView && threadModel) {
            auto *view = new FakeTimelineView(true, threadModel, m_threadRoot, m_row);
            m_row->setProperty("timelineView",
                               QVariant::fromValue(static_cast<QObject *>(view)));
        } else if (!threadView) {
            auto *view = new FakeTimelineView(false, m_controller->timeline(),
                                              QString(), m_row);
            m_row->setProperty("timelineView",
                               QVariant::fromValue(static_cast<QObject *>(view)));
        }
        m_row->setWidth(640);
        m_window = new QQuickWindow;
        m_row->setParentItem(m_window->contentItem());
        m_window->resize(640, 360);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QCoreApplication::processEvents();
    }

    void openMenu()
    {
        QTest::mouseClick(m_window, Qt::RightButton, Qt::NoModifier,
                          QPoint(320, qMax(8, qRound(m_row->height() / 2))));
        QTRY_VERIFY(m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranslateMenuItem")));
    }

    void openContextMenu()
    {
        QVERIFY(m_row);
        QVERIFY(QMetaObject::invokeMethod(
            m_row, "openContextMenu",
            Q_ARG(QVariant, 10.0), Q_ARG(QVariant, 10.0),
            Q_ARG(QVariant, true)));
        QTRY_VERIFY_WITH_TIMEOUT(
            m_row->findChild<QQuickItem *>(
                QStringLiteral("localAiTranslateMenuItem")),
            3000);
    }

    void enableOnlyTranslation()
    {
        // The controller starts with both caps on in loadRow; turn transcription
        // off so only the translation entry can be offered.
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), false);
        QTest::qWait(20);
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
        delete m_window;
        m_window = nullptr;
        m_engine.reset();
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void roomMenuUsesTheCapturedModel()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        loadRow(true, true, false);
        QVERIFY(m_row);
        QVERIFY(!m_controller->accountSwitching());
        QCOMPARE(ai()->availability(QStringLiteral("transcription")),
                 QStringLiteral("ready"));
        QVERIFY(ai()->canRunInView(QStringLiteral("transcription"), m_roomId,
                                   m_rowEventId, QString()));
        QCOMPARE(m_controller->focusedPane()->roomId(), m_roomId);
        QVERIFY(m_controller->focusedPane()->timeline()
                == m_controller->timeline());
        QVERIFY(m_controller->canRunLocalAiForModel(
            QStringLiteral("transcription"), m_controller->timeline(),
            m_rowEventId));
        openContextMenu();
        QQuickItem *item = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem"));
        QVERIFY(item);
        QTRY_VERIFY_WITH_TIMEOUT(item->property("offered").toBool(), 3000);

        const QString paneId = m_controller->focusedPane()->paneId();
        QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
        QTRY_COMPARE_WITH_TIMEOUT(
            ai()->resultForPane(paneId, m_rowEventId,
                                QStringLiteral("transcription"), QString())
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("done"), 20000);
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void menuHidesAnEventOutsideTheCapturedModel()
    {
        loadRow(false, false);
        QVERIFY(m_row);
        auto *detached = new TimelineModel(m_row);
        detached->setRoomId(m_roomId);
        auto *view = new FakeTimelineView(false, detached, QString(), m_row);
        m_row->setProperty("timelineView",
                           QVariant::fromValue(static_cast<QObject *>(view)));
        openContextMenu();
        QQuickItem *item = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem"));
        QVERIFY(item);
        QTest::qWait(100);
        QVERIFY(!item->property("offered").toBool());
    }

    void threadReplyMenuUsesTheCapturedView()
    {
#ifdef LIGHTNING_AI_SOURCE_SCOPED_PREPARERS
        loadRow(true, true, true);
        QVERIFY(m_row);
        openContextMenu();
        QQuickItem *item = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem"));
        QVERIFY(item);
        QTRY_VERIFY_WITH_TIMEOUT(item->property("offered").toBool(), 3000);

        QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
        QTRY_COMPARE_WITH_TIMEOUT(
            ai()->resultForView(m_rowEventId, QStringLiteral("transcription"),
                                m_threadRoot)
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("done"), 20000);
        QCOMPARE(ai()->resultForPane(
                     m_controller->focusedPane()->paneId(), m_rowEventId,
                     QStringLiteral("transcription"), QString())
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("none"));
#else
        QSKIP("captured-source preparer API is not on this tree");
#endif
    }

    void masterOffHidesTheMenuItems()
    {
        loadRow(false);
        ai()->setEnabled(false);
        openMenu();
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranscribeMenuItem"))->property("offered").toBool());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiExtractTextMenuItem"))->property("offered").toBool());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranslateMenuItem"))->property("offered").toBool());
    }

    void onlyTheRegisteredPreparerIsOffered()
    {
        loadRow(true, false);
        openMenu();
        QTRY_VERIFY(m_row->findChild<QQuickItem *>(
                        QStringLiteral("localAiTranslateMenuItem"))->property("offered").toBool());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranscribeMenuItem"))->property("offered").toBool());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiExtractTextMenuItem"))->property("offered").toBool());
    }

    void hiddenOrCollapsedMediaHidesTranscription()
    {
        loadRow(true);
        openMenu();
        auto *transcribe = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem"));
        QVERIFY(transcribe);
        QTRY_VERIFY(transcribe->property("offered").toBool());

        const QString key = m_row->property("mediaVisibilityKey").toString();
        QVERIFY(!key.isEmpty());
        m_controller->mediaVisibility()->setHidden(key, true);
        QTRY_VERIFY(m_row->property("mediaHidden").toBool());
        QTRY_VERIFY(!transcribe->property("offered").toBool());

        m_controller->mediaVisibility()->setHidden(key, false);
        QTRY_VERIFY(transcribe->property("offered").toBool());

        m_controller->settings()->setCollapseEmbeds(true);
        QTRY_VERIFY(m_row->property("collapseEmbedsSetting").toBool());
        QTRY_VERIFY(!transcribe->property("offered").toBool());
        m_controller->settings()->setCollapseEmbeds(false);
    }

    void doneResultLoadsTheBlockAndDiscardUnloadsIt()
    {
        loadRow(true);
        auto *bodyBefore = findItem(m_row, QStringLiteral("messageBody"));
        QVERIFY(bodyBefore);
        const QString original = bodyBefore->property("text").toString();

        openContextMenu();
        auto *action = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranslateMenuItem"));
        QVERIFY(action);
        QTRY_VERIFY(action->property("offered").toBool());
        QVERIFY(QMetaObject::invokeMethod(action, "triggered"));
        QQuickItem *loader = nullptr;
        QTRY_VERIFY((loader = findItem(m_row,
                                       QStringLiteral("localAiResultLoader_translation"))));
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QTRY_VERIFY(accessibleName(block, QStringLiteral("Accessible.name"))
                        .startsWith(QStringLiteral("Translation:")));
        QCOMPARE(bodyBefore->property("text").toString(), original);
        const auto top = [this](QQuickItem *item) {
            return item->mapToItem(m_row, QPointF(0, 0)).y();
        };
        QTRY_VERIFY(block->height() > 20);
        QTRY_VERIFY2(top(block) >= top(bodyBefore) + bodyBefore->height(),
                     "the result is drawn over the message");
        QTRY_VERIFY2(top(block) + block->height() <= m_row->implicitHeight() + 1,
                     "the row does not make room for the result");

        auto *discard = findItem(block, QStringLiteral("localAiDiscard"));
        QVERIFY(discard);
        QMetaObject::invokeMethod(discard, "clicked");
        QTRY_VERIFY(!loader->property("active").toBool());
    }

    void transcriptionSegmentsSeekAndMarkUncertain()
    {
        loadRow(true);
        ai()->runForEvent(QStringLiteral("transcription"), m_roomId, m_rowEventId);
        QTRY_COMPARE(ai()->result(m_rowEventId, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(int(ai()->result(m_rowEventId, QStringLiteral("transcription"))
                     .value(QStringLiteral("segments")).toList().size()), 2);
        QQuickItem *loader = nullptr;
        QTRY_VERIFY((loader = findItem(m_row,
                                       QStringLiteral("localAiResultLoader_transcription"))));
        QQuickItem *block = nullptr;
        QTRY_VERIFY((loader->property("item").value<QQuickItem *>()));
        block = loader->property("item").value<QQuickItem *>();

        QTRY_COMPARE(block->property("state").toMap()
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        auto *repeater = block->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
        const auto segmentAt = [repeater](int index) -> QQuickItem * {
            QQmlExpression expression(qmlContext(repeater), repeater,
                                      QStringLiteral("itemAt(%1)").arg(index));
            return expression.evaluate().value<QQuickItem *>();
        };
        QQuickItem *firstSegment = nullptr;
        QQuickItem *uncertainSegment = nullptr;
        QTRY_VERIFY((firstSegment = segmentAt(0))
                    && (uncertainSegment = segmentAt(1)));
        QVERIFY(firstSegment != uncertainSegment);
        QCOMPARE(firstSegment->objectName(), QStringLiteral("localAiSegment_0"));
        QCOMPARE(uncertainSegment->objectName(), QStringLiteral("localAiSegment_1"));
        QCOMPARE(accessibleName(firstSegment, QStringLiteral("Accessible.description")),
                 QString());
        QCOMPARE(accessibleName(uncertainSegment, QStringLiteral("Accessible.description")),
                 QStringLiteral("Uncertain"));
        const QFont uncertainFont = uncertainSegment->property("font").value<QFont>();
        const QFont plainFont = firstSegment->property("font").value<QFont>();
        QVERIFY(uncertainFont.italic());
        QVERIFY(!plainFont.italic());
        QVERIFY(uncertainSegment->property("_ink").value<QColor>()
                != firstSegment->property("_ink").value<QColor>());

        QVERIFY(!m_controller->voicePlayback()->isCurrent(m_rowEventId));
        QVERIFY(QMetaObject::invokeMethod(uncertainSegment, "clicked"));
        QTRY_VERIFY(m_controller->voicePlayback()->isCurrent(m_rowEventId));
        QTRY_COMPARE(m_controller->voicePlayback()->position(), qint64(1000));
    }
};

QTEST_MAIN(LocalAiMessageHookQmlTest)
#include "LocalAiMessageHookQmlTest.moc"
