#include <QtTest/QtTest>

#include <QInputMethodEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>

#include "app/FocusTrace.h"

namespace {

QStringList g_lines;

void capture(QtMsgType, const QMessageLogContext &, const QString &message)
{
    if (message.contains(QLatin1String("focus-trace")))
        g_lines.append(message);
}

}

class FocusTraceTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void namesWhatTookTheKeyboardWithoutIdsOrText()
    {
        QQuickWindow window;
        window.resize(200, 100);
        auto *panel = new QQuickItem(window.contentItem());
        panel->setObjectName(QStringLiteral("messageComposer"));
        auto *editor = new QQuickItem(panel);
        editor->setObjectName(QStringLiteral("composerInput"));
        editor->setFlag(QQuickItem::ItemAcceptsInputMethod);
        auto *tab = new QQuickItem(window.contentItem());
        tab->setObjectName(QStringLiteral("roomTab_0"));
        auto *account = new QQuickItem(window.contentItem());
        account->setObjectName(QStringLiteral("labsAccountRow_@alice:example.org"));
        window.show();
        window.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&window));

        g_lines.clear();
        const QtMessageHandler previous = qInstallMessageHandler(capture);
        const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });

        lightning::focustrace::attach(&window);
        editor->forceActiveFocus();
        QTest::keyClick(&window, Qt::Key_Q);
        QInputMethodEvent commit;
        commit.setCommitString(QStringLiteral("secret"));
        QCoreApplication::sendEvent(editor, &commit);
        QTRY_VERIFY(!g_lines.filter(QStringLiteral("keys presses=1 input-method=1")).isEmpty());
        tab->forceActiveFocus();
        account->forceActiveFocus();

        const QString all = g_lines.join(QLatin1Char('\n'));
        const QStringList moved = g_lines.filter(
            QRegularExpression(QStringLiteral("#composerInput in messageComposer.* -> .*#roomTab_0")));
        QVERIFY2(moved.size() == 1, qPrintable(all));
        QVERIFY2(all.contains(QStringLiteral("#labsAccountRow_*")), qPrintable(all));
        QVERIFY2(!all.contains(QStringLiteral("alice")), qPrintable(all));
        QVERIFY2(!all.contains(QStringLiteral("secret")), qPrintable(all));
    }

    void saysWhenTheFocusedItemWasDestroyed()
    {
        QQuickWindow window;
        window.resize(200, 100);
        auto *item = new QQuickItem(window.contentItem());
        item->setObjectName(QStringLiteral("doomed"));
        window.show();
        window.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&window));
        item->forceActiveFocus();

        g_lines.clear();
        const QtMessageHandler previous = qInstallMessageHandler(capture);
        const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
        lightning::focustrace::attach(&window);
        delete item;
        QTRY_VERIFY2(!g_lines.filter(QStringLiteral("#doomed")).isEmpty(),
                     qPrintable(g_lines.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(FocusTraceTest)
#include "FocusTraceTest.moc"
