#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QRegularExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "ai/AiController.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"

namespace {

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

const char *kLabsScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1200
    height: 900
    visible: true
    color: AppTheme.background
    SettingsScreen { anchors.fill: parent; section: "labs" }
}
)QML";

} // namespace

class LocalAiSettingsQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    QTemporaryDir m_emptyRuntimeDir;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_owner;
    QQuickWindow *m_window = nullptr;
    QQuickItem *m_root = nullptr;

    void load()
    {
        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));

        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kLabsScene),
                          QUrl(QStringLiteral("qrc:/localaisettings.qml")));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        m_owner.reset(component.create());
        QVERIFY(m_owner);
        m_window = qobject_cast<QQuickWindow *>(m_owner.get());
        QVERIFY(m_window);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        m_root = m_window->contentItem();
        QTRY_VERIFY(findItem(m_root, QStringLiteral("localAiMasterSwitch")));
    }

    QQuickItem *item(const QString &name) const { return findItem(m_root, name); }

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeModel(const QString &id, const QString &capability)
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/") + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();
        QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), id },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ capability } },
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

    lightning::ai::AiController *ai() const
    {
        return qobject_cast<lightning::ai::AiController *>(m_controller->ai());
    }

    void setMasterOn()
    {
        auto *master = item(QStringLiteral("localAiMasterSwitch"));
        QVERIFY(master);
        QTRY_VERIFY(master->isVisible());
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier,
                          master->mapToScene(
                              QPointF(master->width() / 2, master->height() / 2))
                              .toPoint());
        QTRY_VERIFY(ai() && ai()->enabled());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_emptyRuntimeDir.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
    }

    void cleanup()
    {
        m_owner.reset();
        m_engine.reset();
        m_controller.reset();
        m_window = nullptr;
        m_root = nullptr;
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void masterSwitchStartsOffAndCardsStayAway()
    {
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        auto *master = item(QStringLiteral("localAiMasterSwitch"));
        QVERIFY(master);
        QVERIFY(!master->property("checked").toBool());
        QVERIFY(!item(QStringLiteral("localAiCard_transcription")));
        QVERIFY(!item(QStringLiteral("localAiCard_ocr")));
        QVERIFY(!item(QStringLiteral("localAiCard_translation")));
        QVERIFY(!item(QStringLiteral("localAiCard_dictation")));
        QVERIFY(!item(QStringLiteral("localAiCard_summarization")));
    }

    void noRuntimeShowsNotInstalledText()
    {
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ai());
        ai()->engineRegistry()->setSearchDirectoriesForTest({ m_emptyRuntimeDir.path() });
        setMasterOn();
        for (const char *cap : { "transcription", "ocr", "translation", "dictation",
                                 "summarization" }) {
            auto *card = item(QStringLiteral("localAiCard_") + QString::fromLatin1(cap));
            QVERIFY2(card, cap);
            QVERIFY(card->isVisible());
            bool found = false;
            for (QQuickItem *child : card->findChildren<QQuickItem *>()) {
                const QString text = child->property("text").toString();
                if (text.contains(QStringLiteral("Not installed in this build"))) {
                    found = true;
                    break;
                }
            }
            QVERIFY2(found, cap);
        }
    }

    void mockCatalogShowsAModelRowAndDownload()
    {
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ai());
        ai()->engineRegistry()->setSearchDirectoriesForTest({ m_emptyRuntimeDir.path() });
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);

        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = item(QStringLiteral("localAiModelRow_mock-model"))));
        auto *card = item(QStringLiteral("localAiCard_transcription"));
        QVERIFY(card);
        QTRY_VERIFY(card->width() > 0);
        QTRY_VERIFY(row->width() > 0);
        QVERIFY(item(QStringLiteral("localAiDownload_mock-model")));
        QVERIFY(item(QStringLiteral("localAiDownload_mock-model"))
                    ->property("activeFocusOnTab").toBool());

        bool publisher = false;
        bool licence = false;
        bool size = false;
        bool languages = false;
        for (QQuickItem *child : row->findChildren<QQuickItem *>()) {
            const QString text = child->property("text").toString();
            if (text.contains(QStringLiteral("Lightning tests")))
                publisher = true;
            if (text.contains(QStringLiteral("MIT")))
                licence = true;
            if (text.contains(QStringLiteral("KiB")) || text.contains(QStringLiteral("B")))
                size = size || text.contains(QStringLiteral("·"));
            if (text.contains(QStringLiteral("en")))
                languages = true;
        }
        QVERIFY(publisher);
        QVERIFY(licence);
        QVERIFY(size);
        QVERIFY(languages);
    }

    void singleSelectReplacesTheChosenModel()
    {
        writeModel(QStringLiteral("ts-a"), QStringLiteral("transcription"));
        writeModel(QStringLiteral("ts-b"), QStringLiteral("transcription"));
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ai());
        ai()->engineRegistry()->setSearchDirectoriesForTest({ m_emptyRuntimeDir.path() });
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);
        const QString capability = QStringLiteral("transcription");
        const QString firstId = QStringLiteral("ts-a");
        const QString secondId = QStringLiteral("ts-b");
        QTRY_COMPARE(ai()->selectedModel(capability), firstId);
        QCOMPARE(ai()->selectedModels(capability), QStringList{firstId});
        m_window->requestActivate();
        QTRY_VERIFY_WITH_TIMEOUT(m_window->isActive(), 3000);

        for (const QString &next : {secondId, firstId}) {
            const QString previous = next == secondId ? firstId : secondId;
            const QString nextName = QStringLiteral("localAiUse_") + next;
            const QString previousName = QStringLiteral("localAiUse_") + previous;
            QQuickItem *oldButton = nullptr;
            QTRY_VERIFY((oldButton = item(previousName))
                        && oldButton->property("checked").toBool());
            QQuickItem *button = nullptr;
            QTRY_VERIFY((button = item(nextName)) && button->isVisible()
                        && button->isEnabled());
            QVERIFY(!button->property("checked").toBool());
            button->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY((button = item(nextName)) && button->hasActiveFocus());
            QTest::keyClick(m_window, Qt::Key_Space);

            QTRY_COMPARE(ai()->selectedModel(capability), next);
            QCOMPARE(ai()->selectedModels(capability), QStringList{next});
            // A selection revision can rebuild the model repeater's delegates.
            QTRY_VERIFY((button = item(nextName))
                        && button->property("checked").toBool());
            QTRY_VERIFY((oldButton = item(previousName))
                        && !oldButton->property("checked").toBool());
        }
    }

    void ocrMultiSelectEnablesThreeAndDisablesTheFourth()
    {
        for (int i = 0; i < 4; ++i)
            writeModel(QStringLiteral("ocr-%1").arg(i), QStringLiteral("ocr"));
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ai());
        ai()->engineRegistry()->setSearchDirectoriesForTest({ m_emptyRuntimeDir.path() });
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("ocr"), true);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(ai()->setModelSelected(
                QStringLiteral("ocr"), QStringLiteral("ocr-%1").arg(i), true));
        }
        for (int i = 0; i < 3; ++i) {
            QQuickItem *box = nullptr;
            QTRY_VERIFY((box = item(QStringLiteral("localAiUse_ocr-%1").arg(i))));
            QVERIFY(box->property("checked").toBool());
            QVERIFY(box->property("enabled").toBool());
        }
        QQuickItem *fourth = nullptr;
        QTRY_VERIFY((fourth = item(QStringLiteral("localAiUse_ocr-3"))));
        QVERIFY(!fourth->property("enabled").toBool());
        QQuickItem *hint = nullptr;
        QTRY_VERIFY((hint = item(QStringLiteral("localAiMaxHint_ocr"))));
        QVERIFY(hint->isVisible());
    }

    void settingsSearchFindsSummarizeMessages()
    {
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        auto *screen = findItem(m_root, QStringLiteral("settingsScreenRoot"));
        QVERIFY(screen);
        screen->setProperty("settingsSearchQuery",
                            QStringLiteral("Summarize messages"));
        QQuickItem *title = nullptr;
        QTRY_VERIFY((title = item(QStringLiteral("settingsSearchResultTitle_0"))));
        QVERIFY(title->property("text").toString().contains(
            QStringLiteral("Summarize messages")));
    }

    void settingsSearchFindsTranslateMessages()
    {
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        auto *screen = findItem(m_root, QStringLiteral("settingsScreenRoot"));
        QVERIFY(screen);
        screen->setProperty("settingsSearchQuery", QStringLiteral("Translate messages"));
        QQuickItem *title = nullptr;
        QTRY_VERIFY((title = item(QStringLiteral("settingsSearchResultTitle_0"))));
        QVERIFY(title->property("text").toString().contains(
            QStringLiteral("Translate")));
    }

    void removalDialogDoesNotLoopAtNarrowWidth()
    {
        writeModel(QStringLiteral("dialog-a"), QStringLiteral("transcription"));
        QSettings().clear();
        load();
        if (QTest::currentTestFailed())
            return;
        m_window->setWidth(420);
        QVERIFY(ai());
        ai()->engineRegistry()->setSearchDirectoriesForTest({ m_emptyRuntimeDir.path() });
        QTest::failOnWarning(QRegularExpression(QStringLiteral("Binding loop")));
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);

        QQuickItem *remove = nullptr;
        QTRY_VERIFY((remove = item(QStringLiteral("localAiRemove_dialog-a"))));
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QObject *dialog = m_window->findChild<QObject *>(
            QStringLiteral("localAiRemoveDialog_dialog-a"));
        for (QObject *host = remove->parentItem(); host && !dialog;
             host = host->parent()) {
            dialog = host->findChild<QObject *>(
                QStringLiteral("localAiRemoveDialog_dialog-a"));
        }
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
    }
};

QTEST_MAIN(LocalAiSettingsQmlTest)
#include "LocalAiSettingsQmlTest.moc"
