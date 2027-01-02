#include <QtTest/QtTest>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>

#include <memory>

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "ai/AiSettings.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "i18n/LocalizationManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"

using lightning::ai::AiController;

namespace {

const QString kRoomId = QStringLiteral("!general:mock.local");
const QString kTextEvent = QStringLiteral("$text");
const QString kOriginal = QStringLiteral("Hello world");

const char *kTimelineScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 640
    height: 720
    visible: true
    Flickable {
        anchors.fill: parent
        contentHeight: column.implicitHeight
        Column {
            id: column
            width: parent.width
            Repeater {
                objectName: "translationRows"
                model: app.timeline
                delegate: MessageDelegate { width: column.width }
            }
        }
    }
}
)QML";

class FakeLocalization final : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE QString endonymOf(const QString &code) const
    {
        return LocalizationManager::endonym(code);
    }
    Q_INVOKABLE QString englishNameOf(const QString &code) const
    {
        return LocalizationManager::englishName(code);
    }
};

class FakeAi final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    int revision() const { return m_revision; }

    void setResult(const QString &state, const QString &text,
                   const QString &language, const QVariantMap &params,
                   quint64 jobId)
    {
        m_result = QVariantMap{
            { QStringLiteral("state"), state },
            { QStringLiteral("text"), text },
            { QStringLiteral("language"), language },
            { QStringLiteral("params"), params },
            { QStringLiteral("jobId"), QVariant::fromValue(jobId) },
            { QStringLiteral("progress"), 0.0 },
            { QStringLiteral("engineLabel"), QStringLiteral("mock 1.0.0") },
            { QStringLiteral("segments"), QVariantList{} },
        };
        ++m_revision;
        Q_EMIT revisionChanged();
    }

    QVariantMap resultMap() const { return m_result; }

    Q_INVOKABLE QVariantMap resultForPane(const QString &, const QString &,
                                          const QString &, const QString &) const
    {
        return m_result;
    }
    Q_INVOKABLE QVariantMap result(const QString &, const QString &) const
    {
        return m_result;
    }
    Q_INVOKABLE QVariantList engines(const QString &) const
    {
        return {QVariantMap{{QStringLiteral("id"), QStringLiteral("mock")}}};
    }
    Q_INVOKABLE bool capabilityEnabled(const QString &) const { return true; }
    Q_INVOKABLE QVariantList models(const QString &) const
    {
        if (m_routes.isEmpty())
            return {};
        return {QVariantMap{
            {QStringLiteral("id"), QStringLiteral("en-de")},
            {QStringLiteral("state"), QStringLiteral("installed")},
            {QStringLiteral("compatibility"), QStringLiteral("ok")},
            {QStringLiteral("pairs"), QVariantList{
                QVariantMap{{QStringLiteral("source"), QStringLiteral("en")},
                            {QStringLiteral("target"), QStringLiteral("de")}}
            }}
        }};
    }
    Q_INVOKABLE QStringList selectedModels(const QString &) const { return {}; }
    Q_INVOKABLE QVariantMap importStatus(const QString &) const { return {}; }
    Q_INVOKABLE QString pendingModel(const QString &) const { return {}; }
    Q_INVOKABLE QString languageName(const QString &code, const QString &) const
    {
        return LocalizationManager::englishName(code);
    }
    Q_INVOKABLE QVariantMap translationRoutes() const { return m_routes; }
    Q_INVOKABLE QString translationTarget() const { return m_target; }
    Q_INVOKABLE void setTranslationTarget(const QString &target)
    {
        m_target = target;
        ++m_revision;
        Q_EMIT revisionChanged();
        Q_EMIT settingsChanged();
    }
    Q_INVOKABLE quint64 runForEventInView(const QString &paneId,
                                         const QString &viewRootId,
                                         const QString &capability,
                                         const QString &roomId,
                                         const QString &eventId,
                                         const QVariantMap &params)
    {
        Q_UNUSED(capability);
        ++runCount;
        lastPane = paneId;
        lastView = viewRootId;
        lastRoom = roomId;
        lastEvent = eventId;
        lastParams = params;
        const QString source = params.value(QStringLiteral("source")).toString();
        const QString target = params.value(QStringLiteral("target")).toString();
        setResult(QStringLiteral("done"),
                  QStringLiteral("[%1] %2").arg(target, kOriginal), target,
                  QVariantMap{ { QStringLiteral("source"), source },
                               { QStringLiteral("target"), target } },
                  nextJobId++);
        return nextJobId - 1;
    }
    Q_INVOKABLE quint64 runForEvent(const QString &capability,
                                    const QString &roomId,
                                    const QString &eventId,
                                    const QVariantMap &params)
    {
        return runForEventInView(QString(), QString(), capability, roomId,
                                 eventId, params);
    }
    Q_INVOKABLE void discardForPane(const QString &, const QString &,
                                    const QString &, const QString &) {}
    Q_INVOKABLE void retryForPane(const QString &, const QString &,
                                  const QString &, const QString &) {}
    Q_INVOKABLE void cancel(quint64) {}

    QVariantMap m_routes;
    QString m_target;
    QVariantMap m_result;
    int m_revision = 0;
    int runCount = 0;
    quint64 nextJobId = 42;
    QString lastPane;
    QString lastView;
    QString lastRoom;
    QString lastEvent;
    QVariantMap lastParams;

