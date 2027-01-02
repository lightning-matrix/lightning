#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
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

    void writeModel(const QString &id, const QString &capability, bool sharedSpeech = false)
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
            { QStringLiteral("publisher"), QStringLiteral("Lightning tests") },
            { QStringLiteral("license"), QStringLiteral("MIT") },
            { QStringLiteral("capabilities"),
              sharedSpeech ? QJsonArray{capability, QStringLiteral("dictation")}
                           : QJsonArray{capability} },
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

    void useMockRuntime()
    {
        ai()->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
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
            const QString capability = QString::fromLatin1(cap);
            auto *toggle = item(QStringLiteral("localAiSwitch_") + capability);
            auto *label = item(QStringLiteral("localAiAvailability_") + capability);
            QVERIFY2(toggle && label, cap);
            QVERIFY(toggle->isVisible());
            QVERIFY(!toggle->isEnabled());
            QCOMPARE(label->property("text").toString(),
                     QStringLiteral("Not included in this version of Lightning"));
        }
    }

    void mockCatalogOffersAModelInTheCombo()
    {
        writeModel(QStringLiteral("about-test"), QStringLiteral("transcription"));
        load();
        QVERIFY(!QTest::currentTestFailed());
        useMockRuntime();
        setMasterOn();
        QVERIFY(!item(QStringLiteral("localAiModelCombo_transcription")));
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);

        QQuickItem *combo = nullptr;
        QTRY_VERIFY((combo = item(QStringLiteral("localAiModelCombo_transcription"))));
        QVERIFY(combo->isVisible());
        QVERIFY(combo->property("activeFocusOnTab").toBool());
        QQmlExpression catalogEntry(qmlContext(combo), combo,
                                    QStringLiteral("textAt(indexOfValue('mock-model'))"));
        QCOMPARE(catalogEntry.evaluate().toString(), QStringLiteral("Mock model, 9 B, Recommended"));
        QQmlExpression lastEntry(qmlContext(combo), combo, QStringLiteral("textAt(count - 1)"));
        QCOMPARE(lastEntry.evaluate().toString(), QStringLiteral("Use your own file…"));

        auto *menu = item(QStringLiteral("localAiModelMenu_transcription"));
        QVERIFY(menu);
        QVERIFY(QMetaObject::invokeMethod(menu, "clicked"));
        QQuickItem *about = nullptr;
        QTRY_VERIFY((about = item(QStringLiteral("localAiModelAbout"))));
        QVERIFY(QMetaObject::invokeMethod(about, "triggered"));
        auto *dialog = m_window->findChild<QObject *>(QStringLiteral("localAiModelDetails"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QStringList details;
        for (auto *child : dialog->findChildren<QQuickItem *>())
            details.append(child->property("text").toString());
        QVERIFY(details.contains(QStringLiteral("Publisher: Lightning tests")));
        QVERIFY(details.contains(QStringLiteral("Licence: MIT")));
        QVERIFY(details.contains(QStringLiteral("Languages: English")));
    }

    void singleSelectReplacesTheChosenModel()
    {
        writeModel(QStringLiteral("ts-a"), QStringLiteral("transcription"));
        writeModel(QStringLiteral("ts-b"), QStringLiteral("transcription"));
        load();
        QVERIFY(!QTest::currentTestFailed());
        useMockRuntime();
        setMasterOn();
        const QString capability = QStringLiteral("transcription");
        const QString firstId = QStringLiteral("ts-a");
        const QString secondId = QStringLiteral("ts-b");
        ai()->setCapabilityEnabled(capability, true);

        QQuickItem *combo = nullptr;
        QTRY_VERIFY((combo = item(QStringLiteral("localAiModelCombo_transcription"))));
        QTRY_COMPARE(combo->property("currentValue").toString(), firstId);
        m_window->requestActivate();
        QTRY_VERIFY_WITH_TIMEOUT(m_window->isActive(), 3000);
        combo->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(combo->hasActiveFocus());

        QTest::keyClick(m_window, Qt::Key_Down);
        QTRY_COMPARE(ai()->selectedModels(capability), QStringList{secondId});
        QTRY_COMPARE(combo->property("currentValue").toString(), secondId);
        QTest::keyClick(m_window, Qt::Key_Up);
        QTRY_COMPARE(ai()->selectedModels(capability), QStringList{firstId});
        QTRY_COMPARE(combo->property("currentValue").toString(), firstId);
    }

    void ocrMultiSelectEnablesThreeAndDisablesAdding()
    {
        for (int i = 0; i < 4; ++i)
            writeModel(QStringLiteral("ocr-%1").arg(i), QStringLiteral("ocr"));
        load();
        QVERIFY(!QTest::currentTestFailed());
        useMockRuntime();
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("ocr"), true);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(ai()->setModelSelected(
                QStringLiteral("ocr"), QStringLiteral("ocr-%1").arg(i), true));
        }
        for (int i = 0; i < 3; ++i) {
            auto *chip = item(QStringLiteral("localAiUse_ocr-%1").arg(i));
            QVERIFY(chip && chip->isVisible() && chip->isEnabled());
        }
        QVERIFY(!item(QStringLiteral("localAiUse_ocr-3")));
        auto *add = item(QStringLiteral("localAiAddLanguage"));
        QVERIFY(add && !add->isEnabled());
        QVERIFY(add->property("filterable").toBool());
        auto *hint = item(QStringLiteral("localAiMaxHint_ocr"));
        QVERIFY(hint && hint->isVisible());

        auto *chip = item(QStringLiteral("localAiUse_ocr-2"));
        QVERIFY(QMetaObject::invokeMethod(chip, "clicked"));
        QTRY_VERIFY(!item(QStringLiteral("localAiUse_ocr-2")));
        QTRY_VERIFY(add->isEnabled());
    }

    void dictationFollowsVoiceMessagesUntilOverridden()
    {
        const QString voice = QStringLiteral("transcription");
        const QString dictation = QStringLiteral("dictation");
        const QString first = QStringLiteral("ts-a");
        const QString second = QStringLiteral("ts-b");
        writeModel(first, voice, true);
        writeModel(second, voice, true);
        load();
        QVERIFY(!QTest::currentTestFailed());
        useMockRuntime();
        setMasterOn();
        ai()->setCapabilityEnabled(voice, true);
        ai()->setCapabilityEnabled(dictation, true);
        ai()->setModelSelected(voice, second, true);

        auto *combo = item(QStringLiteral("localAiModelCombo_dictation"));
        QVERIFY(combo);
        QTRY_COMPARE(combo->property("displayText").toString(),
                     QStringLiteral("Same model as voice messages"));
        QCOMPARE(ai()->selectedModels(dictation), QStringList{second});
        QVERIFY(item(QStringLiteral("dictationLanguageCombo")));
        QQmlExpression index(qmlContext(combo), combo,
                             QStringLiteral("indexOfValue('ts-a')"));
        const int row = index.evaluate().toInt();
        QVERIFY(row >= 0);
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, row)));
        QTRY_COMPARE(ai()->selectedModels(dictation), QStringList{first});
        QVERIFY(!ai()->usesTranscriptionModel());

        ai()->setModelSelected(voice, first, true);
        ai()->chooseModel(dictation, QString());
        QVERIFY(ai()->usesTranscriptionModel());
        ai()->setModelSelected(voice, second, true);
        QCOMPARE(ai()->selectedModels(dictation), QStringList{second});
        QTRY_COMPARE(combo->property("displayText").toString(),
                     QStringLiteral("Same model as voice messages"));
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
        useMockRuntime();
        QTest::failOnWarning(QRegularExpression(QStringLiteral("Binding loop")));
        setMasterOn();
        ai()->setCapabilityEnabled(QStringLiteral("transcription"), true);

        auto *menu = item(QStringLiteral("localAiModelMenu_transcription"));
        QVERIFY(menu);
        QVERIFY(QMetaObject::invokeMethod(menu, "clicked"));
        QQuickItem *remove = nullptr;
        QTRY_VERIFY((remove = item(QStringLiteral("localAiRemove_dialog-a"))));
        QVERIFY(QMetaObject::invokeMethod(remove, "triggered"));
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
