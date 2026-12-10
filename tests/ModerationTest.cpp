
#include "app/ModerationController.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "notifications/NotificationManager.h"

#include <QFile>
#include <QSignalSpy>
#include <QVariantList>
#include <QtTest/QtTest>

namespace {

constexpr int kSignalTimeoutMs = 2000;

// The mock logs in as @alice:mock.local (localpart "alice", host from the
// mock homeserver URL).
const QString kSelf = QStringLiteral("@alice:mock.local");
const QString kTroll = QStringLiteral("@troll:example.org");
const QString kOther = QStringLiteral("@other:example.org");
const QString kRoom = QStringLiteral("!room:mock.local");
const QString kEvent = QStringLiteral("$ev1:mock.local");

TimelineEvent incomingText()
{
    TimelineEvent event;
    event.eventId = QStringLiteral("$ev:example.org");
    event.roomId = QStringLiteral("!room:example.org");
    event.sender = QStringLiteral("@bob:example.org");
    event.senderDisplayName = QStringLiteral("Bob");
    event.body = QStringLiteral("hello");
    event.type = TimelineEvent::TextMessage;
    event.status = TimelineEvent::Sent;
    return event;
}

}

class ModerationTest : public QObject
{
    Q_OBJECT

private:
    static bool login(MockMatrixClient &client)
    {
        QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("x"));
        return spy.wait(kSignalTimeoutMs);
    }

    static bool ignoreAndWait(ModerationController &ctl, const QString &userId)
    {
        QSignalSpy finished(&ctl, &ModerationController::ignoreActionFinished);
        ctl.ignoreUser(userId);
        return finished.wait(kSignalTimeoutMs)
            && finished.at(0).at(2).toBool();
    }

