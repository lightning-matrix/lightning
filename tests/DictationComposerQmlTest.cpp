#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "ai/DictationAudioInput.h"
#include "ai/DictationController.h"
#include "app/AppController.h"
#include "app/ConversationPane.h"
#include "app/PaneManager.h"
#include "app/WorkspaceController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "support/SettledClick.h"
#include "threads/ThreadController.h"

using lightning::ai::AiController;
using lightning::ai::DictationAudioInput;
using lightning::ai::DictationController;

namespace {

const QString kRoomId = QStringLiteral("!general:mock.local");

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

QString accessibleValue(QQuickItem *item, const QString &name)
{
    return QQmlProperty::read(item, name, qmlContext(item)).toString();
}

QString firstThreadRootId(MockMatrixClient &client, const QString &roomId)
{
    for (const auto &event : client.timeline(roomId)) {
        if (!event.threadRootId.isEmpty())
            return event.threadRootId;
    }
    return {};
}

class FakeDictationInput final : public DictationAudioInput
{
public:
    bool start(const QByteArray & = QByteArray()) override
    {
        ++starts;
        running = true;
        return true;
    }

    void stop() override
    {
        if (!running)
            return;
        running = false;
        ++stops;
    }

    int starts = 0;
    int stops = 0;
    bool running = false;
};

const char *kRoomScene = R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ApplicationWindow {
    width: 900
    height: 420
    visible: true
    color: AppTheme.background

    ColumnLayout {
        anchors.fill: parent
        MessageComposerBar {
            objectName: "composerA"
            Layout.fillWidth: true
        }
        MessageComposerBar {
            objectName: "composerB"
            Layout.fillWidth: true
        }
    }
}
)QML";

const char *kThreadScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 460
    height: 720
    visible: true
    color: AppTheme.background

    ThreadPanel {
        objectName: "threadPanel"
        anchors.fill: parent
    }
}
)QML";

const char *kOptionsScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 600
    height: 400
    visible: true
    color: AppTheme.background

    LocalAiDictationOptions {
        objectName: "dictationOptions"
        card: ({ ai: app.ai, selected: ["m"], modelById: id => ({ languages: ["de", "fr"] }), languageName: code => code })
        anchors.fill: parent
    }
}
)QML";

} // namespace

class DictationComposerQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_owner;
    QQuickWindow *m_window = nullptr;
    QQuickItem *m_root = nullptr;
    QString m_paneA;
    QString m_paneB;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    AiController *ai() const
    {
        return qobject_cast<AiController *>(m_controller->ai());
    }

    DictationController *dictation() const
    {
        return qobject_cast<DictationController *>(ai()->dictation());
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
              QJsonArray{ QStringLiteral("dictation") } },
            { QStringLiteral("languages"),
              QJsonArray{ QStringLiteral("en"), QStringLiteral("de") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
                                      { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    bool start(const QString &roomId = kRoomId)
    {
        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        if (!loginSpy.wait(5000))
            return false;
        m_controller->setCurrentRoomId(roomId);
        return true;
    }

    void enableDictation()
    {
        ai()->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel();
        ai()->modelManager()->rescan();
        ai()->setEnabled(true);
        ai()->setCapabilityEnabled(QStringLiteral("dictation"), true);
        ai()->setLabsVisible(true);
    }

    FakeDictationInput *injectInput()
    {
        auto *input = new FakeDictationInput;
        dictation()->setAudioInputForTest(input);
        return input;
    }

    QQuickItem *loadScene(const QByteArray &qml, const QString &name)
    {
        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(qml, QUrl(QStringLiteral("qrc:/") + name));
        if (!component.isReady()) {
            qWarning("%s", qPrintable(component.errorString()));
            return nullptr;
        }
        m_owner.reset(component.create());
        if (!m_owner)
            return nullptr;
        m_window = qobject_cast<QQuickWindow *>(m_owner.get());
        if (!m_window)
            return nullptr;
        m_window->show();
        if (!QTest::qWaitForWindowExposed(m_window))
            return nullptr;
        m_root = m_window->contentItem();
        return m_root;
    }

    QQuickItem *composer(const QString &name = QStringLiteral("composerA"))
    {
        return findItem(m_root, name);
    }

    QQuickItem *composerInput(const QString &composerName)
    {
        return findItem(composer(composerName), QStringLiteral("composerInput"));
    }

    void setRoomPaneIds()
    {
        QQuickItem *a = composer(QStringLiteral("composerA"));
        QQuickItem *b = composer(QStringLiteral("composerB"));
        QVERIFY(a && b);
        ConversationPane *first = m_controller->focusedPane();
        QVERIFY(first);
        m_controller->workspaces()->openInNewPane(
            QStringLiteral("!devs:mock.local"));
        QTRY_COMPARE(m_controller->panes()->rowCount(), 2);
        ConversationPane *second = m_controller->focusedPane();
        QVERIFY(second && second != first);
        QVERIFY(m_controller->panes()->focusPane(first->paneId()));
        QCOMPARE(m_controller->focusedPane(), first);
        QVERIFY(b->setProperty("pane", QVariant::fromValue(second)));
        m_paneA = first->paneId();
        m_paneB = second->paneId();
        QTRY_COMPARE(a->property("paneId").toString(), m_paneA);
        QTRY_COMPARE(b->property("paneId").toString(), m_paneB);
    }

    void placeCursor(QQuickItem *input, const QString &text, int position)
    {
        input->setProperty("text", text);
        QMetaObject::invokeMethod(input, "select", Q_ARG(int, position),
                                  Q_ARG(int, position));
        input->setProperty("cursorPosition", position);
    }

    QString textOf(QQuickItem *input) const
    {
        return input ? input->property("text").toString() : QString();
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
        m_window = nullptr;
        m_root = nullptr;
        m_owner.reset();
        m_engine.reset();
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void availabilityOffHidesTheActionAndStartsNoMicrophone()
    {
        QVERIFY(start());
        auto *input = injectInput();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        QQuickItem *bar = composer();
        QVERIFY(bar);
        auto *button = findItem(bar, QStringLiteral("dictationButton"));
        QVERIFY(button);
        QVERIFY(!button->isVisible());

        QVERIFY(QMetaObject::invokeMethod(bar, "startDictation"));
        QCOMPARE(input->starts, 0);
        QVERIFY(!dictation()->active());
    }

    void availableActionIsACheckableToggleInTheComposerRow()
    {
        QVERIFY(start());
        enableDictation();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        QQuickItem *bar = composer();
        QVERIFY(bar);
        auto *button = findItem(bar, QStringLiteral("dictationButton"));
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        QVERIFY(button->property("checkable").toBool());
        QCOMPARE(accessibleValue(button, QStringLiteral("Accessible.name")),
                 QStringLiteral("Dictate (on this device)"));
        QVERIFY(QQmlProperty::read(button, QStringLiteral("Accessible.checkable"),
                                   qmlContext(button)).toBool());
        QVERIFY(!QQmlProperty::read(button, QStringLiteral("Accessible.checked"),
                                    qmlContext(button)).toBool());

        button->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(button->hasActiveFocus());
    }

    void compactComposerOffersDictationInTheOverflow()
    {
        QVERIFY(start());
        enableDictation();
        auto *input = injectInput();
        QVERIFY(loadScene(QByteArray(kRoomScene),
                          QStringLiteral("dictation-compact.qml")));
        setRoomPaneIds();
        m_window->setWidth(400);
        QQuickItem *bar = composer(QStringLiteral("composerB"));
        QVERIFY(bar);
        QTRY_VERIFY(bar->property("compactInputRow").toBool());
        QQuickItem *inlineButton = findItem(bar, QStringLiteral("dictationButton"));
        QVERIFY(inlineButton);
        QVERIFY(!inlineButton->isVisible());
        QQuickItem *overflow = findItem(bar, QStringLiteral("composerOverflowButton"));
        QVERIFY(overflow);
        QTRY_VERIFY(overflow->isVisible());
        auto *menu = bar->findChild<QObject *>(
            QStringLiteral("composerOverflowMenu"));
        auto *action = bar->findChild<QQuickItem *>(
            QStringLiteral("composerOverflowDictationItem"));
        QVERIFY(menu && action);
        QVERIFY(QMetaObject::invokeMethod(overflow, "clicked"));
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(action->isVisible());
        QVERIFY(action->property("checkable").toBool());
        QCOMPARE(accessibleValue(action, QStringLiteral("Accessible.name")),
                 QStringLiteral("Dictate (on this device)"));
        QVERIFY(QQmlProperty::read(action, QStringLiteral("Accessible.checkable"),
                                   qmlContext(action)).toBool());
        QVERIFY(!action->property("checked").toBool());
        QVERIFY(testsupport::clickWhenSettled(m_window, action));
        QTRY_VERIFY(dictation()->active());
        QCOMPARE(input->starts, 1);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(overflow, "clicked"));
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(action->isVisible());
        QTRY_VERIFY(action->property("checked").toBool());
        QCOMPARE(accessibleValue(action, QStringLiteral("Accessible.name")),
                 QStringLiteral("Stop dictation"));
        QVERIFY(QQmlProperty::read(action, QStringLiteral("Accessible.checked"),
                                   qmlContext(action)).toBool());
        QVERIFY(testsupport::clickWhenSettled(m_window, action));
        QTRY_VERIFY(!dictation()->active());
        QCOMPARE(input->stops, 1);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(overflow, "clicked"));
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(action->isVisible());
        QTRY_VERIFY(!action->property("checked").toBool());
        QVERIFY(!QQmlProperty::read(action, QStringLiteral("Accessible.checked"),
                                    qmlContext(action)).toBool());
        QVERIFY(QMetaObject::invokeMethod(menu, "close"));
        QTRY_VERIFY(!menu->property("visible").toBool());
    }

    void utteranceInsertsAtTheCursorWithOneSeparatingSpaceAndNoSend()
    {
        QVERIFY(start());
        enableDictation();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int before = mock->timeline(kRoomId).size();
        QSignalSpy sent(m_controller->composer(), &MessageComposer::ownMessageSent);

        QQuickItem *bar = composer();
        auto *input = composerInput(QStringLiteral("composerA"));
        QVERIFY(bar && input);
        placeCursor(input, QStringLiteral("Say"), 3);
        QVERIFY(QMetaObject::invokeMethod(bar, "captureDictationCursor"));

        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("room"), m_paneA),
            QStringLiteral("hello world"));

        QTRY_COMPARE(textOf(input), QStringLiteral("Say hello world"));
        QCOMPARE(input->property("cursorPosition").toInt(), 15);
        QCOMPARE(m_controller->composer()->text(), QStringLiteral("Say hello world"));
        QCOMPARE(sent.count(), 0);
        QCOMPARE(mock->timeline(kRoomId).size(), before);

        QQuickItem *other = composer(QStringLiteral("composerB"));
        QVERIFY(other);
        QCOMPARE(other->property("dictationSelectionStart").toInt(), 0);
    }

    void punctuationAndExistingWhitespaceAreNotDoubled()
    {
        QVERIFY(start());
        enableDictation();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        QQuickItem *bar = composer();
        auto *input = composerInput(QStringLiteral("composerA"));
        QVERIFY(bar && input);

        placeCursor(input, QStringLiteral("Say"), 3);
        QVERIFY(QMetaObject::invokeMethod(bar, "captureDictationCursor"));
        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("room"), m_paneA),
            QStringLiteral(". yes"));
        QTRY_COMPARE(textOf(input), QStringLiteral("Say. yes"));

        placeCursor(input, QStringLiteral("Say "), 4);
        QVERIFY(QMetaObject::invokeMethod(bar, "captureDictationCursor"));
        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("room"), m_paneA),
            QStringLiteral("again"));
        QTRY_COMPARE(textOf(input), QStringLiteral("Say again"));
    }

    void dictationPreservesLiteralTextAndFollowingWord_data()
    {
        QTest::addColumn<bool>("threadPane");
        QTest::addColumn<bool>("rich");
        QTest::newRow("room-plain") << false << false;
        QTest::newRow("room-rich") << false << true;
        QTest::newRow("thread-plain") << true << false;
        QTest::newRow("thread-rich") << true << true;
    }

    void dictationPreservesLiteralTextAndFollowingWord()
    {
        QFETCH(bool, threadPane);
        QFETCH(bool, rich);
        QVERIFY(start());
        enableDictation();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        if (threadPane) {
            const QString rootId = firstThreadRootId(*mock, kRoomId);
            QVERIFY(!rootId.isEmpty());
            m_controller->thread()->openThread(kRoomId, rootId);
            QTRY_COMPARE(m_controller->thread()->state(), ThreadController::Ready);
        }
        m_controller->settings()->setComposerMode(
            rich ? QStringLiteral("rich") : QStringLiteral("markdown"));
        QVERIFY(loadScene(QByteArray(threadPane ? kThreadScene : kRoomScene),
                          QStringLiteral("dictation-literal.qml")));
        if (!threadPane)
            setRoomPaneIds();
        QQuickItem *surface = threadPane
            ? findItem(m_root, QStringLiteral("threadPanel")) : composer();
        QVERIFY(surface);
        QCOMPARE(surface->property("richMode").toBool(), rich);
        const QString paneId = threadPane
            ? m_controller->focusedPane()->paneId() : m_paneA;
        QTRY_COMPARE(surface->property("paneId").toString(), paneId);
        const QString inputName = threadPane
            ? (rich ? QStringLiteral("threadRichInput")
                    : QStringLiteral("threadComposerInput"))
            : (rich ? QStringLiteral("composerRichInput")
                    : QStringLiteral("composerInput"));
        QQuickItem *editor = findItem(surface, inputName);
        QVERIFY(editor);
        QTRY_VERIFY(editor->isVisible());
        placeCursor(editor, rich ? QStringLiteral("<p>Say <b>next</b></p>")
                                 : QStringLiteral("Say next"), 4);
        auto plainText = [&] {
            QString text;
            QMetaObject::invokeMethod(editor, "getText", Q_RETURN_ARG(QString, text),
                                      Q_ARG(int, 0),
                                      Q_ARG(int, editor->property("length").toInt()));
            return text;
        };
        QCOMPARE(plainText(), QStringLiteral("Say next"));
        const char *capture = threadPane ? "captureThreadDictationCursor"
                                         : "captureDictationCursor";
        QVERIFY(QMetaObject::invokeMethod(surface, capture));
        const int before = mock->timeline(kRoomId).size();
        const int threadSendsBefore = mock->threadTextSendsForTest();
        QSignalSpy sent(m_controller->composer(), &MessageComposer::ownMessageSent);
        const QVariantMap owner = m_controller->dictationOwner(
            threadPane ? QStringLiteral("thread") : QStringLiteral("room"), paneId);

        Q_EMIT dictation()->utteranceReady(owner,
            QStringLiteral("  <b>literal</b> & words  "));
        QTRY_COMPARE(plainText(), QStringLiteral("Say <b>literal</b> & words next"));
        QCOMPARE(editor->property("cursorPosition").toInt(),
                 QStringLiteral("Say <b>literal</b> & words ").size());
        Q_EMIT dictation()->utteranceReady(owner, QStringLiteral("again"));
        QTRY_COMPARE(plainText(),
                     QStringLiteral("Say <b>literal</b> & words again next"));
        QCOMPARE(editor->property("cursorPosition").toInt(),
                 QStringLiteral("Say <b>literal</b> & words again ").size());

        placeCursor(editor, QString(), 0);
        QCOMPARE(plainText(), QString());
        QVERIFY(QMetaObject::invokeMethod(surface, capture));
        const QString literal = QStringLiteral("<img src='dictation-test.png'>");
        Q_EMIT dictation()->utteranceReady(owner, literal);
        QTRY_COMPARE(plainText(), literal);
        QCOMPARE(editor->property("cursorPosition").toInt(), literal.size());
        Q_EMIT dictation()->utteranceReady(owner, QStringLiteral("end"));
        const QString appended = literal + QStringLiteral(" end");
        QTRY_COMPARE(plainText(), appended);
        QCOMPARE(editor->property("cursorPosition").toInt(), appended.size());

        placeCursor(editor, rich ? QStringLiteral("<p>before <b>old</b> after</p>")
                                 : QStringLiteral("before old after"), 7);
        QCOMPARE(plainText(), QStringLiteral("before old after"));
        QVERIFY(QMetaObject::invokeMethod(editor, "select", Q_ARG(int, 7),
                                          Q_ARG(int, 10)));
        QVERIFY(QMetaObject::invokeMethod(surface, capture));
        Q_EMIT dictation()->utteranceReady(owner, QStringLiteral("new"));
        QTRY_COMPARE(plainText(), QStringLiteral("before new after"));
        QCOMPARE(editor->property("cursorPosition").toInt(), 10);

        placeCursor(editor, rich ? QStringLiteral("<p><b>next</b></p>")
                                 : QStringLiteral("next"), 0);
        QCOMPARE(plainText(), QStringLiteral("next"));
        QVERIFY(QMetaObject::invokeMethod(surface, capture));
        Q_EMIT dictation()->utteranceReady(owner, QStringLiteral("first"));
        QTRY_COMPARE(plainText(), QStringLiteral("first next"));
        QCOMPARE(editor->property("cursorPosition").toInt(), 6);
        QCOMPARE(sent.count(), 0);
        QCOMPARE(mock->timeline(kRoomId).size(), before);
        QCOMPARE(mock->threadTextSendsForTest(), threadSendsBefore);
    }

    void anotherPaneOrThreadOwnerCannotReceiveTheUtterance()
    {
        QVERIFY(start());
        enableDictation();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        QQuickItem *barA = composer(QStringLiteral("composerA"));
        QQuickItem *barB = composer(QStringLiteral("composerB"));
        auto *inputA = composerInput(QStringLiteral("composerA"));
        auto *inputB = composerInput(QStringLiteral("composerB"));
        QVERIFY(barA && barB && inputA && inputB);
        placeCursor(inputA, QStringLiteral("A"), 1);
        QVERIFY(QMetaObject::invokeMethod(barA, "captureDictationCursor"));
        placeCursor(inputB, QStringLiteral("B"), 1);
        QVERIFY(QMetaObject::invokeMethod(barB, "captureDictationCursor"));

        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("room"), m_paneB),
            QStringLiteral("for b"));
        QTRY_COMPARE(barB->property("dictationSelectionStart").toInt(), 7);
        QCOMPARE(barA->property("dictationSelectionStart").toInt(), 1);

        const int aAfterB = barA->property("dictationSelectionStart").toInt();
        const int bAfterB = barB->property("dictationSelectionStart").toInt();
        QVariantMap threadOwner = m_controller->dictationOwner(
            QStringLiteral("room"), m_paneA);
        threadOwner.insert(QStringLiteral("threadRootId"), QStringLiteral("$root"));
        Q_EMIT dictation()->utteranceReady(threadOwner,
                                           QStringLiteral("thread text"));
        QTest::qWait(20);
        QCOMPARE(barA->property("dictationSelectionStart").toInt(), aAfterB);
        QCOMPARE(barB->property("dictationSelectionStart").toInt(), bAfterB);

        QVariantMap otherRoom = m_controller->dictationOwner(
            QStringLiteral("room"), m_paneA);
        otherRoom.insert(QStringLiteral("roomId"),
                         QStringLiteral("!elsewhere:mock.local"));
        Q_EMIT dictation()->utteranceReady(otherRoom,
                                           QStringLiteral("wrong room"));
        QTest::qWait(20);
        QCOMPARE(barA->property("dictationSelectionStart").toInt(), aAfterB);
        QCOMPARE(barB->property("dictationSelectionStart").toInt(), bAfterB);
    }

    void escapeStopsAndReleasesTheMicrophone()
    {
        QVERIFY(start());
        enableDictation();
        auto *input = injectInput();
        auto *scene = loadScene(QByteArray(kRoomScene),
                                QStringLiteral("dictation-room.qml"));
        QVERIFY(scene);
        setRoomPaneIds();

        QQuickItem *bar = composer();
        auto *button = findItem(bar, QStringLiteral("dictationButton"));
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());

        QQuickItem *editor = composerInput(QStringLiteral("composerA"));
        QVERIFY(editor);
        editor->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(editor->hasActiveFocus());

        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_VERIFY(dictation()->active());
        QCOMPARE(input->starts, 1);
        QVERIFY(input->running);
        QTRY_VERIFY(QQmlProperty::read(button,
                                       QStringLiteral("Accessible.checked"),
                                       qmlContext(button)).toBool());

        auto *status = findItem(bar, QStringLiteral("dictationStatus"));
        QVERIFY(status);
        QTRY_VERIFY(status->isVisible());
        auto *label = findItem(bar, QStringLiteral("dictationStatusLabel"));
        QVERIFY(label);
        QCOMPARE(label->property("text").toString(), QStringLiteral("Listening…"));

        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!dictation()->active());
        QCOMPARE(input->stops, 1);
        QVERIFY(!input->running);
        QTRY_VERIFY(!status->isVisible());
    }

    void threadComposerOnlyTakesItsOwnOwner()
    {
        QVERIFY(start());
        enableDictation();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString rootId = firstThreadRootId(*mock, kRoomId);
        QVERIFY(!rootId.isEmpty());
        m_controller->thread()->openThread(kRoomId, rootId);
        QTRY_COMPARE(m_controller->thread()->state(), ThreadController::Ready);

        auto *scene = loadScene(QByteArray(kThreadScene),
                                QStringLiteral("dictation-thread.qml"));
        QVERIFY(scene);
        QQuickItem *panel = findItem(m_root, QStringLiteral("threadPanel"));
        QVERIFY(panel);
        const QString threadPaneId = m_controller->focusedPane()->paneId();
        QTRY_COMPARE(panel->property("paneId").toString(), threadPaneId);
        auto *input = findItem(panel, QStringLiteral("threadComposerInput"));
        QVERIFY(input);
        QTRY_VERIFY(input->isEnabled());

        placeCursor(input, QStringLiteral("Say"), 3);
        QVERIFY(QMetaObject::invokeMethod(panel, "captureThreadDictationCursor"));

        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("room"), threadPaneId),
            QStringLiteral("room text"));
        QTest::qWait(20);
        QCOMPARE(textOf(input), QStringLiteral("Say"));

        Q_EMIT dictation()->utteranceReady(
            m_controller->dictationOwner(QStringLiteral("thread"),
                                         threadPaneId),
            QStringLiteral("thread text"));
        QTRY_COMPARE(textOf(input), QStringLiteral("Say thread text"));
    }

    void languageChoicePersistsToTheDictationSetting()
    {
        QVERIFY(start());
        enableDictation();
        auto *scene = loadScene(QByteArray(kOptionsScene),
                                QStringLiteral("dictation-options.qml"));
        QVERIFY(scene);

        auto *combo = findItem(m_root, QStringLiteral("dictationLanguageCombo"));
        QVERIFY(combo);
        QTRY_VERIFY(combo->property("count").toInt() >= 3);
        int de = -1;
        QVERIFY(QMetaObject::invokeMethod(
            combo, "indexOfValue", Q_RETURN_ARG(int, de),
            Q_ARG(QVariant, QStringLiteral("de"))));
        QVERIFY(de >= 0);
        QVERIFY(QMetaObject::invokeMethod(combo, "syncToValue",
                                          Q_ARG(QVariant,
                                                QStringLiteral("de"))));
        QVERIFY(QMetaObject::invokeMethod(combo, "activated",
                                          Q_ARG(int, de)));
        QTRY_COMPARE(QSettings().value(QStringLiteral("localAi/dictation/language"))
                         .toString(),
                     QStringLiteral("de"));
    }
};

QTEST_MAIN(DictationComposerQmlTest)
#include "DictationComposerQmlTest.moc"
