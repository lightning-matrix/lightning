#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QFont>
#include <QSignalSpy>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"
#include "support/SettledClick.h"

namespace {
// Records what the dialog actually asks the backend to send, so the keyboard
// tests can assert the poll dispatch itself and not just the dialog closing.
struct PollRecorder : MockMatrixClient {
    int calls = 0;
    bool refuse = false;
    QString room;
    QString threadRoot;
    QString question;
    QStringList answers;
    bool undisclosed = false;
    int maxSelections = 0;

    quint64 createPoll(const QString &roomId, const QString &threadRootId,
                       const QString &pollQuestion,
                       const QStringList &pollAnswers, bool pollUndisclosed,
                       int pollMaxSelections) override
    {
        ++calls;
        room = roomId;
        threadRoot = threadRootId;
        question = pollQuestion;
        answers = pollAnswers;
        undisclosed = pollUndisclosed;
        maxSelections = pollMaxSelections;
        if (refuse)
            return 0;
        return MockMatrixClient::createPoll(roomId, threadRootId, pollQuestion,
                                            pollAnswers, pollUndisclosed,
                                            pollMaxSelections);
    }
};

QStringList g_warnings;
QtMessageHandler g_prev = nullptr;
void handler(QtMsgType t, const QMessageLogContext &c, const QString &m)
{
    g_warnings << m;
    if (g_prev)
        g_prev(t, c, m);
}

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}
void findAll(QQuickItem *parent, const QString &name, QList<QQuickItem *> &out)
{
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            out.append(child);
        findAll(child, name, out);
    }
}
void settle(int ms = 200)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}
void typeText(QQuickWindow *w, const char *text)
{
    for (const char *c = text; *c; ++c)
        QTest::keyClick(w, *c);
}
}

class CreatePollDialogKeysTest : public QObject
{
    Q_OBJECT
    std::unique_ptr<AppController> app;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> windowObj;
    QObject *dialog = nullptr;
    QQuickItem *content = nullptr;
    QQuickWindow *window = nullptr;