Q_SIGNALS:
    void revisionChanged();
    void settingsChanged();
};

class FakeApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *ai READ ai CONSTANT)
    Q_PROPERTY(QObject *localization READ localization CONSTANT)
    Q_PROPERTY(QObject *voicePlayback READ voicePlayback CONSTANT)

public:
    explicit FakeApp(QObject *ai, QObject *localization, QObject *parent = nullptr)
        : QObject(parent), m_ai(ai), m_localization(localization)
    {
    }

    QObject *ai() const { return m_ai; }
    QObject *localization() const { return m_localization; }
    QObject *voicePlayback() const { return nullptr; }

private:
    QObject *m_ai;
    QObject *m_localization;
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

int comboIndexOfValue(QQuickItem *combo, const QString &value)
{
    int index = -1;
    const bool ok = QMetaObject::invokeMethod(
        combo, "indexOfValue", Q_RETURN_ARG(int, index),
        Q_ARG(QVariant, value));
    return ok ? index : -1;
}

QString comboValueAt(QQuickItem *combo, int index)
{
    QVariant value;
    const bool ok = QMetaObject::invokeMethod(
        combo, "valueAt", Q_RETURN_ARG(QVariant, value), Q_ARG(int, index));
    return ok ? value.toString() : QString();
}

bool comboOffers(QQuickItem *combo, const QString &value)
{
    const int count = combo->property("count").toInt();
    for (int i = 0; i < count; ++i) {
        if (comboValueAt(combo, i) == value)
            return true;
    }
    return false;
}

bool activateCombo(QQuickItem *combo, const QString &value)
{
    const int index = comboIndexOfValue(combo, value);
    if (index < 0) {
        qWarning() << "combo" << combo->objectName() << "count"
                   << combo->property("count").toInt() << "has no value" << value;
        return false;
    }
    combo->setProperty("currentIndex", index);
    return QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, index));
}

QQuickItem *itemAt(QObject *repeater, int index)
{
    QQmlExpression expression(qmlContext(repeater), repeater,
                              QStringLiteral("itemAt(%1)").arg(index));
    return expression.evaluate().value<QQuickItem *>();
}

} // namespace

class LocalAiTranslationQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<FakeAi> m_fakeAi;
    std::unique_ptr<FakeLocalization> m_fakeLocalization;
    std::unique_ptr<FakeApp> m_fakeApp;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QObject> m_sceneOwner;
    std::unique_ptr<QQuickWindow> m_window;
    QQuickItem *m_root = nullptr;
    AiController *m_ai = nullptr;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeRealModel(const QString &id,
                        const QList<QPair<QString, QString>> &pairs)
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/") + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonArray languagePairs;
        QStringList languages;
        for (const auto &pair : pairs) {
            languagePairs.append(QJsonArray{ pair.first, pair.second });
            if (!languages.contains(pair.first))
                languages.append(pair.first);
            if (!languages.contains(pair.second))
                languages.append(pair.second);
        }
        QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), id },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("translation") } },
            { QStringLiteral("languages"),
              QJsonArray::fromStringList(languages) },
            { QStringLiteral("languagePairs"), languagePairs },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                         QStringLiteral("model.bin") },
                                       { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void loginController()
    {
        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));
        m_controller->setCurrentRoomId(kRoomId);

        m_ai = qobject_cast<AiController *>(m_controller->ai());
        QVERIFY(m_ai);
        m_ai->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeRealModel(QStringLiteral("en-de"),
                       { { QStringLiteral("en"), QStringLiteral("de") } });
        writeRealModel(QStringLiteral("en-fr"),
                       { { QStringLiteral("en"), QStringLiteral("fr") } });
        writeRealModel(QStringLiteral("de-en"),
                       { { QStringLiteral("de"), QStringLiteral("en") } });
        m_ai->modelManager()->rescan();
        m_ai->setEnabled(true);
        m_ai->setCapabilityEnabled(QStringLiteral("translation"), true);
        m_ai->setLabsVisible(true);
        m_ai->settings()->setTranslationTarget(QStringLiteral("de"));
    }

    void appendTextRow()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        TimelineEvent event;
        event.eventId = kTextEvent;
        event.sender = QStringLiteral("@bob:mock.local");
        event.senderDisplayName = QStringLiteral("Bob");
        event.body = kOriginal;
        event.type = TimelineEvent::TextMessage;
        event.status = TimelineEvent::Sent;
        event.timestamp = QDateTime::currentDateTimeUtc();
        mock->appendEventForTest(kRoomId, event);
        QTRY_VERIFY([&] {
            const auto *model = m_controller->timeline();
            for (int row = 0; row < model->rowCount(); ++row) {
                if (model->eventIdAt(row) == kTextEvent)
                    return true;
            }
            return false;
        }());
    }

    void loadTimelineScene()
    {
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kTimelineScene),
                          QUrl(QStringLiteral("qrc:/translationTimeline.qml")));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        m_sceneOwner.reset(component.create());
        QVERIFY(m_sceneOwner);
        auto *window = qobject_cast<QQuickWindow *>(m_sceneOwner.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        m_root = window->contentItem();
        QCoreApplication::processEvents();
        QTRY_VERIFY(findItem(m_root, QStringLiteral("translationRows")));
    }

    QQuickItem *rowForEvent()
    {
        if (!m_root)
            return nullptr;
        auto *repeater = findItem(m_root, QStringLiteral("translationRows"));
        if (!repeater)
            return nullptr;
        const auto *model = m_controller->timeline();
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->eventIdAt(row) == kTextEvent)
                return itemAt(repeater, row);
        }
        return nullptr;
    }

    QString modelBody()
    {
        const auto *model = m_controller->timeline();
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->eventIdAt(row) == kTextEvent) {
                return model->data(model->index(row, 0),
                                   TimelineModel::BodyRole).toString();
            }
        }
        return QString();
    }

    QVariantMap realResult() const
    {
        return m_ai->result(kTextEvent, QStringLiteral("translation"));
    }

    void translateFromMenu(QQuickItem *row)
    {
        QVERIFY(row);
        QVERIFY(QMetaObject::invokeMethod(
            row, "openContextMenu",
            Q_ARG(QVariant, row->width() / 2),
            Q_ARG(QVariant, qMax<qreal>(8, row->height() / 2)),
            Q_ARG(QVariant, false)));
        auto *item = row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranslateMenuItem"));
        QVERIFY(item);
        QTRY_VERIFY(item->property("offered").toBool());
        QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
        QTRY_COMPARE_WITH_TIMEOUT(realResult().value(QStringLiteral("state"))
                                       .toString(),
                                  QStringLiteral("done"), 20000);
    }

    void loadBlockScene(const QVariantMap &routes, const QString &target)
    {
        m_fakeAi = std::make_unique<FakeAi>();
        m_fakeAi->m_routes = routes;
        m_fakeAi->m_target = target;
        m_fakeLocalization = std::make_unique<FakeLocalization>();
        m_fakeApp = std::make_unique<FakeApp>(m_fakeAi.get(),
                                              m_fakeLocalization.get());
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_fakeApp.get());
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("LocalAiResultBlock"));
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_root = qobject_cast<QQuickItem *>(m_engine->rootObjects().first());
        QVERIFY(m_root);
        m_root->setProperty("roomId", kRoomId);
        m_root->setProperty("eventId", kTextEvent);
        m_root->setProperty("capability", QStringLiteral("translation"));
        m_root->setProperty("paneId", QStringLiteral("pane1"));
        m_root->setProperty("viewRootId", QStringLiteral("$root"));
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(520, 480);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(520, 480));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        QCoreApplication::processEvents();
    }

    void loadOptionsScene(const QVariantMap &routes, const QString &target)
    {
        m_fakeAi = std::make_unique<FakeAi>();
        m_fakeAi->m_routes = routes;
        m_fakeAi->m_target = target;
        m_fakeLocalization = std::make_unique<FakeLocalization>();
        m_fakeApp = std::make_unique<FakeApp>(m_fakeAi.get(),
                                              m_fakeLocalization.get());
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_fakeApp.get());
        m_engine->loadData(R"QML(
import QtQuick
import MatrixClient
LocalAiCapabilityCard { capability: "translation" }
)QML");
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_root = qobject_cast<QQuickItem *>(m_engine->rootObjects().first());
        QVERIFY(m_root);
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(520, 480);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(520, 480));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        QCoreApplication::processEvents();
    }

    QVariantMap fakeRoutes()
    {
        return {
            { QStringLiteral("en"), QStringList{ QStringLiteral("ar"),
                                                  QStringLiteral("de"),
                                                  QStringLiteral("fr") } },
            { QStringLiteral("de"), QStringList{ QStringLiteral("ar"),
                                                  QStringLiteral("en"),
                                                  QStringLiteral("fr") } },
        };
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
        m_root = nullptr;
        m_ai = nullptr;
        m_sceneOwner.reset();
        m_window.reset();
        m_engine.reset();
        m_fakeApp.reset();
        m_fakeLocalization.reset();
        m_fakeAi.reset();
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void resultBarLabelPickersAndRerun()
    {
        loadBlockScene(fakeRoutes(), QStringLiteral("de"));
        m_fakeAi->setResult(
            QStringLiteral("done"),
            QStringLiteral("[de] %1").arg(kOriginal), QStringLiteral("de"),
            QVariantMap{ { QStringLiteral("source"), QStringLiteral("en") },
                         { QStringLiteral("target"), QStringLiteral("de") } },
            41);

        auto *label = findItem(m_root, QStringLiteral("translationLabel"));
        QVERIFY(label);
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("English")));
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("Deutsch")));
        QVERIFY(label->property("text").toString()
                    .contains(QStringLiteral("on this device")));
        QVERIFY(label->property("text").toString()
                    .contains(QStringLiteral("may be inaccurate")));

        auto *sourceCombo = findItem(m_root,
                                     QStringLiteral("translationSourceCombo"));
        auto *targetCombo = findItem(m_root,
                                     QStringLiteral("translationTargetCombo"));
        QVERIFY(sourceCombo);
        QVERIFY(targetCombo);
        QCOMPARE(sourceCombo->property("currentValue").toString(),
                 QStringLiteral("en"));
        QCOMPARE(targetCombo->property("currentValue").toString(),
                 QStringLiteral("de"));
        QVERIFY(sourceCombo->property("activeFocusOnTab").toBool());
        QVERIFY(targetCombo->property("activeFocusOnTab").toBool());

        targetCombo->forceActiveFocus();
        QTRY_VERIFY(targetCombo->hasActiveFocus());
        QVERIFY(activateCombo(targetCombo, QStringLiteral("fr")));

        QCOMPARE(m_fakeAi->runCount, 1);
        QCOMPARE(m_fakeAi->lastPane, QStringLiteral("pane1"));
        QCOMPARE(m_fakeAi->lastView, QStringLiteral("$root"));
        QCOMPARE(m_fakeAi->lastRoom, kRoomId);
        QCOMPARE(m_fakeAi->lastEvent, kTextEvent);
        QCOMPARE(m_fakeAi->lastParams.value(QStringLiteral("source")).toString(),
                 QStringLiteral("en"));
        QCOMPARE(m_fakeAi->lastParams.value(QStringLiteral("target")).toString(),
                 QStringLiteral("fr"));
        QCOMPARE(m_fakeAi->resultMap().value(QStringLiteral("jobId")).toULongLong(),
                 quint64(42));
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("Français")));
        QCOMPARE(findItem(m_root, QStringLiteral("translationTargetCombo")),
                 targetCombo);
        QVERIFY(targetCombo->hasActiveFocus());

        // de -> fr is reachable through the en pivot with these models.
        QVERIFY(activateCombo(sourceCombo, QStringLiteral("de")));
        QCOMPARE(m_fakeAi->lastParams.value(QStringLiteral("source")).toString(),
                 QStringLiteral("de"));
        const QString pivotedTarget =
            m_fakeAi->lastParams.value(QStringLiteral("target")).toString();
        QCOMPARE(pivotedTarget, QStringLiteral("ar"));
        QVERIFY(comboOffers(targetCombo, QStringLiteral("fr")));
        QVERIFY(!comboOffers(targetCombo, QStringLiteral("de")));
    }

    void arabicTargetLaysTheResultOutRightToLeft()
    {
        loadBlockScene(fakeRoutes(), QStringLiteral("ar"));
        m_fakeAi->setResult(
            QStringLiteral("done"),
            QStringLiteral("[ar] %1").arg(kOriginal), QStringLiteral("ar"),
            QVariantMap{ { QStringLiteral("source"), QStringLiteral("en") },
                         { QStringLiteral("target"), QStringLiteral("ar") } },
            7);

        auto *text = findItem(m_root, QStringLiteral("localAiResultText"));
        QVERIFY(text);
        QTRY_COMPARE(text->property("horizontalAlignment").toInt(), 2);
        auto *bar = findItem(m_root, QStringLiteral("translationResultBar"));
        QVERIFY(bar);
        QVERIFY(bar->property("targetRightToLeft").toBool());

        m_fakeAi->setResult(
            QStringLiteral("done"),
            QStringLiteral("[de] %1").arg(kOriginal), QStringLiteral("de"),
            QVariantMap{ { QStringLiteral("source"), QStringLiteral("en") },
                         { QStringLiteral("target"), QStringLiteral("de") } },
            8);
        QTRY_COMPARE(text->property("horizontalAlignment").toInt(), 1);
        QVERIFY(!bar->property("targetRightToLeft").toBool());
    }

    void showOriginalOnlyHidesOnlyTheTranslationText()
    {
        loadBlockScene(fakeRoutes(), QStringLiteral("de"));
        m_fakeAi->setResult(
            QStringLiteral("done"),
            QStringLiteral("[de] %1").arg(kOriginal), QStringLiteral("de"),
            QVariantMap{ { QStringLiteral("source"), QStringLiteral("en") },
                         { QStringLiteral("target"), QStringLiteral("de") } },
            9);

        auto *heading = findItem(m_root, QStringLiteral("localAiEngineLabel"));
        QVERIFY(heading);
        QVERIFY(QMetaObject::invokeMethod(heading, "click"));
        auto *text = findItem(m_root, QStringLiteral("localAiResultText"));
        auto *toggle = findItem(m_root,
                                QStringLiteral("translationShowOriginalOnly"));
        QVERIFY(text);
        QVERIFY(toggle);
        QTRY_VERIFY(text->isVisible());

        QVERIFY(QMetaObject::invokeMethod(toggle, "click"));
        QTRY_VERIFY(!text->isVisible());
        QVERIFY(toggle->property("checked").toBool());
        QVERIFY(findItem(m_root, QStringLiteral("translationLabel"))->isVisible());

        QVERIFY(QMetaObject::invokeMethod(toggle, "click"));
        QTRY_VERIFY(text->isVisible());
        QVERIFY(!toggle->property("checked").toBool());

        QVERIFY(QMetaObject::invokeMethod(toggle, "click"));
        QTRY_VERIFY(!text->isVisible());
        m_root->setProperty("eventId", QStringLiteral("$other"));
        QTRY_VERIFY(text->isVisible());
        QVERIFY(!toggle->property("checked").toBool());
    }

    void pickerUsesTheInstalledRoutePlanner()
    {
        loginController();
        writeRealModel(QStringLiteral("two-directions"),
                       { { QStringLiteral("it"), QStringLiteral("en") },
                         { QStringLiteral("en"), QStringLiteral("es") } });
        m_ai->modelManager()->rescan();
        const auto routes = m_ai->translationRoutes();
        const auto targets = routes.value(QStringLiteral("it")).toStringList();
        QVERIFY(targets.contains(QStringLiteral("en")));
        QVERIFY(targets.contains(QStringLiteral("fr")));
        QVERIFY(!targets.contains(QStringLiteral("es")));
    }

    void optionsPersistTheDefaultTarget()
    {
        loadOptionsScene(fakeRoutes(), QStringLiteral(""));
        auto *combo = findItem(m_root,
                               QStringLiteral("translationDefaultTargetCombo"));
        QVERIFY(combo);
        QTRY_VERIFY(comboOffers(combo, QStringLiteral("de")));
        QCOMPARE(comboValueAt(combo, 0), QString());
        QCOMPARE(combo->property("currentValue").toString(), QString());

        QVERIFY(activateCombo(combo, QStringLiteral("fr")));
        QCOMPARE(m_fakeAi->m_target, QStringLiteral("fr"));
        QCOMPARE(combo->property("currentValue").toString(),
                 QStringLiteral("fr"));

        QVERIFY(activateCombo(combo, QString()));
        QCOMPARE(m_fakeAi->m_target, QString());
    }

    void emptyCatalogClaimsNoReadyTranslation()
    {
        loadOptionsScene(QVariantMap{}, QStringLiteral("de"));
        auto *hint = findItem(m_root,
                              QStringLiteral("translationNoModelLabel"));
        QVERIFY(hint);
        QTRY_VERIFY(hint->isVisible());
        QVERIFY(hint->property("text").toString()
                    .contains(QStringLiteral("No translation model is installed")));
        auto *combo = findItem(m_root,
                               QStringLiteral("translationDefaultTargetCombo"));
        QVERIFY(combo);
        QVERIFY(!combo->isVisible());
        auto *import = findItem(m_root, QStringLiteral("localAiImport_translation"));
        QVERIFY(import && import->isVisible() && import->isEnabled());
    }

    void translatingKeepsTheOriginalAndPickerRerunUsesANewJob()
    {
        loginController();
        appendTextRow();
        loadTimelineScene();
        auto *row = rowForEvent();
        QVERIFY(row);
        translateFromMenu(row);

        QCOMPARE(realResult().value(QStringLiteral("text")).toString(),
                 QStringLiteral("[de] %1").arg(kOriginal));
        QCOMPARE(modelBody(), kOriginal);
        const quint64 firstJob =
            realResult().value(QStringLiteral("jobId")).toULongLong();
        QVERIFY(firstJob != 0);

        auto *heading = findItem(row, QStringLiteral("localAiEngineLabel"));
        QVERIFY(heading);
        QVERIFY(QMetaObject::invokeMethod(heading, "click"));
        auto *label = findItem(row, QStringLiteral("translationLabel"));
        QVERIFY(label);
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("Deutsch")));

        auto *body = findItem(row, QStringLiteral("messageBody"));
        QVERIFY(body);
        QVERIFY(body->property("text").toString().contains(kOriginal));
        QVERIFY(body->isVisible());

        auto *targetCombo = findItem(row,
                                     QStringLiteral("translationTargetCombo"));
        QVERIFY(targetCombo);
        targetCombo->forceActiveFocus();
        QTRY_VERIFY(targetCombo->hasActiveFocus());
        QVERIFY(activateCombo(targetCombo, QStringLiteral("fr")));

        QTRY_COMPARE_WITH_TIMEOUT(realResult().value(QStringLiteral("text"))
                                       .toString(),
                                  QStringLiteral("[fr] %1").arg(kOriginal),
                                  20000);
        QVERIFY(realResult().value(QStringLiteral("jobId")).toULongLong()
                != firstJob);
        QCOMPARE(findItem(row, QStringLiteral("translationTargetCombo")),
                 targetCombo);
        QVERIFY(targetCombo->hasActiveFocus());
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("Français")));
        QCOMPARE(modelBody(), kOriginal);

        auto *text = findItem(row, QStringLiteral("localAiResultText"));
        auto *toggle = findItem(row,
                                QStringLiteral("translationShowOriginalOnly"));
        QVERIFY(text);
        QVERIFY(toggle);
        QVERIFY(QMetaObject::invokeMethod(toggle, "click"));
        QTRY_VERIFY(!text->isVisible());
        QVERIFY(body->isVisible());
        QVERIFY(body->property("text").toString().contains(kOriginal));
    }

    void editingTheSourceWithdrawsTheTranslationClaim()
    {
        loginController();
        appendTextRow();
        loadTimelineScene();
        auto *row = rowForEvent();
        QVERIFY(row);
        translateFromMenu(row);
        QCOMPARE(realResult().value(QStringLiteral("text")).toString(),
                 QStringLiteral("[de] %1").arg(kOriginal));

        auto *label = findItem(row, QStringLiteral("translationLabel"));
        QVERIFY(label);
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("Translated from")));

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->editMessage(kRoomId, kTextEvent, QStringLiteral("Edited body"));

        QTRY_COMPARE_WITH_TIMEOUT(realResult().value(QStringLiteral("state"))
                                       .toString(),
                                  QStringLiteral("failed"), 20000);
        QCOMPARE(realResult().value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
        QVERIFY(!label->property("text").toString()
                     .contains(QStringLiteral("Translated from")));
        auto *text = findItem(row, QStringLiteral("localAiResultText"));
        QVERIFY(!text || !text->isVisible()
                || text->property("text").toString().isEmpty());
        QCOMPARE(modelBody(), QStringLiteral("Edited body"));
    }
};

QTEST_MAIN(LocalAiTranslationQmlTest)
#include "LocalAiTranslationQmlTest.moc"
