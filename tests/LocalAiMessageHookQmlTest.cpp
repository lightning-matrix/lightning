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

using lightning::ai::AiController;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::SourcePreparer;

namespace {

const QString kRoomId = QStringLiteral("!room:mock.local");
const QString kEventId = QStringLiteral("$event");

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

    void loadRow(bool withPreparers, bool withTranscriptionPreparer = true)
    {
        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));
        m_controller->setCurrentRoomId(kRoomId);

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
        fixture.insert(QStringLiteral("eventId"), kEventId);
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

    void masterOffHidesTheMenuItems()
    {
        loadRow(false);
        ai()->setEnabled(false);
        openMenu();
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranscribeMenuItem"))->isVisible());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiExtractTextMenuItem"))->isVisible());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranslateMenuItem"))->isVisible());
    }

    void onlyTheRegisteredPreparerIsOffered()
    {
        loadRow(true, false);
        openMenu();
        QTRY_VERIFY(m_row->findChild<QQuickItem *>(
                        QStringLiteral("localAiTranslateMenuItem"))->isVisible());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiTranscribeMenuItem"))->isVisible());
        QVERIFY(!m_row->findChild<QQuickItem *>(
                     QStringLiteral("localAiExtractTextMenuItem"))->isVisible());
    }

    void hiddenOrCollapsedMediaHidesTranscription()
    {
        loadRow(true);
        openMenu();
        auto *transcribe = m_row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem"));
        QVERIFY(transcribe);
        QTRY_VERIFY(transcribe->isVisible());

        const QString key = m_row->property("mediaVisibilityKey").toString();
        QVERIFY(!key.isEmpty());
        m_controller->mediaVisibility()->setHidden(key, true);
        QTRY_VERIFY(m_row->property("mediaHidden").toBool());
        QTRY_VERIFY(!transcribe->isVisible());

        m_controller->mediaVisibility()->setHidden(key, false);
        QTRY_VERIFY(transcribe->isVisible());

        m_controller->settings()->setCollapseEmbeds(true);
        QTRY_VERIFY(m_row->property("collapseEmbedsSetting").toBool());
        QTRY_VERIFY(!transcribe->isVisible());
        m_controller->settings()->setCollapseEmbeds(false);
    }

    void doneResultLoadsTheBlockAndDiscardUnloadsIt()
    {
        loadRow(true);
        auto *bodyBefore = findItem(m_row, QStringLiteral("messageBody"));
        QVERIFY(bodyBefore);
        const QString original = bodyBefore->property("text").toString();

        ai()->runForEvent(QStringLiteral("translation"), kRoomId, kEventId);
        QQuickItem *loader = nullptr;
        QTRY_VERIFY((loader = findItem(m_row,
                                       QStringLiteral("localAiResultLoader_translation"))));
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QTRY_VERIFY(accessibleName(block, QStringLiteral("Accessible.name"))
                        .startsWith(QStringLiteral("Translation:")));
        QCOMPARE(bodyBefore->property("text").toString(), original);

        auto *discard = findItem(block, QStringLiteral("localAiDiscard"));
        QVERIFY(discard);
        QMetaObject::invokeMethod(discard, "clicked");
        QTRY_VERIFY(!loader->property("active").toBool());
    }

    void transcriptionSegmentsSeekAndMarkUncertain()
    {
        loadRow(true);
        ai()->runForEvent(QStringLiteral("transcription"), kRoomId, kEventId);
        QTRY_COMPARE(ai()->result(kEventId, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(int(ai()->result(kEventId, QStringLiteral("transcription"))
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

        QVERIFY(!m_controller->voicePlayback()->isCurrent(kEventId));
        QVERIFY(QMetaObject::invokeMethod(uncertainSegment, "clicked"));
        QTRY_VERIFY(m_controller->voicePlayback()->isCurrent(kEventId));
        QTRY_COMPARE(m_controller->voicePlayback()->position(), qint64(1000));
    }
};

QTEST_MAIN(LocalAiMessageHookQmlTest)
#include "LocalAiMessageHookQmlTest.moc"