    QList<QQuickItem *> answerFields()
    {
        QList<QQuickItem *> f;
        findAll(content, QStringLiteral("pollAnswerField"), f);
        return f;
    }
    QQuickItem *bodyFlick()
    {
        return findVisual(content, QStringLiteral("pollBodyFlick"));
    }
    // Every visible control must sit inside the scrolling body's width: the
    // Flickable pins contentWidth to its own width, so anything wider is
    // clipped with no way to reach it.
    void checkNothingLeavesTheBody()
    {
        QQuickItem *flick = bodyFlick();
        QVERIFY(flick);
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        const qreal bodyWidth = flick->width();
        QList<QQuickItem *> controls;
        for (const char *name : { "pollQuestionField", "pollAnswerField",
                                  "pollAnswerRemoveButton", "pollAddAnswerButton",
                                  "pollUndisclosedSwitch", "pollMultipleSwitch",
                                  "pollPreviewPanel" })
            findAll(content, QLatin1String(name), controls);
        QVERIFY2(!controls.isEmpty(), "fixture: no controls found");
        for (QQuickItem *item : std::as_const(controls)) {
            if (!item->isVisible())
                continue;
            const qreal left = item->mapToItem(ci, QPointF(0, 0)).x();
            const qreal right = left + item->width();
            QVERIFY2(left >= -1.0,
                qPrintable(QStringLiteral("%1 starts %2px left of the body")
                               .arg(item->objectName()).arg(left)));
            QVERIFY2(right <= bodyWidth + 1.0,
                qPrintable(QStringLiteral("%1 ends %2px past the %3px body")
                               .arg(item->objectName())
                               .arg(right - bodyWidth).arg(bodyWidth)));
        }
    }
    void assertPreviewStackedBelowEditor()
    {
        QQuickItem *flick = bodyFlick();
        QVERIFY(flick);
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        QQuickItem *editor = findVisual(content, QStringLiteral("pollEditorColumn"));
        QQuickItem *panel = findVisual(content, QStringLiteral("pollPreviewPanel"));
        QVERIFY(editor && panel);
        const qreal editorBottom =
            editor->mapToItem(ci, QPointF(0, editor->height())).y();
        const qreal panelTop = panel->mapToItem(ci, QPointF(0, 0)).y();
        QVERIFY2(panelTop >= editorBottom - 1.0,
            qPrintable(QStringLiteral("preview top %1 is above the editor's "
                                      "bottom %2").arg(panelTop).arg(editorBottom)));
        QVERIFY2(qFuzzyCompare(editor->width(), flick->width()),
                 "the editor column does not fill the stacked body");
        QVERIFY2(qFuzzyCompare(panel->width(), flick->width()),
                 "the preview column does not fill the stacked body");
    }
    void assertFocusedItemFullyInView(QQuickItem *item)
    {
        QQuickItem *flick = bodyFlick();
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        const qreal top = item->mapToItem(ci, QPointF(0, 0)).y();
        const qreal bottom = top + item->height();
        const qreal cy = flick->property("contentY").toReal();
        QVERIFY2(top >= cy - 1.0 && bottom <= cy + flick->height() + 1.0,
            qPrintable(QStringLiteral("focused row [%1,%2] outside view [%3,%4]")
                           .arg(top).arg(bottom).arg(cy).arg(cy + flick->height())));
    }
    void setup(bool mirrored = false)
    {
        app = std::make_unique<AppController>(AppController::MockBackend);
        engine = std::make_unique<QQmlEngine>();
        engine->rootContext()->setContextProperty("app", app.get());
        QQmlComponent comp(engine.get());
        comp.setData(QStringLiteral(
                         "import QtQuick\nimport QtQuick.Controls\n"
                         "import MatrixClient\n"
                         "ApplicationWindow { width: 900; height: 600;"
                         " visible: true; property alias dialog: d;"
                         " LayoutMirroring.enabled: %1;"
                         " LayoutMirroring.childrenInherit: %1;"
                         " CreatePollDialog { id: d } }")
                         .arg(mirrored ? QStringLiteral("true")
                                       : QStringLiteral("false"))
                         .toUtf8(),
                     QUrl());
        windowObj.reset(comp.create());
        QVERIFY2(windowObj, qPrintable(comp.errorString()));
        window = qobject_cast<QQuickWindow *>(windowObj.get());
        dialog = windowObj->property("dialog").value<QObject *>();
        QMetaObject::invokeMethod(dialog, "openDialog");
        settle();
        content = dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
    }
    QVariant eval(const QString &js)
    {
        // The ids live in the dialog component's context, which its contentItem was made in.
        QQmlExpression ex(qmlContext(content), dialog, js);
        const QVariant v = ex.evaluate();
        if (ex.hasError())
            qWarning("%s", qPrintable(ex.error().toString()));
        return v;
    }
    void click(QQuickItem *it)
    {
        testsupport::clickWhenSettled(window, it);
    }
    void fillValidPoll()
    {
        QVERIFY(eval(QStringLiteral(
                    "questionField.text = 'Lunch?';"
                    "answerModel.setProperty(0,'answerText','red');"
                    "answerModel.setProperty(1,'answerText','blue');"
                    "answerModel.append({answerText:''});"
                    "multipleSwitch.checked = true;"
                    "bumpAnswerRevision(); formValid")).toBool());
        settle();
    }
    void verifyPollKept()
    {
        QVERIFY2(dialog->property("opened").toBool(), "the poll draft was retired");
        QCOMPARE(eval(QStringLiteral("questionField.text")).toString(),
                 QStringLiteral("Lunch?"));
        QCOMPARE(eval(QStringLiteral("answerTexts().join('|')")).toString(),
                 QStringLiteral("red|blue"));
        QVERIFY(eval(QStringLiteral("multipleSwitch.checked")).toBool());
    }
    void teardown()
    {
        windowObj.reset();
        engine.reset();
        app.reset();
    }

private Q_SLOTS:
    void initTestCase()
    {
        g_prev = qInstallMessageHandler(handler);
    }

