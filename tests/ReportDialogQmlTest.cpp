#include <QtTest/QtTest>
#include <QtTest/qtest_gui.h>

#include <QQuickItem>
#include <QQuickWindow>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>

#include <memory>

#include "app/AppController.h"
#include "app/ModerationController.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "threads/ThreadController.h"

namespace {

QList<QString> *g_warnings = nullptr;

void captureWarning(QtMsgType, const QMessageLogContext &, const QString &message)
{
    if (g_warnings)
        g_warnings->append(message);
}

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    for (QQuickItem *child : parent->childItems()) {
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}

void settle(int ms = 150)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

}

class ReportDialogQmlTest : public QObject
{
    Q_OBJECT

    std::unique_ptr<AppController> m_app;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_windowObject;
    QQuickWindow *m_window = nullptr;
    QObject *m_dialog = nullptr;

    QQuickItem *content() const
    {
        return m_dialog->property("contentItem").value<QQuickItem *>();
    }

    QVariant eval(const QString &js) const
    {
        QQmlExpression expression(qmlContext(content()), m_dialog, js);
        const QVariant value = expression.evaluate();
        if (expression.hasError())
            qWarning("%s", qPrintable(expression.error().toString()));
        return value;
    }

    void setStep(int step)
    {
        m_dialog->setProperty("step", step);
        settle();
    }

private Q_SLOTS:
    void init()
    {
        g_warnings = new QList<QString>;
        qInstallMessageHandler(captureWarning);

        m_app = std::make_unique<AppController>(AppController::MockBackend);
        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_app.get());
        QQmlComponent component(m_engine.get());
        component.setData(
            "import QtQuick\n"
            "import QtQuick.Controls\n"
            "import MatrixClient\n"
            "ApplicationWindow { width: 720; height: 900; visible: true;"
            " property alias dialog: d; ReportDialog { id: d } }",
            QUrl());
        m_windowObject.reset(component.create());
        QVERIFY2(m_windowObject, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_windowObject.get());
        QVERIFY(m_window);
        m_dialog = m_windowObject->property("dialog").value<QObject *>();
        QVERIFY(m_dialog);
        QVERIFY(QTest::qWaitForWindowExposed(m_window, 2000));

        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        m_app->moderation()->setNote(QStringLiteral("why"));
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);
    }

    void cleanup()
    {
        m_windowObject.reset();
        m_engine.reset();
        m_app.reset();
        qInstallMessageHandler(nullptr);
        delete g_warnings;
        g_warnings = nullptr;
    }

    void reviewShowsTheDraftAndDrivesBackAndNext()
    {
        QVERIFY(m_app->moderation()->reportPromptActive());
        setStep(4);
        QCOMPARE(m_dialog->property("step").toInt(), 4);

        auto *preview = findVisual(content(), QStringLiteral("reportPreviewText"));
        QVERIFY2(preview, "review step has no preview label");
        const QString previewText =
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("previewText")).toString();
        QVERIFY(!previewText.isEmpty());
        QCOMPARE(preview->property("text").toString(), previewText);
        QTRY_VERIFY_WITH_TIMEOUT(preview->width() > 0, 2000);

        bool sawLoop = false;
        for (const QString &warning : *g_warnings)
            sawLoop = sawLoop || warning.contains(
                QStringLiteral("Binding loop detected"));
        QVERIFY2(!sawLoop, "the report dialog still reports a binding loop");

        auto *back = findVisual(content(), QStringLiteral("reportBackButton"));
        QVERIFY(back);
        QVERIFY2(back->isVisible(), "Back is missing on the review step");
        QMetaObject::invokeMethod(back, "clicked");
        settle();
        QCOMPARE(m_dialog->property("step").toInt(), 3);

        auto *next = findVisual(content(), QStringLiteral("reportNextButton"));
        QVERIFY(next);
        QMetaObject::invokeMethod(next, "clicked");
        settle();
        QCOMPARE(m_dialog->property("step").toInt(), 4);
    }

    void escapeKeepsEditingAndReopensOnKeepEditing()
    {
        QVERIFY(eval(QStringLiteral("opened")).toBool());
        setStep(3);
        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        QVERIFY(!eval(QStringLiteral("opened")).toBool());

        auto *keep = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportKeepEditingButton"));
        QVERIFY2(keep, "the discard prompt has no Keep editing action");
        QMetaObject::invokeMethod(keep, "clicked");
        settle();
        QVERIFY2(eval(QStringLiteral("opened")).toBool(),
                 "Keep editing left the dialog closed");
        QCOMPARE(m_dialog->property("step").toInt(), 3);
    }

    void sendingCannotBeClosedIntoADiscardPrompt()
    {
        setStep(4);
        m_app->moderation()->submitReportDraft();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sending"));
        QMetaObject::invokeMethod(m_dialog, "close");
        settle(300);

        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QVERIFY2(!discard->property("opened").toBool(),
                 "sending a report opened the 'nothing has been sent' prompt");
        QVERIFY2(eval(QStringLiteral("opened")).toBool(),
                 "closing during sending hid the report outcome");
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));
    }

    void aNewDraftReopensAClosedDialogAndReplacesTheDraft()
    {
        const QString firstEvent = QStringLiteral("$event:mock.local");
        m_app->moderation()->setNote(QStringLiteral("old note"));
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("eventId")).toString(),
                 firstEvent);

        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        QVERIFY(!eval(QStringLiteral("opened")).toBool());

        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QTRY_VERIFY_WITH_TIMEOUT(discard->property("opened").toBool(), 2000);
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);

        const QString nextEvent = QStringLiteral("$next:mock.local");
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"), nextEvent);
        QTRY_VERIFY_WITH_TIMEOUT(eval(QStringLiteral("opened")).toBool(), 2000);
        const QVariantMap draft = m_app->moderation()->reportDraft();
        QCOMPARE(draft.value(QStringLiteral("eventId")).toString(), nextEvent);
        QVERIFY2(draft.value(QStringLiteral("note")).toString().isEmpty(),
                 "the previous draft's note survived the new report");
    }

    void roomAndUserReportsSkipEvidenceAndText()
    {
        const auto walkReport = [this](const QString &kind) {
            QCOMPARE(m_dialog->property("step").toInt(), 0);
            QVERIFY(m_app->moderation()->reportDraft()
                        .value(QStringLiteral("category")).toString().isEmpty());
            m_app->moderation()->setCategory(QStringLiteral("spam"));
            auto *next = findVisual(content(),
                                    QStringLiteral("reportNextButton"));
            QVERIFY(next);
            QMetaObject::invokeMethod(next, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 3);

            next = findVisual(content(), QStringLiteral("reportNextButton"));
            QVERIFY(next);
            QMetaObject::invokeMethod(next, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 4);

            auto *back = findVisual(content(),
                                    QStringLiteral("reportBackButton"));
            QVERIFY(back);
            QMetaObject::invokeMethod(back, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 3);

            back = findVisual(content(), QStringLiteral("reportBackButton"));
            QVERIFY(back);
            QMetaObject::invokeMethod(back, "clicked");
            settle();
            QCOMPARE(m_dialog->property("step").toInt(), 0);
            QCOMPARE(m_app->moderation()->reportDraft()
                         .value(QStringLiteral("kind")).toString(), kind);
        };

        m_dialog->setProperty("step", 0);
        m_app->moderation()->beginRoomReport(
            QStringLiteral("!room:mock.local"));
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("room"));
        walkReport(QStringLiteral("room"));

        m_dialog->setProperty("step", 0);
        m_app->moderation()->beginUserReport(
            QStringLiteral("@troll:mock.local"),
            QStringLiteral("!room:mock.local"));
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("user"));
        walkReport(QStringLiteral("user"));
    }

    void aLongEvidenceListScrollsWithoutHidingTheControls()
    {
        m_window->resize(720, 480);
        settle();
        QVERIFY(eval(QStringLiteral("AppTheme.textScale = 1.5")).isValid());

        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                QList<ReportEvidenceItem> items;
                ReportEvidenceItem reported;
                reported.eventId = eventId;
                reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
                reported.preview = QStringLiteral("Troll: reported");
                reported.includable = true;
                items.append(reported);
                for (int i = 0; i < 20; ++i) {
                    ReportEvidenceItem item;
                    item.eventId = QStringLiteral("$ctx%1:mock.local").arg(i);
                    item.permalink = QStringLiteral("https://m/$ctx%1").arg(i);
                    item.preview = QStringLiteral("Troll: context %1").arg(i);
                    item.includable = true;
                    items.append(item);
                }
                return items;
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(1);
        settle(300);

        auto *scroll = findVisual(content(),
                                  QStringLiteral("reportEvidenceScroll"));
        QVERIFY2(scroll, "the evidence checklist has no scroll view");
        QVERIFY(scroll->isVisible());
        QVERIFY(scroll->height() > 0);
        QVERIFY2(scroll->height() <= 480 * 0.35 + 2,
                 "the checklist is not bounded by the dialog height");
        QVERIFY2(scroll->property("contentHeight").toReal()
                     > scroll->height() + 1,
                 "21 evidence rows do not overflow the bounded checklist");
        QCOMPARE(m_dialog->property("step").toInt(), 1);

        auto *next = findVisual(content(), QStringLiteral("reportNextButton"));
        QVERIFY(next);
        QVERIFY2(next->isVisible(), "the checklist buried the Next control");
        const QPointF bottom = next->mapToItem(
            m_window->contentItem(), QPointF(0, next->height()));
        QVERIFY2(bottom.y() <= m_window->height(),
                 "the navigation controls fall below the window");

        scroll->setProperty("contentY", 160.0);
        settle();
        QVERIFY(scroll->property("contentY").toReal() > 0);

        eval(QStringLiteral("AppTheme.textScale = 1.0"));
    }

    void anUncertainOutcomeOffersDoneButNoRetry()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockReportFailCategory = QStringLiteral("uncertain");
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("uncertain"), 2000);
        const int calls = mock->mockReportCallCount;

        auto *send = findVisual(content(),
                                QStringLiteral("reportSendButton"));
        QVERIFY(send);
        QVERIFY2(!send->isVisible(),
                 "an uncertain report still offers a duplicate POST");
        auto *done = findVisual(content(),
                                QStringLiteral("reportDoneButton"));
        QVERIFY(done);
        QVERIFY2(done->isVisible(), "an uncertain outcome cannot be closed");

        QMetaObject::invokeMethod(done, "clicked");
        settle();
        QCOMPARE(mock->mockReportCallCount, calls);
        QVERIFY(m_app->moderation()->reportDraft().isEmpty());
        QVERIFY(!eval(QStringLiteral("opened")).toBool());
    }

    void clearingTheDraftClosesTheDiscardPrompt()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const int calls = mock->mockReportCallCount;
        setStep(3);
        QMetaObject::invokeMethod(m_dialog, "close");
        settle();
        auto *discard = m_windowObject->findChild<QObject *>(
            QStringLiteral("reportDiscardDialog"));
        QVERIFY(discard);
        QTRY_VERIFY_WITH_TIMEOUT(discard->property("opened").toBool(), 2000);

        QVERIFY(QMetaObject::invokeMethod(m_app->moderation(),
                                          "clearForLock"));
        settle();
        QVERIFY2(!discard->property("opened").toBool(),
                 "the discard prompt survived the lock clear");
        QVERIFY(!eval(QStringLiteral("opened")).toBool());
        QVERIFY(m_app->moderation()->reportDraft().isEmpty());
        QCOMPARE(mock->mockReportCallCount, calls);
    }

    void aThreadOnlyReplyReachesTheReportDraft()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString room = QStringLiteral("!room:mock.local");
        const QString rootId = QStringLiteral("$root:mock.local");
        const QString replyId = QStringLiteral("$reply:mock.local");
        const QString threadId = MatrixClient::threadTimelineId(room, rootId);

        TimelineEvent root;
        root.eventId = rootId;
        root.itemId = QStringLiteral("uid-root");
        root.roomId = threadId;
        root.sender = QStringLiteral("@bob:mock.local");
        root.senderDisplayName = QStringLiteral("Bob");
        root.body = QStringLiteral("thread root");
        root.type = TimelineEvent::TextMessage;
        root.status = TimelineEvent::Sent;
        root.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);

        TimelineEvent reply;
        reply.eventId = replyId;
        reply.itemId = QStringLiteral("uid-reply");
        reply.roomId = threadId;
        reply.sender = QStringLiteral("@bob:mock.local");
        reply.senderDisplayName = QStringLiteral("Bob");
        reply.body = QStringLiteral("thread reply");
        reply.type = TimelineEvent::TextMessage;
        reply.status = TimelineEvent::Sent;
        reply.isEncrypted = true;
        reply.isDecrypted = true;
        reply.threadRootId = rootId;
        reply.timestamp = QDateTime::fromMSecsSinceEpoch(1700000001000);

        mock->appendEventForTest(threadId, root);
        mock->appendEventForTest(threadId, reply);
        m_app->thread()->model()->setRoomId(threadId);
        QCOMPARE(m_app->thread()->model()->rowCount(), 2);

        m_app->moderation()->beginMessageReport(room, replyId);
        const QVariantList evidence =
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("evidence")).toList();
        QVariantMap found;
        for (const QVariant &entry : evidence) {
            if (entry.toMap().value(QStringLiteral("eventId")).toString()
                == replyId) {
                found = entry.toMap();
                break;
            }
        }
        QVERIFY2(!found.isEmpty(),
                 "the thread-only reply is missing from the report draft");
        QVERIFY2(!found.value(QStringLiteral("permalink")).toString().isEmpty(),
                 "a thread reply must carry its matrix.to link");
        QVERIFY(found.value(QStringLiteral("permalink")).toString().contains(
            replyId));
        QCOMPARE(found.value(QStringLiteral("preview")).toString(),
                 QStringLiteral("Bob: thread reply"));
        QVERIFY2(found.value(QStringLiteral("encrypted")).toBool(),
                 "an encrypted thread reply must warn that its text is readable");
    }

    void unsupportedUserReportOffersAMessageFallbackWithoutSending()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->mockReportFailCategory = QStringLiteral("unsupported");
        QVERIFY(QMetaObject::invokeMethod(
            m_app->moderation(), "beginUserReport",
            Q_ARG(QString, QStringLiteral("@troll:mock.local")),
            Q_ARG(QString, QStringLiteral("!room:mock.local")),
            Q_ARG(QString, QStringLiteral("$event:mock.local"))));
        m_app->moderation()->setCategory(QStringLiteral("harassment"));
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("failed"), 2000);
        QCOMPARE(mock->mockReportCallCount, 1);

        auto *button = findVisual(content(),
                                  QStringLiteral("reportMessageInsteadButton"));
        QVERIFY2(button, "the unsupported report has no message fallback");
        QVERIFY(button->isVisible());
        QMetaObject::invokeMethod(button, "clicked");
        settle();
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("kind")).toString(),
                 QStringLiteral("message"));
        QCOMPARE(m_app->moderation()->reportDraft()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$event:mock.local"));
        QCOMPARE(m_dialog->property("step").toInt(), 0);
        QCOMPARE(mock->mockReportCallCount, 1);
    }

    void evidencePreviewIsPlainText()
    {
        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                QList<ReportEvidenceItem> items;
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.permalink = QStringLiteral("https://m/") + eventId;
                item.sender = QStringLiteral("@troll:mock.local");
                item.senderName = QStringLiteral("Troll");
                item.preview = QStringLiteral("<b>bold</b>");
                item.text = QStringLiteral("<b>bold</b>");
                items.append(item);
                return items;
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(1);

        auto *preview = findVisual(content(),
                                   QStringLiteral("reportEvidencePreview"));
        QVERIFY2(preview, "the evidence checklist has no preview label");
        QCOMPARE(preview->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(preview->property("text").toString(),
                 QStringLiteral("<b>bold</b>"));
    }

    void aLongMessagePreviewStaysOnOneLineAndKeepsSendOnScreen()
    {
        QString longPreview;
        for (int i = 0; i < 200; ++i)
            longPreview += QStringLiteral("line %1 of a very long message\n").arg(i);
        m_app->moderation()->setEvidenceSource(
            [&longPreview](const QString &, const QString &eventId) {
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.permalink = QStringLiteral("https://m/") + eventId;
                item.sender = QStringLiteral("@troll:mock.local");
                item.senderName = QStringLiteral("Troll");
                item.preview = longPreview;
                item.text = QStringLiteral("body");
                return QList<ReportEvidenceItem>{ item };
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);

        auto *detail = findVisual(content(),
                                  QStringLiteral("reportTargetDetail"));
        QVERIFY2(detail, "the review has no target preview label");
        QVERIFY2(detail->property("text").toString().size() <= 320,
                 "the target preview was not capped to one line of text");
        QCOMPARE(detail->property("maximumLineCount").toInt(), 1);
        QCOMPARE(detail->property("elide").toInt(), int(Qt::ElideRight));

        auto *send = findVisual(content(), QStringLiteral("reportSendButton"));
        QVERIFY(send);
        QVERIFY(send->isVisible());
        const qreal bottom =
            send->mapToItem(nullptr, QPointF(0, send->height())).y();
        QVERIFY2(bottom <= m_window->height(),
                 qPrintable(QStringLiteral("Send fell below the window: %1 > %2")
                                .arg(bottom).arg(m_window->height())));
    }

    void aLongSenderNameKeepsSendOnScreen()
    {
        m_app->moderation()->setEvidenceSource(
            [](const QString &, const QString &eventId) {
                ReportEvidenceItem item;
                item.eventId = eventId;
                item.sender = QStringLiteral("@sender:mock.local");
                item.senderName = QStringLiteral("Long display name\n").repeated(350);
                item.preview = QStringLiteral("Message");
                return QList<ReportEvidenceItem>{ item };
            });
        m_app->moderation()->beginMessageReport(
            QStringLiteral("!room:mock.local"),
            QStringLiteral("$event:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        setStep(4);

        const QString target = m_app->moderation()->reportDraft()
                                   .value(QStringLiteral("target")).toString();
        QVERIFY(target.startsWith(QStringLiteral("Long display name")));
        QVERIFY(target.size() <= 320);
        QVERIFY(!target.contains(QLatin1Char('\n')));
        auto *label = findVisual(content(), QStringLiteral("reportTarget"));
        QVERIFY(label);
        QCOMPARE(label->property("maximumLineCount").toInt(), 1);
        QCOMPARE(label->property("elide").toInt(), int(Qt::ElideRight));

        auto *send = findVisual(content(), QStringLiteral("reportSendButton"));
        QVERIFY(send && send->isVisible());
        const qreal bottom =
            send->mapToItem(nullptr, QPointF(0, send->height())).y();
        QVERIFY(bottom <= m_window->height());
    void aSentUserReportOffersTheIgnoreAction()
    {
        auto *mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        const QString user = QStringLiteral("@troll:mock.local");
        m_app->moderation()->beginUserReport(user,
                                             QStringLiteral("!room:mock.local"));
        m_app->moderation()->setCategory(QStringLiteral("spam"));
        m_app->moderation()->submitReportDraft();
        QTRY_COMPARE_WITH_TIMEOUT(
            m_app->moderation()->reportDraft()
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("sent"), 2000);
        QCOMPARE(mock->mockIgnoreCallCount, 0);

        auto *ignore = findVisual(content(),
                                  QStringLiteral("reportIgnoreCheck"));
        QVERIFY2(ignore, "a sent user report has no ignore action");
        QVERIFY2(ignore->isVisible(),
                 "the ignore action is hidden on a user report");
        ignore->setProperty("checked", true);
        QMetaObject::invokeMethod(ignore, "clicked");
        QTRY_VERIFY_WITH_TIMEOUT(m_app->moderation()->isIgnored(user), 2000);
        QCOMPARE(mock->mockIgnoreCallCount, 1);
    }

    void theStateReasonIsNamed()
    {
        QVariant value;
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "reasonText",
                                          Q_RETURN_ARG(QVariant, value),
                                          Q_ARG(QVariant,
                                                QStringLiteral("state"))));
        const QString text = value.toString();
        QVERIFY2(!text.isEmpty(), "state rows show no exclusion reason");
        QVERIFY(text != QStringLiteral("removed"));
    }
};

QTEST_MAIN(ReportDialogQmlTest)
#include "ReportDialogQmlTest.moc"
