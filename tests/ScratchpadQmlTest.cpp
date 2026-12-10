// The scratchpad's editor is deliberately not the composer: Enter adds a
// newline, the text stays in the scratchpad, and nothing is sent.

#include <QtTest/QtTest>

#include <memory>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"

namespace {
const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 720
    height: 560
    visible: true
    color: AppTheme.background

    ScratchpadPanel { id: scratchpadPanel }
}
)QML";
}

class ScratchpadQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_config;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;

    QObject *panel() const
    {
        return m_root->findChild<QObject *>(QStringLiteral("scratchpadDialog"));
    }
    QQuickItem *editor() const
    {
        return m_root->findChild<QQuickItem *>(QStringLiteral("scratchpadEditor"));
    }
    QObject *scratchpad() const
    {
        return m_controller->property("scratchpad").value<QObject *>();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_config.isValid());
        qputenv("XDG_CONFIG_HOME", m_config.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("scratchpad-qml-test"));
        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                     m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("scratchpadscene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        QCoreApplication::processEvents();
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_controller;
    }

    void returnInTheScratchpadAddsANewlineAndNeverSends()
    {
        QObject *panelObject = panel();
        QVERIFY(panelObject);
        QMetaObject::invokeMethod(panelObject, "openPanel");
        QTRY_VERIFY(panelObject->property("opened").toBool());

        QQuickItem *input = editor();
        QVERIFY(input);
        input->forceActiveFocus();
        QTRY_VERIFY(input->hasActiveFocus());

        QObject *pad = scratchpad();
        QVERIFY(pad);
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int sendsBefore = mock->property("roomTextSends").toInt();

        const QString typed = QStringLiteral("unsent context");
        for (const QChar c : typed)
            QTest::keyClick(m_window, c.toLatin1());
        QTRY_COMPARE(pad->property("scratchpadText").toString(), typed);

        QTest::keyClick(m_window, Qt::Key_Return);
        const QString afterOne = input->property("text").toString();
        QVERIFY2(afterOne.endsWith(QLatin1Char('\n')),
                 qPrintable(QStringLiteral("Return did not insert a newline: %1")
                                .arg(afterOne)));
        QCOMPARE(pad->property("scratchpadText").toString(), afterOne);
        QCOMPARE(mock->property("roomTextSends").toInt(), sendsBefore);

        QTest::keyClick(m_window, Qt::Key_Return);
        QVERIFY(input->property("text").toString().endsWith(
            QStringLiteral("\n\n")));
        QCOMPARE(pad->property("scratchpadText").toString(),
                 input->property("text").toString());
        QCOMPARE(mock->property("roomTextSends").toInt(), sendsBefore);
        QVERIFY(panelObject->property("opened").toBool());
    }
};

QTEST_MAIN(ScratchpadQmlTest)
#include "ScratchpadQmlTest.moc"