private Q_SLOTS:
    void ignoreUserLandsInTheList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.supported());
        const int revBefore = ctl.revision();

        QSignalSpy finished(&ctl, &ModerationController::ignoreActionFinished);
        ctl.ignoreUser(kTroll);
        QVERIFY(ctl.busy());
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(0).toString(), kTroll);
        QVERIFY(finished.at(0).at(1).toBool());
        QVERIFY(finished.at(0).at(2).toBool());
        QVERIFY(!finished.at(0).at(3).toString().isEmpty());

        QVERIFY(ctl.ignoredUsers().contains(kTroll));
        QVERIFY(ctl.isIgnored(kTroll));
        QVERIFY(!ctl.busy());
        QTest::qWait(80);
        QCOMPARE(ctl.revision(), revBefore + 1);
    }

    void unignoreReversesIt()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(ignoreAndWait(ctl, kTroll));
        QVERIFY(ctl.isIgnored(kTroll));

        QSignalSpy finished(&ctl, &ModerationController::ignoreActionFinished);
        ctl.unignoreUser(kTroll);
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(1).toBool());
        QVERIFY(finished.at(0).at(2).toBool());
        QVERIFY(!ctl.isIgnored(kTroll));
        QVERIFY(ctl.ignoredUsers().isEmpty());
    }

    void selfIgnoreIsRefusedSynchronously()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        QCOMPARE(client.currentUserId(), kSelf);
        ModerationController ctl;
        ctl.setClient(&client);

        QSignalSpy finished(&ctl, &ModerationController::ignoreActionFinished);
        ctl.ignoreUser(kSelf);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(0).toString(), kSelf);
        QVERIFY(!finished.at(0).at(2).toBool());
        QVERIFY(!finished.at(0).at(3).toString().isEmpty());
        QVERIFY(!ctl.busy());
        QTest::qWait(80);
        QVERIFY(!ctl.isIgnored(kSelf));
        QVERIFY(ctl.ignoredUsers().isEmpty());
    }

    void remoteChangeFollowsAndIdenticalPushIsDeduped()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);

        client.mockIgnoredUsers = QStringList{ kTroll, kOther };
        Q_EMIT client.ignoredUsersChanged(client.mockIgnoredUsers);
        QCOMPARE(ctl.ignoredUsers(), (QStringList{ kTroll, kOther }));
        QVERIFY(ctl.isIgnored(kOther));
        const int revAfterFirst = ctl.revision();

        QSignalSpy state(&ctl, &ModerationController::stateChanged);
        Q_EMIT client.ignoredUsersChanged(client.mockIgnoredUsers);
        QCOMPARE(state.size(), 0);
        QCOMPARE(ctl.revision(), revAfterFirst);

        ctl.refreshIgnoredUsers();
        QTest::qWait(80);
        QCOMPARE(ctl.ignoredUsers(), (QStringList{ kTroll, kOther }));
        QCOMPARE(ctl.revision(), revAfterFirst);
    }

    void reportFlowPromptSubmitAndCancel()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.reportSupported());
        QVERIFY(!ctl.reportPromptActive());

        ctl.beginReport(kRoom, kEvent);
        QVERIFY(ctl.reportPromptActive());

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReport(QStringLiteral("spam"));
        QVERIFY(!ctl.reportPromptActive());
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(finished.at(0).at(0).toBool());
        QVERIFY(!finished.at(0).at(1).toString().isEmpty());
        QVERIFY(!ctl.busy());

        ctl.beginReport(kRoom, kEvent);
        QVERIFY(ctl.reportPromptActive());
        ctl.cancelReport();
        QVERIFY(!ctl.reportPromptActive());
        QVERIFY(!ctl.busy());
        QTest::qWait(80);
        QCOMPARE(finished.size(), 1);
    }

    void reportFailureCategorySurfaces()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("not_found");

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.beginReport(kRoom, kEvent);
        ctl.submitReport(QString());
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QCOMPARE(finished.at(0).at(1).toString(),
                 QStringLiteral("That message no longer exists on the "
                                "server."));
    }

    void reportIsSingleFlight()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);

        ctl.beginReport(kRoom, kEvent);
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReport(QStringLiteral("spam"));
        ctl.beginReport(kRoom, QStringLiteral("$ev2:mock.local"));
        QVERIFY(!ctl.reportPromptActive());

        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        ctl.beginReport(kRoom, QStringLiteral("$ev2:mock.local"));
        QVERIFY(ctl.reportPromptActive());
    }

    void ignoredSenderNeverNotifies()
    {
        NotificationManager::Context context;
        context.selfUserId = kSelf;
        context.roomName = QStringLiteral("Lightning Dev");
        context.previewMode = NotificationManager::SenderOnly;
        context.notificationsEnabled = true;

        const auto allowed =
            NotificationManager::decide(incomingText(), context);
        QVERIFY(allowed.notify);

        context.senderIsIgnored = true;
        const auto suppressed =
            NotificationManager::decide(incomingText(), context);
        QVERIFY(!suppressed.notify);
        QVERIFY(!suppressed.playSound);
        QVERIFY(suppressed.title.isEmpty());
        QVERIFY(suppressed.body.isEmpty());
    }

    void loggedOutClearsListAndPrompt()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(ignoreAndWait(ctl, kTroll));
        ctl.beginReport(kRoom, kEvent);
        QVERIFY(ctl.reportPromptActive());
        const int revBefore = ctl.revision();

        client.logout();
        QVERIFY(ctl.ignoredUsers().isEmpty());
        QVERIFY(!ctl.isIgnored(kTroll));
        QVERIFY(!ctl.reportPromptActive());
        QVERIFY(!ctl.busy());
        QVERIFY(ctl.revision() > revBefore);
    }

    void everyDestructiveActionAsksBeforeItActs()
    {
        struct Case {
            const char *file;
            const char *anchor;
            const char *mustNotCallDirectly;
            const char *confirmation;
        };
        const QVector<Case> cases{
            { "/MessageDelegate.qml", "text: qsTr(\"Delete\")",
              "redactEvent(root.menuEventId)", "root.deleteThisMessage()" },
            { "/MessageDelegate.qml", "removeEditsMenuItem",
              "pane.composer.removeEdits(root.menuEventId)", "confirmDestructive" },
            { "/MessageDelegate.qml", "endPollMenuItem",
              "onTriggered: pane.composer.endPoll(", "confirmDestructive" },
            { "/MemberProfilePopover.qml", "profileRoleButton_",
              "onClicked: app.roomInfo.setMemberPowerLevel", "roleConfirm.openFor" },
            { "/RoomInfoPanel.qml", "roomInfoRemoveWidgetButton",
              "onClicked: app.widgets.removeWidget(widgetRow.index)",
              "removeWidgetConfirm.openFor" },
        };
        for (const Case &c : cases) {
            QFile file(QStringLiteral(QML_DIR) + QLatin1String(c.file));
            QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.fileName()));
            const QString source = QString::fromUtf8(file.readAll());
            const int at = source.indexOf(QString::fromLatin1(c.anchor));
            QVERIFY2(at > 0,
                     qPrintable(QStringLiteral("%1: anchor %2 is gone, so this "
                                               "contract guards nothing")
                                    .arg(QLatin1String(c.file),
                                         QLatin1String(c.anchor))));
            const QString body = source.mid(at, 3000);
            QVERIFY2(!body.contains(QString::fromLatin1(c.mustNotCallDirectly)),
                     qPrintable(QStringLiteral("%1: %2 still acts straight "
                                               "from its trigger, with no "
                                               "confirmation in front of it")
                                    .arg(QLatin1String(c.file),
                                         QLatin1String(c.anchor))));
            QVERIFY2(body.contains(QString::fromLatin1(c.confirmation)),
                     qPrintable(QStringLiteral("%1: %2 does not route through "
                                               "a confirmation")
                                    .arg(QLatin1String(c.file),
                                         QLatin1String(c.anchor))));
        }

        QFile del(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY2(del.open(QIODevice::ReadOnly), qPrintable(del.fileName()));
        const QString src = QString::fromUtf8(del.readAll());
        const int fn = src.indexOf(QStringLiteral("function deleteThisMessage()"));
        QVERIFY2(fn > 0, "deleteThisMessage() is gone, so Delete's route is unchecked");
        const int fnOpen = src.indexOf(QLatin1Char('{'), fn);
        int d = 0, fnClose = -1;
        for (int i = fnOpen; i < src.size(); ++i) {
            if (src.at(i) == QLatin1Char('{'))
                ++d;
            else if (src.at(i) == QLatin1Char('}') && --d == 0) {
                fnClose = i;
                break;
            }
        }
        QVERIFY2(fnClose > fnOpen, "deleteThisMessage() is unbalanced");
        const QString fnBody = src.mid(fnOpen, fnClose - fnOpen + 1);
        const int redactions = fnBody.count(QStringLiteral("redactEvent("));
        QVERIFY2(redactions >= 1, "deleteThisMessage() no longer redacts");
        QCOMPARE(fnBody.count(QStringLiteral(
                     "function(reason) { root.timelineModel.redactEvent(id, reason) }")),
                 redactions);
        QCOMPARE(fnBody.count(QStringLiteral("confirmDestructive(")), redactions);
        QVERIFY2(src.contains(QStringLiteral(
                     "case \"timeline.deleteMessage\":\n"
                     "            if (root.bulkSelectionMode)\n"
                     "                app.bulkRedaction.toggle(root.menuEventId, root.canRedactOthers)\n"
                     "            else\n"
                     "                deleteThisMessage()")),
                 "the Delete hotkey no longer goes through deleteThisMessage()");
        QVERIFY2(!src.contains(QStringLiteral("case \"timeline.deleteMessage\": root.timelineModel.redactEvent")),
                 "the Delete hotkey redacts without asking");
    }

    void aThreadNotificationDoesNotJumpToAnEventTheTimelineHides()
    {
        QFile file(QStringLiteral(QML_DIR "/Main.qml"));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.fileName()));
        const QString source = QString::fromUtf8(file.readAll());

        const int at = source.indexOf(QStringLiteral("onNotificationOpenRequested"));
        QVERIFY2(at > 0, "the notification click handler is gone");
        const int open = source.indexOf(QLatin1Char('{'), at);
        QVERIFY2(open > at, "the handler has no body");
        int depth = 0;
        int close = -1;
        for (int i = open; i < source.size(); ++i) {
            if (source.at(i) == QLatin1Char('{'))
                ++depth;
            else if (source.at(i) == QLatin1Char('}') && --depth == 0) {
                close = i;
                break;
            }
        }
        QVERIFY2(close > open, "the handler's body is unbalanced");
        const QString body = source.mid(open, close - open + 1);
        QVERIFY2(!body.contains(QStringLiteral("jumpToEvent(target)")),
                 "the single-target form is back, so a threaded event id can "
                 "reach the room timeline's jump again — it cannot find one");
        QVERIFY2(!body.contains(QStringLiteral("revealIfLoaded(eventId)")),
                 "the reply id is handed to the room timeline, which hides "
                 "threaded events and can never hold it");
        QVERIFY2(body.contains(QStringLiteral("revealIfLoaded(threadRootId)")),
                 "the thread root is not revealed from the loaded timeline");
        QVERIFY2(!body.contains(QStringLiteral("jumpToEvent(threadRootId)")),
                 "the thread root is still handed to jumpToEvent, which is "
                 "allowed to paginate for it: that is the runaway backward "
                 "scroll");
        QVERIFY2(body.contains(QStringLiteral("jumpToEvent(eventId)")),
                 "an ordinary notification no longer jumps to the message it "
                 "was raised for");
        const int inlineAt = body.indexOf(QStringLiteral("threadRepliesInline === true"));
        QVERIFY2(inlineAt >= 0, "the inline-thread notification branch is gone");
        const int narrow = body.indexOf(QStringLiteral("app.showThread("), inlineAt);
        const int inlineJump = body.indexOf(QStringLiteral("jumpToEvent(eventId)"), inlineAt);
        const int inlineRet = body.indexOf(QStringLiteral("return"), inlineJump);
        QVERIFY2(narrow > inlineAt && inlineJump > narrow && inlineRet > inlineJump,
                 "the inline branch must narrow to the thread, then jump, then return");
        const int panelAt = body.indexOf(QStringLiteral("if (inThread)"), inlineRet);
        QVERIFY2(panelAt > inlineRet, "the panel-mode thread branch is gone");
        const int thread = body.lastIndexOf(QStringLiteral("if (inThread)"));
        QVERIFY2(thread >= 0, "the thread branch is gone");
        const int otherwise = body.indexOf(QStringLiteral("} else if ("), thread);
        QVERIFY2(otherwise > thread,
                 "the room-timeline jump is no longer the ELSE of the thread "
                 "branch, so a thread reply can reach it again");
        QVERIFY2(body.lastIndexOf(QStringLiteral("jumpToEvent(eventId)")) > otherwise,
                 "jumpToEvent(eventId) is not inside that else branch");
    }

    void theReportOutcomeReachesAScreen()
    {
        QFile file(QStringLiteral(QML_DIR "/Main.qml"));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.fileName()));
        const QString source = QString::fromUtf8(file.readAll());

        const int handler = source.indexOf(QStringLiteral("onReportFinished"));
        QVERIFY2(handler > 0,
                 "no surface listens to ModerationController::reportFinished, "
                 "so a submitted report never tells the user whether the "
                 "server accepted it, refused it or lost it");
        const QString body = source.mid(handler, 400);
        QVERIFY2(body.contains(QStringLiteral("pinNotice.show")),
                 "the report outcome is received and then dropped without "
                 "being shown");
        QVERIFY2(body.contains(QStringLiteral("pinNotice.show(message, !ok)")),
                 "the handler no longer passes the outcome straight through, "
                 "so it either reports one outcome only (a silent success is "
                 "indistinguishable from a dead menu item) or invents wording "
                 "that can drift from the controller's own");
    }

    void guidedDraftSendsNothingBeforeSubmit()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            items.append(reported);
            ReportEvidenceItem extra;
            extra.eventId = QStringLiteral("$ev2:mock.local");
            extra.permalink = QStringLiteral("https://m/$ev2");
            extra.sender = kTroll;
            extra.preview = QStringLiteral("Troll: more");
            extra.text = QStringLiteral("more words");
            items.append(extra);
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("kind")).toString(),
                 QStringLiteral("message"));
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setEvidence({ QStringLiteral("$ev2:mock.local") });
        ctl.setIncludeText(true);
        ctl.setNote(QStringLiteral("please look"));
        QCOMPARE(client.mockReportCallCount, 0);

        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("category")).toString(),
                 QStringLiteral("harassment"));
        QVERIFY(draft.value(QStringLiteral("includeText")).toBool());
        QVERIFY(draft.value(QStringLiteral("previewText")).toString()
                    .contains(QStringLiteral("more words")));
        QCOMPARE(draft.value(QStringLiteral("evidence")).toList().size(), 2);

        ctl.cancelReport();
        QCOMPARE(client.mockReportCallCount, 0);
        QVERIFY(ctl.reportDraft().isEmpty());
        QVERIFY(!ctl.reportPromptActive());
    }

    void guidedMessageReportSendsOneComposedRequest()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.senderName = QStringLiteral("Troll");
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            items.append(reported);
            ReportEvidenceItem extra;
            extra.eventId = QStringLiteral("$ev2:mock.local");
            extra.permalink = QStringLiteral("https://m/$ev2");
            extra.sender = kTroll;
            extra.senderName = QStringLiteral("Troll");
            extra.preview = QStringLiteral("Troll: more");
            extra.text = QStringLiteral("more words");
            items.append(extra);
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setEvidence({ QStringLiteral("$ev2:mock.local") });
        ctl.setIncludeText(true);
        ctl.setNote(QStringLiteral("please look"));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("target")).toString(),
                 QStringLiteral("Troll"));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("targetPreview")).toString(),
                 QStringLiteral("Troll: bad words"));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 1);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("sending"));
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QVERIFY(finished.at(0).at(0).toBool());
        QCOMPARE(client.mockReportReasons.size(), 1);
        const QString reason = client.mockReportReasons.at(0);
        QVERIFY(reason.startsWith(QStringLiteral("Category: Harassment")));
        QVERIFY(reason.contains(QStringLiteral("Note: please look")));
        QVERIFY(reason.contains(QStringLiteral("https://m/$ev2")));
        QVERIFY(reason.contains(QStringLiteral("\"bad words\"")));
        QVERIFY(reason.contains(QStringLiteral("\"more words\"")));
        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));
        QCOMPARE(draft.value(QStringLiteral("previewText")).toString(), reason);
        QVERIFY(draft.value(QStringLiteral("canIgnore")).toBool());
        QCOMPARE(draft.value(QStringLiteral("ignoreUserId")).toString(), kTroll);
    }

    void evidenceExclusionReasonsAreShownAndUnselectable()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad");
            reported.text = QStringLiteral("bad");
            items.append(reported);
            const auto excluded = [](const QString &id, const QString &reason) {
                ReportEvidenceItem item;
                item.eventId = id;
                item.permalink = QStringLiteral("https://m/") + id;
                item.preview = id;
                item.includable = false;
                item.reason = reason;
                return item;
            };
            items.append(excluded(QStringLiteral("$gone"), QStringLiteral("removed")));
            items.append(excluded(QStringLiteral("$crypt"),
                                  QStringLiteral("not_decrypted")));
            items.append(excluded(QStringLiteral("$local"),
                                  QStringLiteral("not_sent")));
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setEvidence({ QStringLiteral("$gone"), QStringLiteral("$crypt"),
                          QStringLiteral("$local") });

        const QVariantList evidence =
            ctl.reportDraft().value(QStringLiteral("evidence")).toList();
        QCOMPARE(evidence.size(), 4);
        QCOMPARE(evidence.at(1).toMap().value(QStringLiteral("reason")).toString(),
                 QStringLiteral("removed"));
        QCOMPARE(evidence.at(2).toMap().value(QStringLiteral("reason")).toString(),
                 QStringLiteral("not_decrypted"));
        QCOMPARE(evidence.at(3).toMap().value(QStringLiteral("reason")).toString(),
                 QStringLiteral("not_sent"));
        QVERIFY(!evidence.at(1).toMap().value(QStringLiteral("included")).toBool());
        const QString preview =
            ctl.reportDraft().value(QStringLiteral("previewText")).toString();
        QVERIFY(!preview.contains(QStringLiteral("$gone")));
        QVERIFY(!preview.contains(QStringLiteral("$crypt")));
        QVERIFY(!preview.contains(QStringLiteral("$local")));
    }

    void evidenceSelectionIsCappedAtFourExtras()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            items.append(reported);
            for (int i = 0; i < 10; ++i) {
                ReportEvidenceItem item;
                item.eventId = QStringLiteral("$e%1").arg(i);
                item.permalink = QStringLiteral("https://m/$e%1").arg(i);
                items.append(item);
            }
            return items;
        });
        QStringList extras;
        for (int i = 0; i < 10; ++i)
            extras.append(QStringLiteral("$e%1").arg(i));
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setEvidence(extras);
        int included = 0;
        for (const QVariant &entry :
             ctl.reportDraft().value(QStringLiteral("evidence")).toList()) {
            if (entry.toMap().value(QStringLiteral("included")).toBool())
                ++included;
        }
        QCOMPARE(included, 5);
    }

    void fallbackEvidenceCarriesItsLinkWithoutASource()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));

        const QVariantList evidence =
            ctl.reportDraft().value(QStringLiteral("evidence")).toList();
        QCOMPARE(evidence.size(), 1);
        QVERIFY(!evidence.first().toMap()
                     .value(QStringLiteral("permalink")).toString().isEmpty());
        const QString preview =
            ctl.reportDraft().value(QStringLiteral("previewText")).toString();
        QVERIFY(preview.contains(QStringLiteral("https://matrix.to/#/")));
        QVERIFY(preview.contains(kEvent));
        QVERIFY2(!preview.contains(QStringLiteral("1.  (reported)")),
                 "the reported entry has no link");
    }

    void noteIsCappedAtOneThousandCharacters()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setNote(QString(1200, QLatin1Char('n')));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("note")).toString().size(),
                 1000);
    }

    void roomAndUserReportsUseTheirOwnRequests()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(ctl.roomReportSupported());
        QVERIFY(ctl.userReportSupported());

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.beginRoomReport(kRoom);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QVERIFY(finished.at(0).at(0).toBool());
        QCOMPARE(client.mockReportCallCount, 1);
        QVERIFY(client.mockReportReasons.at(0).startsWith(
            QStringLiteral("Category: Spam")));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));

        ctl.beginUserReport(kTroll, kRoom);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 2);
        QCOMPARE(client.mockReportCallCount, 2);
        QVERIFY(client.mockReportReasons.at(1).startsWith(
            QStringLiteral("Category: Harassment")));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("kind")).toString(),
                 QStringLiteral("user"));
    }

    void targetSummaryShowsNamesAndTheMessagePreview()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);

        ctl.beginRoomReport(QStringLiteral("!general:mock.local"));
        QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("target")).toString(),
                 QStringLiteral("General"));
        QCOMPARE(draft.value(QStringLiteral("targetPreview")).toString(),
                 QStringLiteral("!general:mock.local"));
        ctl.cancelReport();

        ctl.beginUserReport(QStringLiteral("@bob:mock.local"),
                            QStringLiteral("!general:mock.local"));
        draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("target")).toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(draft.value(QStringLiteral("targetPreview")).toString(),
                 QStringLiteral("@bob:mock.local"));
        ctl.cancelReport();

        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            ReportEvidenceItem item;
            item.eventId = eventId;
            item.permalink = QStringLiteral("https://m/") + eventId;
            item.sender = kTroll;
            item.senderName = QStringLiteral("Troll");
            item.preview = QStringLiteral("Troll: bad words");
            item.text = QStringLiteral("bad words");
            return QList<ReportEvidenceItem>{ item };
        });
        ctl.beginMessageReport(kRoom, kEvent);
        draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("target")).toString(),
                 QStringLiteral("Troll"));
        QCOMPARE(draft.value(QStringLiteral("targetId")).toString(), kTroll);
        QCOMPARE(draft.value(QStringLiteral("targetPreview")).toString(),
                 QStringLiteral("Troll: bad words"));
    }

    void unsupportedRoomReportExplainsAndKeepsTheDraftForRetry()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("unsupported");
        ctl.beginRoomReport(kRoom);
        ctl.setCategory(QStringLiteral("spam"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QVERIFY(!finished.at(0).at(0).toBool());
        const QVariantMap failed = ctl.reportDraft();
        QCOMPARE(failed.value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QVERIFY(failed.value(QStringLiteral("error")).toString()
                    .contains(QStringLiteral("does not accept")));
        QCOMPARE(client.mockReportCallCount, 1);

        client.mockReportFailCategory.clear();
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 2);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));
    }

    void aRedactedQuoteIsDroppedFromThePreviewAndTheRequest()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            reported.encrypted = true;
            items.append(reported);
            ReportEvidenceItem extra;
            extra.eventId = QStringLiteral("$ev2:mock.local");
            extra.permalink = QStringLiteral("https://m/$ev2");
            extra.sender = kTroll;
            extra.preview = QStringLiteral("Troll: secret quote");
            extra.encrypted = true;
            extra.text = QStringLiteral("secret quote");
            items.append(extra);
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setEvidence({ QStringLiteral("$ev2:mock.local") });
        ctl.setIncludeText(true);
        QVERIFY(ctl.reportDraft().value(QStringLiteral("previewText")).toString()
                    .contains(QStringLiteral("secret quote")));

        Q_EMIT client.eventRedacted(kRoom,
                                    QStringLiteral("$ev2:mock.local"));
        const QVariantMap refreshed = ctl.reportDraft();
        QVERIFY2(!refreshed.value(QStringLiteral("previewText")).toString()
                      .contains(QStringLiteral("secret quote")),
                 "the stale quote survived the source redaction");
        QVariantMap extra;
        for (const QVariant &entry :
             refreshed.value(QStringLiteral("evidence")).toList()) {
            if (entry.toMap().value(QStringLiteral("eventId")).toString()
                == QStringLiteral("$ev2:mock.local")) {
                extra = entry.toMap();
            }
        }
        QVERIFY(!extra.value(QStringLiteral("included")).toBool());

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        const QString sent = client.mockReportReasons.at(0);
        QVERIFY2(!sent.contains(QStringLiteral("secret quote")),
                 "the one request still carried the redacted quote");
        QVERIFY(!sent.contains(QStringLiteral("https://m/$ev2")));
        QVERIFY(sent.contains(QStringLiteral("bad words")));
        QVERIFY(sent.contains(kEvent));
    }

    void aRedactedPrimaryKeepsItsLinkWithoutTheQuote()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            reported.encrypted = true;
            items.append(reported);
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setIncludeText(true);
        QVERIFY(ctl.reportDraft().value(QStringLiteral("previewText")).toString()
                    .contains(QStringLiteral("bad words")));

        Q_EMIT client.eventRedacted(kRoom, kEvent);
        const QVariantMap refreshed = ctl.reportDraft();
        const QString preview =
            refreshed.value(QStringLiteral("previewText")).toString();
        QVERIFY2(!preview.contains(QStringLiteral("bad words")),
                 "the redacted primary kept its decrypted quote");
        QVERIFY(preview.contains(kEvent));
        QVERIFY(preview.contains(QStringLiteral("(reported)")));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        const QString sent = client.mockReportReasons.at(0);
        QVERIFY2(!sent.contains(QStringLiteral("bad words")),
                 "the one request still carried the redacted primary quote");
        QVERIFY(sent.contains(kEvent));
        QVERIFY(sent.contains(QStringLiteral("(reported)")));
    }

    void aRedactionWithoutADraftStaysRedactedInTheNextDraft()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            items.append(reported);
            ReportEvidenceItem extra;
            extra.eventId = QStringLiteral("$ev2:mock.local");
            extra.permalink = QStringLiteral("https://m/$ev2");
            extra.sender = kTroll;
            extra.preview = QStringLiteral("Troll: secret quote");
            extra.text = QStringLiteral("secret quote");
            items.append(extra);
            return items;
        });

        Q_EMIT client.eventRedacted(kRoom, kEvent);
        Q_EMIT client.eventRedacted(kRoom,
                                    QStringLiteral("$ev2:mock.local"));
        QVERIFY(ctl.reportDraft().isEmpty());

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setEvidence({ QStringLiteral("$ev2:mock.local") });
        ctl.setIncludeText(true);
        const QString preview =
            ctl.reportDraft().value(QStringLiteral("previewText")).toString();
        QVERIFY2(!preview.contains(QStringLiteral("bad words")),
                 "a redaction before the draft reopened was forgotten");
        QVERIFY2(!preview.contains(QStringLiteral("secret quote")),
                 "a context redaction before the draft was forgotten");
        QVERIFY(preview.contains(kEvent));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        const QString reason = client.mockReportReasons.at(0);
        QVERIFY(!reason.contains(QStringLiteral("bad words")));
        QVERIFY(!reason.contains(QStringLiteral("secret quote")));
        QVERIFY(reason.contains(kEvent));

        client.logout();
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setIncludeText(true);
        QVERIFY2(ctl.reportDraft().value(QStringLiteral("previewText"))
                     .toString().contains(QStringLiteral("bad words")),
                 "a signed-out session kept its redaction memory");
        ctl.cancelReport();
    }

    void anUncertainReportIsNotOfferedAgain()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("uncertain");

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(),
                 QStringLiteral("uncertain"));
        QVERIFY(draft.value(QStringLiteral("error")).toString()
                    .contains(QStringLiteral("may already")));
        QVERIFY(!draft.value(QStringLiteral("canReportMessageInstead")).toBool());

        ctl.submitReportDraft();
        QTest::qWait(80);
        QCOMPARE(client.mockReportCallCount, 1);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("uncertain"));
    }

    void anOverBudgetReportIsBlockedAtSend()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            const auto make = [](const QString &id) {
                ReportEvidenceItem item;
                item.eventId = id;
                item.permalink = QStringLiteral("https://m/")
                    + QString(900, QLatin1Char('x')) + QStringLiteral("/") + id;
                item.text = QStringLiteral("quote");
                item.includable = true;
                return item;
            };
            items.append(make(eventId));
            for (int i = 0; i < 4; ++i)
                items.append(make(QStringLiteral("$e%1:mock.local").arg(i)));
            return items;
        });
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setNote(QString(1000, QLatin1Char('n')));
        ctl.setEvidence({ QStringLiteral("$e0:mock.local"),
                          QStringLiteral("$e1:mock.local"),
                          QStringLiteral("$e2:mock.local"),
                          QStringLiteral("$e3:mock.local") });

        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 0);
        QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(),
                 QStringLiteral("editing"));
        QVERIFY2(draft.value(QStringLiteral("error")).toString()
                     .contains(QStringLiteral("too much evidence")),
                 "the over-budget report did not explain the block");

        ctl.setEvidence({});
        QVERIFY(ctl.reportDraft().value(QStringLiteral("error")).toString().isEmpty());
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        QVERIFY(client.mockReportReasons.at(0).size() <= 4000);
        QVERIFY(client.mockReportReasons.at(0).contains(kEvent));
    }

    void anInvalidPrimaryLinkIsRefused()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/")
                + QString(5000, QLatin1Char('p'));
            reported.includable = true;
            items.append(reported);
            return items;
        });
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 0);
        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(),
                 QStringLiteral("editing"));
        QVERIFY2(draft.value(QStringLiteral("error")).toString()
                     .contains(QStringLiteral("link is too long")),
                 "an unfittable primary link was not refused");
    }

    void aConfirmedRefusalCanBeRetried()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("forbidden");

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));

        client.mockReportFailCategory.clear();
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 2);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));
    }

    void lockingClearsTheDraftWithoutSending()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setNote(QStringLiteral("pending"));
        QVERIFY(!ctl.reportDraft().isEmpty());

        QVERIFY(QMetaObject::invokeMethod(&ctl, "clearForLock"));
        QVERIFY(ctl.reportDraft().isEmpty());
        QVERIFY(!ctl.reportPromptActive());
        QVERIFY(!ctl.busy());
        QCOMPARE(client.mockReportCallCount, 0);
    }

    void aLockedInFlightReportKeepsTheGuardUntilItsResult()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockHoldReportResultsForTest = true;
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("harassment"));
        ctl.setNote(QStringLiteral("secret note"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 1);
        QVERIFY(ctl.busy());

        QVERIFY(QMetaObject::invokeMethod(&ctl, "clearForLock"));
        QVERIFY(ctl.reportDraft().isEmpty());
        QVERIFY2(ctl.busy(),
                 "the in-flight guard vanished with the locked draft");
        ctl.beginMessageReport(kRoom, kEvent);
        QVERIFY2(ctl.reportDraft().isEmpty(),
                 "a second report started while the first was in flight");
        QCOMPARE(client.mockReportCallCount, 1);

        client.releaseHeldReportResultForTest();
        QTRY_VERIFY_WITH_TIMEOUT(!ctl.busy(), 2000);
        QVERIFY(ctl.reportDraft().isEmpty());
        QVERIFY(!ctl.reportPromptActive());
        QCOMPARE(finished.size(), 0);

        ctl.beginMessageReport(kRoom, kEvent);
        QVERIFY(!ctl.reportDraft().isEmpty());
        QVERIFY2(ctl.reportDraft().value(QStringLiteral("note"))
                     .toString().isEmpty(),
                 "the cleared note returned with the next draft");
        QCOMPARE(client.mockReportCallCount, 1);
        ctl.cancelReport();
    }

    void changedEvidenceNeedsAFreshSend()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        bool redacted = false;
        ctl.setEvidenceSource([&redacted](const QString &,
                                          const QString &eventId) {
            QList<ReportEvidenceItem> items;
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.text = QStringLiteral("bad words");
            items.append(reported);
            ReportEvidenceItem extra;
            extra.eventId = QStringLiteral("$ev2:mock.local");
            extra.permalink = QStringLiteral("https://m/$ev2");
            extra.text = redacted ? QString() : QStringLiteral("secret quote");
            extra.includable = !redacted;
            extra.reason = redacted ? QStringLiteral("removed") : QString();
            items.append(extra);
            return items;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setEvidence({ QStringLiteral("$ev2:mock.local") });
        ctl.setIncludeText(true);

        redacted = true;
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 0);
        QVERIFY2(!ctl.reportDraft().value(QStringLiteral("previewText")).toString()
                      .contains(QStringLiteral("secret quote")),
                 "the preview kept the redacted quote after revalidation");

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportCallCount, 1);
        QVERIFY2(!client.mockReportReasons.at(0)
                      .contains(QStringLiteral("secret quote")),
                 "a stale quote reached the retried request");
    }

    void unsupportedUserReportOffersTheMessageFallbackOnlyWithContext()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("unsupported");

        QVERIFY(QMetaObject::invokeMethod(
            &ctl, "beginUserReport",
            Q_ARG(QString, kTroll), Q_ARG(QString, kRoom),
            Q_ARG(QString, kEvent)));
        ctl.setCategory(QStringLiteral("harassment"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QVERIFY(ctl.reportDraft()
                    .value(QStringLiteral("canReportMessageInstead")).toBool());
        QCOMPARE(client.mockReportCallCount, 1);

        QVERIFY(QMetaObject::invokeMethod(&ctl, "reportMessageInstead"));
        const QVariantMap fallback = ctl.reportDraft();
        QCOMPARE(fallback.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("message"));
        QCOMPARE(fallback.value(QStringLiteral("eventId")).toString(), kEvent);
        QCOMPARE(fallback.value(QStringLiteral("state")).toString(),
                 QStringLiteral("editing"));
        QCOMPARE(client.mockReportCallCount, 1);

        client.mockReportFailCategory = QStringLiteral("unsupported");
        ctl.beginUserReport(kTroll, kRoom);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QVERIFY2(!ctl.reportDraft()
                      .value(QStringLiteral("canReportMessageInstead")).toBool(),
                 "a report without a message context offered a fallback");
        QCOMPARE(client.mockReportCallCount, 2);
    }

    void draftIsClearedOnLogoutAndAccountChange()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setNote(QStringLiteral("secret plan"));
        QVERIFY(!ctl.reportDraft().isEmpty());

        ctl.resetForAccountChange();
        QVERIFY(ctl.reportDraft().isEmpty());
        QVERIFY(!ctl.reportPromptActive());

        ctl.beginMessageReport(kRoom, kEvent);
        QVERIFY(!ctl.reportDraft().isEmpty());
        client.logout();
        QVERIFY(ctl.reportDraft().isEmpty());
    }

    void beginReportIsTheMessageAlias()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginReport(kRoom, kEvent);
        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("message"));
        QCOMPARE(draft.value(QStringLiteral("roomId")).toString(), kRoom);
        QCOMPARE(draft.value(QStringLiteral("eventId")).toString(), kEvent);
        QVERIFY(draft.value(QStringLiteral("includeText")).toBool() == false);
        QVERIFY(draft.value(QStringLiteral("state")).toString()
                    == QStringLiteral("editing"));
        ctl.cancelReport();
    }

    void roomAndUserReportFollowServerSupport()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockRoomReportSupported = false;
        client.mockUserReportSupported = false;
        ModerationController ctl;
        ctl.setClient(&client);
        QVERIFY(!ctl.roomReportSupported());
        QVERIFY(!ctl.userReportSupported());

        ctl.beginRoomReport(kRoom);
        QVERIFY(ctl.reportDraft().isEmpty());
        ctl.beginUserReport(kTroll, kRoom);
        QVERIFY(ctl.reportDraft().isEmpty());

        client.mockRoomReportSupported = true;
        client.mockUserReportSupported = true;
        QSignalSpy state(&ctl, &ModerationController::stateChanged);
        client.mockEmitReportSupportChanged();
        QCOMPARE(state.size(), 1);
        QVERIFY(ctl.roomReportSupported());
        QVERIFY(ctl.userReportSupported());

        ctl.beginRoomReport(kRoom);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("kind")).toString(),
                 QStringLiteral("room"));
    }

    void requestPreviewListsExactFields()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: bad words");
            reported.text = QStringLiteral("bad words");
            return QList<ReportEvidenceItem>{ reported };
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setIncludeText(true);

        const QVariantMap draft = ctl.reportDraft();
        const QVariantList request =
            draft.value(QStringLiteral("request")).toList();
        QStringList labels;
        for (const QVariant &row : request)
            labels.append(row.toMap().value(QStringLiteral("label")).toString());
        QCOMPARE(labels, (QStringList{ QStringLiteral("Recipient"),
                                       QStringLiteral("Report type"),
                                       QStringLiteral("Room ID"),
                                       QStringLiteral("Event ID"),
                                       QStringLiteral("Reason") }));
        QCOMPARE(request.at(0).toMap().value(QStringLiteral("value")).toString(),
                 QStringLiteral("Administrators of mock.local"));
        QCOMPARE(request.at(1).toMap().value(QStringLiteral("value")).toString(),
                 QStringLiteral("Message"));
        QCOMPARE(request.at(2).toMap().value(QStringLiteral("value")).toString(),
                 kRoom);
        QCOMPARE(request.at(3).toMap().value(QStringLiteral("value")).toString(),
                 kEvent);
        const QString reason =
            request.at(4).toMap().value(QStringLiteral("value")).toString();
        QCOMPARE(reason,
                 draft.value(QStringLiteral("previewText")).toString());
        QVERIFY(reason.contains(QStringLiteral("\"bad words\"")));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportReasons.size(), 1);
        QCOMPARE(client.mockReportReasons.last(), reason);
    }

    void retryResendsIdenticalReason()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("network");

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setNote(QStringLiteral("keep this"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QCOMPARE(client.mockReportReasons.size(), 1);
        const QString first = client.mockReportReasons.at(0);
        const QVariantList request =
            ctl.reportDraft().value(QStringLiteral("request")).toList();
        QVERIFY(!request.isEmpty());
        QCOMPARE(request.last().toMap().value(QStringLiteral("value")).toString(),
                 first);

        client.mockReportFailCategory.clear();
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 2);
        QVERIFY(finished.at(1).at(0).toBool());
        QCOMPARE(client.mockReportReasons.size(), 2);
        QCOMPARE(client.mockReportReasons.at(1), first);
    }

    void retryEmissionReflectsRevalidatedDraft()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("network");

        QString evidenceText = QStringLiteral("first words");
        ctl.setEvidenceSource([&evidenceText](const QString &,
                                              const QString &eventId) {
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("Troll: words");
            reported.text = evidenceText;
            return QList<ReportEvidenceItem>{ reported };
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setIncludeText(true);

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        QCOMPARE(client.mockReportCallCount, 1);
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));

        QString emittedState;
        QString emittedPreview;
        const auto captureConnection = QObject::connect(
            &ctl, &ModerationController::reportDraftChanged, &ctl,
            [&ctl, &emittedState, &emittedPreview] {
                const QVariantMap draft = ctl.reportDraft();
                emittedState =
                    draft.value(QStringLiteral("state")).toString();
                emittedPreview =
                    draft.value(QStringLiteral("previewText")).toString();
            });

        evidenceText = QStringLiteral("second words");
        ctl.submitReportDraft();

        QCOMPARE(client.mockReportCallCount, 1);
        const QVariantMap editing = ctl.reportDraft();
        QCOMPARE(editing.value(QStringLiteral("state")).toString(),
                 QStringLiteral("editing"));
        const QString preview =
            editing.value(QStringLiteral("previewText")).toString();
        QVERIFY(preview.contains(QStringLiteral("\"second words\"")));
        QCOMPARE(emittedState, QStringLiteral("editing"));
        QCOMPARE(emittedPreview, preview);
        QObject::disconnect(captureConnection);

        client.mockReportFailCategory.clear();
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 2);
        QVERIFY(finished.at(1).at(0).toBool());
        QCOMPARE(client.mockReportReasons.last(), preview);
    }

    void editingAfterFailureReturnsToEditing()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("network");

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setNote(QStringLiteral("old"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));

        ctl.setNote(QStringLiteral("new"));
        const QVariantMap draft = ctl.reportDraft();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(),
                 QStringLiteral("editing"));
        const QString preview = draft.value(QStringLiteral("previewText")).toString();
        QVERIFY(preview.contains(QStringLiteral("Note: new")));
        QVERIFY(!preview.contains(QStringLiteral("Note: old")));

        client.mockReportFailCategory.clear();
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 2);
        QCOMPARE(client.mockReportReasons.size(), 2);
        QVERIFY(client.mockReportReasons.last().contains(
            QStringLiteral("Note: new")));
    }

    void sendIsIgnoredWhileSendingOrSent()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 1);
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(ctl.reportDraft().value(QStringLiteral("state")).toString(),
                 QStringLiteral("sent"));

        ctl.submitReportDraft();
        QTest::qWait(50);
        QCOMPARE(client.mockReportCallCount, 1);
    }

    void lateResultAfterAccountChangeIsDropped()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QCOMPARE(client.mockReportCallCount, 1);
        ctl.resetForAccountChange();
        QVERIFY(ctl.reportDraft().isEmpty());

        QTest::qWait(100);
        QCOMPARE(finished.size(), 0);
        QVERIFY(ctl.reportDraft().isEmpty());
    }

    void networkFailureSaysItMayHaveArrived()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        client.mockReportFailCategory = QStringLiteral("network");

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(finished.size(), 1);
        QVERIFY(!finished.at(0).at(0).toBool());
        const QString warning =
            QStringLiteral("The server may still have received it.");
        QVERIFY(ctl.reportDraft().value(QStringLiteral("error")).toString()
                    .contains(warning));
        QVERIFY(finished.at(0).at(1).toString().contains(warning));
    }

    void draftHasNoIgnoreCoupling()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        QSignalSpy ignored(&ctl, &ModerationController::ignoreActionFinished);

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        QVERIFY(!ctl.reportDraft().value(QStringLiteral("canIgnore")).toBool());
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));

        ctl.beginRoomReport(kRoom);
        ctl.setCategory(QStringLiteral("spam"));
        QVERIFY(!ctl.reportDraft().value(QStringLiteral("canIgnore")).toBool());
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));

        ctl.beginUserReport(kTroll, kRoom);
        ctl.setCategory(QStringLiteral("harassment"));
        QVERIFY(!ctl.reportDraft().value(QStringLiteral("canIgnore")).toBool());
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));

        QCOMPARE(finished.size(), 3);
        QCOMPARE(client.mockIgnoreCallCount, 0);
        QCOMPARE(ignored.size(), 0);
    }

    void excludedPrimaryKeepsReferenceWithoutQuote()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.preview = QStringLiteral("removed row");
            reported.text = QStringLiteral("secret quote");
            reported.includable = false;
            reported.reason = QStringLiteral("removed");
            return QList<ReportEvidenceItem>{ reported };
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setIncludeText(true);
        const QString preview =
            ctl.reportDraft().value(QStringLiteral("previewText")).toString();
        QVERIFY(preview.contains(QStringLiteral("https://m/%1").arg(kEvent)));
        QVERIFY(preview.contains(QStringLiteral("(reported)")));
        QVERIFY(!preview.contains(QStringLiteral("secret quote")));
    }

    void reasonWithNulReachesTransportCanonicalized()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setEvidenceSource([](const QString &, const QString &eventId) {
            ReportEvidenceItem reported;
            reported.eventId = eventId;
            reported.permalink = QStringLiteral("https://m/%1").arg(eventId);
            reported.sender = kTroll;
            reported.text = QStringLiteral("bad") + QChar(0)
                + QStringLiteral("word");
            return QList<ReportEvidenceItem>{ reported };
        });

        ctl.beginMessageReport(kRoom, kEvent);
        ctl.setCategory(QStringLiteral("spam"));
        ctl.setIncludeText(true);
        ctl.setNote(QStringLiteral("note") + QChar(0) + QStringLiteral("end"));
        const QString preview =
            ctl.reportDraft().value(QStringLiteral("previewText")).toString();
        QVERIFY(!preview.contains(QChar(0)));
        QVERIFY(preview.contains(QStringLiteral("bad word")));
        QVERIFY(preview.contains(QStringLiteral("note end")));
        QVERIFY(preview.contains(QStringLiteral("Category: Spam")));

        QSignalSpy finished(&ctl, &ModerationController::reportFinished);
        ctl.submitReportDraft();
        QVERIFY(finished.wait(kSignalTimeoutMs));
        QCOMPARE(client.mockReportReasons.size(), 1);
        const QByteArray sent = client.mockReportReasons.last().toUtf8();
        QCOMPARE(sent, preview.toUtf8());
        QVERIFY(!sent.contains('\0'));
    }

    void encryptedFallbackUsesRoomLookup()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        ModerationController ctl;
        ctl.setClient(&client);
        ctl.setRoomEncryptedLookup([](const QString &roomId) {
            return roomId == kRoom;
        });

        ctl.beginMessageReport(kRoom, kEvent);
        QVERIFY(ctl.reportDraft().value(QStringLiteral("encrypted")).toBool());
    }

    void theGuidedDialogShowsTheExactPreviewAndIsKeyboardReachable()
    {
        QFile dialog(QStringLiteral(QML_DIR "/ReportDialog.qml"));
        QVERIFY2(dialog.open(QIODevice::ReadOnly), qPrintable(dialog.fileName()));
        const QString source = QString::fromUtf8(dialog.readAll());
        QVERIFY(source.contains(QStringLiteral("objectName: \"reportDialog\"")));
        QVERIFY(source.contains(QStringLiteral("Accessible.name")));
        QVERIFY(source.contains(QStringLiteral("closePolicy: root.dirty ? Popup.NoAutoClose")));
        QVERIFY(source.contains(QStringLiteral("Popup.CloseOnEscape")));
        QVERIFY(source.contains(QStringLiteral("reportRequestList")));
        QVERIFY(source.contains(QStringLiteral("reportReasonText")));
        QVERIFY(!source.contains(QStringLiteral("draft.previewText")));
        QVERIFY(source.contains(QStringLiteral("app.moderation.submitReportDraft()")));
        QVERIFY(source.contains(QStringLiteral("app.moderation.setEvidence(")));

        QFile main(QStringLiteral(QML_DIR "/Main.qml"));
        QVERIFY2(main.open(QIODevice::ReadOnly), qPrintable(main.fileName()));
        const QString mainSource = QString::fromUtf8(main.readAll());
        QVERIFY(mainSource.contains(QStringLiteral("ReportDialog {")));
        QVERIFY(!mainSource.contains(QStringLiteral("ReportMessageDialog")));
    }
};

QTEST_MAIN(ModerationTest)
#include "ModerationTest.moc"