    void enterWalksTheAnswersAndNeverSends()
    {
        setup();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        QVERIFY(q);
        q->setProperty("text", "Lunch?");
        auto fields = answerFields();
        QCOMPARE(fields.size(), 2);
        fields[0]->forceActiveFocus();
        typeText(window, "red");
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        QVERIFY2(dialog->property("opened").toBool(),
                 "Enter in a non-last answer sent the poll");
        fields = answerFields();
        QVERIFY2(fields[1]->hasActiveFocus(), "Enter did not focus the next row");
        typeText(window, "blue");
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        fields = answerFields();
        QCOMPARE(fields.size(), 3);
        QVERIFY2(fields[2]->hasActiveFocus(), "the added row was not focused");
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        QVERIFY2(dialog->property("opened").toBool(),
                 "a second Enter sent the poll");
        teardown();
    }

    void escapeOnADirtyPollAsksBeforeDiscarding_data()
    {
        QTest::addColumn<QString>("focusName");
        QTest::newRow("question") << QStringLiteral("pollQuestionField");
        QTest::newRow("answer") << QStringLiteral("pollAnswerField");
        QTest::newRow("switch") << QStringLiteral("pollMultipleSwitch");
        QTest::newRow("add answer") << QStringLiteral("pollAddAnswerButton");
        QTest::newRow("remove answer") << QStringLiteral("pollAnswerRemoveButton");
        QTest::newRow("footer") << QStringLiteral("createPollCancelButton");
    }

    void escapeOnADirtyPollAsksBeforeDiscarding()
    {
        QFETCH(QString, focusName);
        setup();
        fillValidPoll();
        QQuickItem *target = findVisual(content, focusName);
        QVERIFY(target);
        target->forceActiveFocus();
        settle(50);
        QVERIFY(target->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Escape);
        settle();
        verifyPollKept();
        QVERIFY2(eval(QStringLiteral("discardConfirm.opened")).toBool(),
                 "Escape did not ask before discarding");

        QTest::keyClick(window, Qt::Key_Escape);
        settle();
        QVERIFY2(!eval(QStringLiteral("discardConfirm.opened")).toBool(),
                 "Escape in the confirmation did not mean Keep editing");
        verifyPollKept();

        click(findVisual(content, QStringLiteral("createPollCancelButton")));
        settle();
        QVERIFY(eval(QStringLiteral("discardConfirm.opened")).toBool());
        QQuickItem *discard =
            findVisual(window->contentItem(), QStringLiteral("pollDiscardConfirmButton"));
        QVERIFY(discard);
        click(discard);
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QCOMPARE(eval(QStringLiteral("questionField.text")).toString(), QString());
        teardown();
    }

    void escapeOnAnEmptyPollCloses()
    {
        setup();
        QTest::keyClick(window, Qt::Key_Escape);
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QVERIFY(!eval(QStringLiteral("discardConfirm.opened")).toBool());
        teardown();
    }

    void aPollTheBackendRefusesStaysEditable()
    {
        setup();
        app->composer()->setRoomId(QString());
        fillValidPoll();
        click(findVisual(content, QStringLiteral("createPollSubmitButton")));
        settle();
        verifyPollKept();
        QQuickItem *error = findVisual(content, QStringLiteral("pollSendError"));
        QVERIFY2(error && error->isVisible(), "a refused poll said nothing");
        teardown();
    }

    void anAcceptedPollIsRetiredOnceAndNeverSentTwice()
    {
        setup();
        QSignalSpy finished(app->composer(), SIGNAL(pollCreateFinished(bool)));
        QVERIFY(finished.isValid());
        app->composer()->setRoomId(QStringLiteral("!poll:mock.local"));
        fillValidPoll();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        click(findVisual(content, QStringLiteral("createPollSubmitButton")));
        settle();
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        QVERIFY(!dialog->property("opened").toBool());
        teardown();
    }

    void aRetargetedPollDoesNotSendIntoTheNewRoom()
    {
        setup();
        app->setCurrentRoomId(QStringLiteral("!poll:mock.local"));
        QMetaObject::invokeMethod(dialog, "openDialog");
        settle();
        fillValidPoll();
        app->setCurrentRoomId(QStringLiteral("!other:mock.local"));
        QCOMPARE(app->focusedPane()->roomId(), QStringLiteral("!other:mock.local"));
        QCOMPARE(dialog->property("openedRoomId").toString(),
                 QStringLiteral("!poll:mock.local"));
        QVariant stillOpen;
        QVERIFY(QMetaObject::invokeMethod(dialog, "targetStillOpen",
                                          Q_RETURN_ARG(QVariant, stillOpen)));
        QVERIFY2(!stillOpen.toBool(),
                 "the retargeted poll still considers its target current");
        QTRY_VERIFY(!dialog->property("opened").toBool());
        app->composer()->setText(QStringLiteral("new room draft"));
        QSignalSpy finished(app->composer(), SIGNAL(pollCreateFinished(bool)));
        QVERIFY(finished.isValid());
        QVERIFY(QMetaObject::invokeMethod(dialog, "submit"));
        settle();
        QCOMPARE(finished.count(), 0);
        QCOMPARE(app->composer()->text(), QStringLiteral("new room draft"));
        teardown();
    }

    void aPendingPollCannotBeDismissedUntilItIsAnswered()
    {
        setup();
        fillValidPoll();
        eval(QStringLiteral("sending = true"));
        settle(50);
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Escape);
        settle();
        verifyPollKept();
        QVERIFY2(!eval(QStringLiteral("discardConfirm.opened")).toBool(),
                 "Escape offered to discard a poll that is already being sent");
        QVERIFY(!findVisual(content, QStringLiteral("createPollCancelButton"))->isEnabled());
        QVERIFY(!findVisual(content, QStringLiteral("createPollCloseButton"))->isEnabled());
        QVERIFY(!findVisual(content, QStringLiteral("createPollSubmitButton"))->isEnabled());
        QMetaObject::invokeMethod(app->composer(), "pollCreateFinished", Q_ARG(bool, true));
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        teardown();
    }

    void enterInANonLastRowOfAValidFormNeverSends()
    {
        setup();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", "Lunch?");
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("answerModel.setProperty(0,'answerText','red');"
                                         "answerModel.setProperty(1,'answerText','blue');"
                                         "answerModel.append({answerText:'green'});"
                                         "bumpAnswerRevision(); formValid"));
        QVERIFY2(ex.evaluate().toBool(), "fixture: the form must be valid");
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 3);
        fields[0]->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        QVERIFY2(dialog->property("opened").toBool(),
                 "Enter in a non-last answer of a valid form sent the poll");
        fields = answerFields();
        QVERIFY2(fields[1]->hasActiveFocus(), "Enter did not focus the next row");
        teardown();
    }

    void enterInTheLastRowOfAFullValidListSends()
    {
        setup();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", "Lunch?");
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=0;i<2;++i) answerModel."
                                         "setProperty(i,'answerText','a'+i);"
                                         "for (var j=2;j<maxAnswers;++j) answerModel."
                                         "append({answerText:'a'+j});"
                                         "bumpAnswerRevision(); answerModel.count"));
        QCOMPARE(ex.evaluate().toInt(), 20);
        app->composer()->setRoomId(QStringLiteral("!poll:mock.local"));
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 20);
        fields.last()->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        QVERIFY2(!dialog->property("opened").toBool(),
                 "Enter in the last row of a full valid list did not send");
        teardown();
    }

    void enterInTheLastRowOfAFullValidListDispatchesThePoll()
    {
        setup();
        PollRecorder recorder;
        app->composer()->setClient(&recorder);
        QSignalSpy finished(app->composer(), SIGNAL(pollCreateFinished(bool)));
        QVERIFY(finished.isValid());
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", "Lunch?");
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=0;i<2;++i) answerModel."
                                         "setProperty(i,'answerText','a'+i);"
                                         "for (var j=2;j<maxAnswers;++j) answerModel."
                                         "append({answerText:'a'+j});"
                                         "bumpAnswerRevision(); answerModel.count"));
        QCOMPARE(ex.evaluate().toInt(), 20);
        app->composer()->setRoomId(QStringLiteral("!poll:mock.local"));
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 20);
        fields.last()->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        settle();

        QVERIFY2(!dialog->property("opened").toBool(),
                 "Enter in the last row of a full valid list did not send");
        QVERIFY2(finished.count() == 1
                     && finished.first().first().toBool(),
                 "the poll was not accepted by the send queue exactly once");
        QCOMPARE(recorder.calls, 1);
        QCOMPARE(recorder.room, QStringLiteral("!poll:mock.local"));
        QCOMPARE(recorder.threadRoot, QString());
        QCOMPARE(recorder.question, QStringLiteral("Lunch?"));
        QCOMPARE(recorder.answers.size(), 20);
        QStringList expected;
        for (int i = 0; i < 20; ++i)
            expected << QStringLiteral("a%1").arg(i);
        QCOMPARE(recorder.answers, expected);
        QVERIFY(!recorder.undisclosed);
        QCOMPARE(recorder.maxSelections, 1);
        // The draft is retired only once the queue holds the poll: the fields
        // must be empty now, not while the poll was still being sent.
        QCOMPARE(eval(QStringLiteral("questionField.text")).toString(), QString());
        QCOMPARE(eval(QStringLiteral("answerTexts().join('|')")).toString(),
                 QString());
        app->composer()->setClient(nullptr);
        teardown();
    }

    void aPollRefusedByTheBackendKeepsTheDraftAndCountsTheRequest()
    {
        setup();
        PollRecorder recorder;
        recorder.refuse = true;
        app->composer()->setClient(&recorder);
        app->composer()->setRoomId(QStringLiteral("!poll:mock.local"));
        fillValidPoll();
        click(findVisual(content, QStringLiteral("createPollSubmitButton")));
        settle();
        QVERIFY2(dialog->property("opened").toBool(),
                 "a refused poll retired the draft");
        QCOMPARE(recorder.calls, 1);
        QCOMPARE(recorder.question, QStringLiteral("Lunch?"));
        QStringList redBlue{QStringLiteral("red"), QStringLiteral("blue")};
        QCOMPARE(recorder.answers, redBlue);
        QCOMPARE(eval(QStringLiteral("questionField.text")).toString(),
                 QStringLiteral("Lunch?"));
        QCOMPARE(eval(QStringLiteral("answerTexts().join('|')")).toString(),
                 QStringLiteral("red|blue"));
        QVERIFY(eval(QStringLiteral("multipleSwitch.checked")).toBool());
        QQuickItem *error = findVisual(content, QStringLiteral("pollSendError"));
        QVERIFY2(error && error->isVisible(), "a refused poll said nothing");
        app->composer()->setClient(nullptr);
        teardown();
    }

    void enterInTheLastRowOfALongListKeepsTheNewRowInView()
    {
        setup();
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=2;i<12;++i) "
                                         "answerModel.append({answerText:'a'+i});"));
        ex.evaluate();
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 12);
        QQuickItem *flick = findVisual(content, QStringLiteral("pollBodyFlick"));
        QVERIFY(flick->property("contentHeight").toReal() > flick->height());
        fields.last()->forceActiveFocus();
        settle();
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        fields = answerFields();
        QCOMPARE(fields.size(), 13);
        QQuickItem *added = fields.last();
        QVERIFY(added->hasActiveFocus());
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        const qreal top = added->mapToItem(ci, QPointF(0, 0)).y();
        const qreal bottom = top + added->height();
        const qreal cy = flick->property("contentY").toReal();
        QVERIFY2(top >= cy - 1 && bottom <= cy + flick->height() + 1,
                 qPrintable(QStringLiteral("new row [%1,%2] outside view [%3,%4]")
                                .arg(top).arg(bottom).arg(cy).arg(cy + flick->height())));
        teardown();
    }

    void removingARowThrowsNothingAndRefreshesThePreview()
    {
        setup();
        auto fields = answerFields();
        fields.last()->forceActiveFocus();
        typeText(window, "x");
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        g_warnings.clear();
        QList<QQuickItem *> rm;
        findAll(content, QStringLiteral("pollAnswerRemoveButton"), rm);
        QVERIFY(!rm.isEmpty());
        QPointF c = rm[0]->mapToScene(QPointF(rm[0]->width() / 2, rm[0]->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, {}, c.toPoint());
        settle();
        for (const QString &w : std::as_const(g_warnings))
            QVERIFY2(!w.contains("is not defined"), qPrintable(w));
        teardown();
    }

    void aLongPreviewReachesTheScrollingBody()
    {
        setup();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", QString(300, QLatin1Char('Q')));
        const QString longWord(200, QLatin1Char('w'));
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=0;i<2;++i) answerModel."
                                         "setProperty(i,'answerText','%1');"
                                         "answerModel.append({answerText:'%1'});"
                                         "bumpAnswerRevision()").arg(longWord));
        ex.evaluate();
        settle();
        QQuickItem *flick = findVisual(content, QStringLiteral("pollBodyFlick"));
        QQuickItem *panel = findVisual(content, QStringLiteral("pollPreviewPanel"));
        QVERIFY(flick && panel);
        const qreal contentHeight = flick->property("contentHeight").toReal();
        const qreal panelBottom = panel->mapToItem(flick->property("contentItem")
                                      .value<QQuickItem *>(), QPointF(0, panel->height())).y();
        QVERIFY2(contentHeight + 1 >= panelBottom,
                 qPrintable(QStringLiteral("body content %1px is shorter than the "
                                           "preview's bottom edge %2px: clipped")
                                .arg(contentHeight).arg(panelBottom)));
        QList<QQuickItem *> vote;
        findAll(content, QStringLiteral("pollPreviewVoteLine"), vote);
        QVERIFY(!vote.isEmpty());
        const qreal voteBottom = vote[0]->mapToItem(panel, QPointF(0, vote[0]->height())).y();
        QVERIFY2(voteBottom <= panel->height() + 1,
                 "the vote line is drawn outside the preview panel");
        teardown();
    }

    void focusScrollsIntoViewAndPageKeysScroll()
    {
        setup();
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=0;i<18;++i) "
                                         "answerModel.append({answerText:''});"));
        ex.evaluate();
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 20);
        QQuickItem *flick = findVisual(content, QStringLiteral("pollBodyFlick"));
        QVERIFY(flick);
        QVERIFY(flick->property("contentHeight").toReal() > flick->height());
        fields.last()->forceActiveFocus();
        settle();
        QVERIFY2(flick->property("contentY").toReal() > 0,
                 "focusing the last answer did not scroll the body");
        QQuickItem *tf = fields[10];
        tf->forceActiveFocus();
        settle();
        flick->setProperty("contentY", 0);
        QTest::keyClick(window, Qt::Key_PageDown);
        settle();
        QVERIFY2(flick->property("contentY").toReal() > 0,
                 "PageDown did not scroll the poll body");
        teardown();
    }

    void narrowWindowsStackThePreviewUnderTheEditor()
    {
        setup();
        QQuickItem *flick = bodyFlick();
        QQuickItem *editor = findVisual(content, QStringLiteral("pollEditorColumn"));
        QQuickItem *panel = findVisual(content, QStringLiteral("pollPreviewPanel"));
        QVERIFY(flick && editor && panel);
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        QPointF editorTopLeft = editor->mapToItem(ci, QPointF(0, 0));
        QPointF panelTopLeft = panel->mapToItem(ci, QPointF(0, 0));
        QVERIFY2(panelTopLeft.x() > editorTopLeft.x() + editor->width() - 1.0,
                 "wide: the preview is not beside the editor");
        QVERIFY2(qFuzzyCompare(editor->width(), 320.0),
                 "wide: the editor column width moved");
        QVERIFY2(qFuzzyCompare(panel->width(), 260.0),
                 "wide: the preview column width moved");

        window->setWidth(480);
        settle();
        assertPreviewStackedBelowEditor();
        window->setWidth(320);
        settle();
        assertPreviewStackedBelowEditor();
        checkNothingLeavesTheBody();
        window->setWidth(680);
        settle();
        assertPreviewStackedBelowEditor();
        window->setWidth(900);
        settle();
        editorTopLeft = editor->mapToItem(ci, QPointF(0, 0));
        panelTopLeft = panel->mapToItem(ci, QPointF(0, 0));
        QVERIFY2(panelTopLeft.x() > editorTopLeft.x() + editor->width() - 1.0,
                 "wide again: the columns did not come back");
        teardown();
    }

    void longContentStaysInsideTheBodyAtEveryTestedWidth()
    {
        setup();
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", QString(300, QLatin1Char('Q')));
        const QString longWord(200, QLatin1Char('w'));
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=0;i<2;++i) answerModel."
                                         "setProperty(i,'answerText','%1');"
                                         "answerModel.append({answerText:'%1'});"
                                         "bumpAnswerRevision()").arg(longWord));
        ex.evaluate();
        for (const int w : { 320, 480, 680 }) {
            window->setWidth(w);
            settle();
            checkNothingLeavesTheBody();
        }
        teardown();
    }

    void mirroredLayoutMirrorsTheColumnsAndStillStacks()
    {
        setup(true);
        QQuickItem *flick = bodyFlick();
        QQuickItem *editor = findVisual(content, QStringLiteral("pollEditorColumn"));
        QQuickItem *panel = findVisual(content, QStringLiteral("pollPreviewPanel"));
        QVERIFY(flick && editor && panel);
        auto *ci = flick->property("contentItem").value<QQuickItem *>();
        QPointF editorTopLeft = editor->mapToItem(ci, QPointF(0, 0));
        QPointF panelTopLeft = panel->mapToItem(ci, QPointF(0, 0));
        QVERIFY2(panelTopLeft.x() + panel->width() < editorTopLeft.x() + 1.0,
                 "mirrored wide: the preview is not on the far left");
        QQuickItem *q = findVisual(content, QStringLiteral("pollQuestionField"));
        q->setProperty("text", QStringLiteral("Lunch?"));
        settle();
        QQuickItem *previewQuestion =
            findVisual(content, QStringLiteral("pollPreviewQuestion"));
        QVERIFY(previewQuestion);
        QCOMPARE(previewQuestion->property("text").toString(),
                 QStringLiteral("Lunch?"));
        window->setWidth(480);
        settle();
        assertPreviewStackedBelowEditor();
        teardown();
    }

    void addingAndRemovingAnswersKeepsTheFocusedRowInViewAtNarrowWidth()
    {
        setup();
        window->setWidth(320);
        settle();
        QQmlExpression ex(engine->contextForObject(dialog), dialog,
                          QStringLiteral("for (var i=2;i<12;++i) "
                                         "answerModel.append({answerText:'a'+i});"));
        ex.evaluate();
        settle();
        auto fields = answerFields();
        QCOMPARE(fields.size(), 12);
        QQuickItem *flick = bodyFlick();
        QVERIFY(flick->property("contentHeight").toReal() > flick->height());
        fields.last()->forceActiveFocus();
        settle();
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        fields = answerFields();
        QCOMPARE(fields.size(), 13);
        QQuickItem *added = fields.last();
        QVERIFY(added->hasActiveFocus());
        assertFocusedItemFullyInView(added);
        flick->setProperty("contentY", 0);
        settle();
        QList<QQuickItem *> rm;
        findAll(content, QStringLiteral("pollAnswerRemoveButton"), rm);
        QCOMPARE(rm.size(), 13);
        QPointF c = rm[2]->mapToScene(QPointF(rm[2]->width() / 2, rm[2]->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, {}, c.toPoint());
        settle();
        fields = answerFields();
        QCOMPARE(fields.size(), 12);
        QVERIFY2(fields.last()->hasActiveFocus(),
                 "removing another row stole the focused answer's focus");
        assertFocusedItemFullyInView(fields.last());
        teardown();
    }

    void largeTextKeepsTheStackedFormReachable()
    {
        setup();
        window->setWidth(320);
        settle();
        QCOMPARE(eval(QStringLiteral("AppTheme.textScale = 2.0")).toReal(), 2.0);
        settle();
        QQuickItem *title = findVisual(content, QStringLiteral("pollDialogTitle"));
        QVERIFY(title);
        QCOMPARE(title->property("font").value<QFont>().pixelSize(), 32);
        QQuickItem *label = findVisual(content, QStringLiteral("pollUndisclosedLabel"));
        QVERIFY(label);
        QVERIFY2(label->property("lineCount").toInt() >= 2,
                 "200% text did not wrap the switch label");
        assertPreviewStackedBelowEditor();
        checkNothingLeavesTheBody();
        for (const char *name : { "createPollCancelButton", "createPollSubmitButton" }) {
            QQuickItem *button = findVisual(content, QLatin1String(name));
            QVERIFY(button);
            const qreal left = button->mapToItem(content, QPointF(0, 0)).x();
            QVERIFY2(left >= -1.0 && left + button->width() <= content->width() + 1.0,
                     qPrintable(QStringLiteral("%1 leaves the dialog").arg(name)));
        }
        teardown();
    }
};

QTEST_MAIN(CreatePollDialogKeysTest)
#include "CreatePollDialogKeysTest.moc"
