#include "PersonalNamesFixture.h"

#include "app/ForwardController.h"
#include "app/ReportEvidence.h"
#include "app/RoomInfoController.h"
#include "models/ActivityModel.h"
#include "models/MentionSuggestionModel.h"
#include "models/MentionTokenizer.h"
#include "models/QuickSwitcherModel.h"
#include "models/RoomExport.h"
#include "models/RoomExportHtml.h"
#include "models/RoomListModel.h"
#include "models/RoomPickerModel.h"
#include "models/TimelineModel.h"
#include "models/UserSearchModel.h"
#include "notifications/NotificationManager.h"
#include "profile/PersonalNames.h"
#include "summaries/SummarySource.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <memory>
#include <utility>

namespace {

const QString kMe = QStringLiteral("@me:example.org");
const QString kBob = QStringLiteral("@bob:example.org");
const QString kCarol = QStringLiteral("@carol:example.org");
const QString kDm = QStringLiteral("!dm:example.org");
const QString kTeam = QStringLiteral("!team:example.org");
const QString kTheirs = QStringLiteral("$theirs");
const QString kReply = QStringLiteral("$reply");
// Every personal name below starts with this.
const QString kSecret = QStringLiteral("Zorro");

QString flat(const QVariant &value)
{
    return QString::fromUtf8(
        QJsonDocument(QJsonObject::fromVariantMap({ { QStringLiteral("v"), value } }))
            .toJson(QJsonDocument::Compact));
}

TimelineEvent message(const QString &id, const QString &sender, const QString &body)
{
    TimelineEvent e;
    e.eventId = id;
    e.itemId = id;
    e.roomId = kDm;
    e.sender = sender;
    e.body = body;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(1700000000000);
    e.status = TimelineEvent::Sent;
    return e;
}

}

class PersonalNamesLeakTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        client = std::make_unique<PersonalNamesClient>();
        client->names = { { kMe, QStringLiteral("Me") }, { kBob, QStringLiteral("Bob") },
                          { kCarol, QStringLiteral("Carol") } };
        RoomInfo dm;
        dm.id = kDm;
        dm.name = QStringLiteral("Bob");
        dm.isDirect = true;
        dm.directUserId = kBob;
        dm.directUserIds = { kBob };
        dm.namePeerId = kBob;
        RoomInfo team;
        team.id = kTeam;
        team.name = QStringLiteral("Bob");
        team.isDirect = true;
        team.directUserId = kBob;
        team.directUserIds = { kBob };
        client->roomRows = { dm, team };

        TimelineEvent theirs = message(kTheirs, kBob, QStringLiteral("ask Carol"));
        theirs.senderDisplayName = QStringLiteral("Bob");
        theirs.formattedBody = QStringLiteral(
            "ask <a href=\"https://matrix.to/#/@carol:example.org\">Carol</a>");
        Reaction reaction;
        reaction.key = QStringLiteral("+1");
        reaction.count = 1;
        reaction.senders = { kBob };
        theirs.reactions = { reaction };
        theirs.isThreadRoot = true;
        theirs.threadLatestSender = kCarol;
        theirs.threadLatestSenderDisplayName = QStringLiteral("Carol");
        TimelineEvent reply = message(kReply, kMe, QStringLiteral("done"));
        reply.senderDisplayName = QStringLiteral("Me");
        reply.replyToEventId = kTheirs;
        reply.readBy = { ReadReceipt{ kBob, 1700000001000 } };
        reply.readByTotal = 1;
        client->events = { theirs, reply };
        client->typing = { kBob };

        names = std::make_unique<PersonalNames>();
        names->setClient(client.get());
        client->answer(PersonalNames::eventType(), true,
                       { { QStringLiteral("version"), 1 },
                         { QStringLiteral("names"),
                           QVariantMap{ { kBob, QStringLiteral("Zorro Bee") },
                                        { kCarol, QStringLiteral("Zorro Cee") } } } });
        lookup = [this](const QString &id) { return names->nameFor(id); };

        timeline = std::make_unique<TimelineModel>();
        timeline->setClient(client.get());
        timeline->setPersonalNames(lookup);
        timeline->setRoomId(kDm);
        rooms = std::make_unique<RoomListModel>();
        rooms->setPersonalNames(lookup);
        rooms->setClient(client.get());
        QCOMPARE(timeline->eventCount(), 2);
    }
    void cleanup()
    {
        rooms.reset();
        timeline.reset();
        names.reset();
        client.reset();
    }

    void theShownRolesCarryThePersonalName()
    {
        QCOMPARE(role(kTheirs, TimelineModel::ShownSenderNameRole).toString(),
                 QStringLiteral("Zorro Bee"));
        QCOMPARE(role(kReply, TimelineModel::ShownSenderNameRole).toString(),
                 QStringLiteral("Me"));
        QCOMPARE(role(kReply, TimelineModel::ShownReplyToSenderRole).toString(),
                 QStringLiteral("Zorro Bee"));
        QCOMPARE(role(kTheirs, TimelineModel::ShownThreadLatestSenderRole).toString(),
                 QStringLiteral("Zorro Cee"));
        const QVariantMap reaction =
            role(kTheirs, TimelineModel::ReactionsRole).toList().constFirst().toMap();
        QCOMPARE(reaction.value(QStringLiteral("shownReactorNames")).toStringList(),
                 QStringList{ QStringLiteral("Zorro Bee") });
        QCOMPARE(reaction.value(QStringLiteral("reactorNames")).toStringList(),
                 QStringList{ QStringLiteral("Bob") });
        QVERIFY(timeline->typingText().contains(QStringLiteral("Zorro Bee")));
        const QVariantMap readers = timeline->cumulativeReadersForEvent(kReply);
        const QVariantMap reader =
            readers.value(QStringLiteral("readers")).toList().constFirst().toMap();
        QCOMPARE(reader.value(QStringLiteral("shownName")).toString(),
                 QStringLiteral("Zorro Bee"));
        QCOMPARE(reader.value(QStringLiteral("displayName")).toString(),
                 QStringLiteral("Bob"));
    }

    void noOtherRoleCarriesIt()
    {
        const QSet<int> showing = {
            TimelineModel::ShownSenderNameRole, TimelineModel::ShownReplyToSenderRole,
            TimelineModel::ShownThreadLatestSenderRole, TimelineModel::ReactionsRole,
            TimelineModel::ReadReceiptsRole,
        };
        const QHash<int, QByteArray> roles = timeline->roleNames();
        int checked = 0;
        for (auto it = roles.cbegin(); it != roles.cend(); ++it) {
            if (showing.contains(it.key()))
                continue;
            for (int row = 0; row < timeline->rowCount(); ++row) {
                const QString text = flat(timeline->data(timeline->index(row), it.key()));
                QVERIFY2(!text.contains(kSecret), it.value().constData());
                ++checked;
            }
        }
        QVERIFY(checked > 100);
        QCOMPARE(role(kTheirs, TimelineModel::SenderDisplayNameRole).toString(),
                 QStringLiteral("Bob"));
        QVERIFY(role(kTheirs, TimelineModel::FormattedBodyRole).toString()
                    .contains(QStringLiteral("Carol")));
    }

    void copiesQuotesEditsAndReportsKeepThePublicName()
    {
        const QStringList ids = { kTheirs, kReply };
        const QString time = QStringLiteral("hh:mm");
        const QStringList texts = {
            timeline->copyTextForEvent(kTheirs),
            timeline->bodyTextForMessages(ids),
            timeline->plainTextForMessages(ids, time),
            timeline->quoteTextForEvent(kTheirs),
            timeline->quoteTextForParts(
                { QVariantMap{ { QStringLiteral("eventId"), kTheirs },
                               { QStringLiteral("text"), QStringLiteral("ask") } } }),
            timeline->sanitizedHtmlForEvent(kTheirs),
            timeline->visibleTextForEvent(kTheirs),
            timeline->accessibleTextForEvent(kTheirs),
            timeline->replyPreviewForEvent(kTheirs),
            flat(timeline->messageDetails(kTheirs)),
            flat(timeline->forwardSnapshotForEvent(kTheirs)),
            flat(timeline->repliesForEvent(kTheirs)),
            flat(timeline->readerRows()),
        };
        for (const QString &text : texts) {
            QVERIFY(!text.isEmpty());
            QVERIFY2(!text.contains(kSecret), qPrintable(text));
        }
        QVERIFY(texts.at(2).contains(QStringLiteral("Bob")));
        QVERIFY(texts.at(3).contains(QStringLiteral("Bob")));
        QVERIFY(texts.at(5).contains(QStringLiteral("Carol")));

        const QList<ReportEvidenceItem> evidence = reportEvidenceFrom(*timeline, kTheirs);
        QVERIFY(!evidence.isEmpty());
        bool named = false;
        for (const ReportEvidenceItem &item : evidence) {
            QVERIFY(!(item.senderName + item.preview + item.text).contains(kSecret));
            named = named || item.senderName == QLatin1String("Bob");
        }
        QVERIFY(named);
    }

    void aForwardWithItsSenderNamesThePublicOne()
    {
        QVariantMap snapshot = timeline->forwardSnapshotForEvent(kTheirs);
        snapshot.insert(QStringLiteral("sourceRoomName"),
                        rooms->findRoom(kDm).value(QStringLiteral("name")));
        ForwardController forward;
        forward.setClient(client.get());
        forward.setForwardMode(QStringLiteral("context"));
        forward.beginSelection(kDm, { snapshot });
        forward.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kTeam } } });
        QCOMPARE(client->sent.size(), 1);
        QVERIFY2(client->sent.constFirst().contains(QStringLiteral("Bob")),
                 qPrintable(client->sent.constFirst()));
        QVERIFY2(!client->sent.constFirst().contains(kSecret),
                 qPrintable(client->sent.constFirst()));
    }

    void aRoomPickedByThePersonalNameIsForwardedToWithoutIt()
    {
        Q_EMIT client->roomsChanged();
        QTRY_COMPARE(rooms->rowCount(), 2);
        RoomPickerModel picker;
        picker.setSourceModel(rooms.get());
        picker.setQuery(QStringLiteral("zorro"));
        QCOMPARE(picker.rowCount(), 1);
        const QString chosen = picker.roomIdAt(0);
        QCOMPARE(chosen, kDm);
        QVERIFY(!flat(picker.room(chosen)).contains(kSecret));
        QCOMPARE(picker.room(chosen).value(QStringLiteral("name")).toString(),
                 QStringLiteral("Bob"));
        // Shown as "Zorro Bee" and "Bob": nobody can mix them up.
        QVERIFY(picker.roomsNamedLike(chosen).isEmpty());
        picker.setQuery(QStringLiteral("bob"));
        QCOMPARE(picker.rowCount(), 2);

        QVariantMap snapshot = timeline->forwardSnapshotForEvent(kTheirs);
        snapshot.insert(QStringLiteral("sourceRoomName"),
                        picker.room(kDm).value(QStringLiteral("name")));
        ForwardController forward;
        forward.setClient(client.get());
        forward.setForwardMode(QStringLiteral("context"));
        forward.beginSelection(kDm, { snapshot });
        forward.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), chosen } } });
        QCOMPARE(client->sent.size(), 1);
        QVERIFY(client->sent.constFirst().contains(QStringLiteral("Bob")));
        QVERIFY2(!client->sent.constFirst().contains(kSecret),
                 qPrintable(client->sent.constFirst()));
    }

    void activityIsFoundByThePersonalNameAndKeepsThePublicOne()
    {
        ActivityModel activity;
        activity.setClient(client.get());
        activity.setPersonalNames(lookup);
        connect(names.get(), &PersonalNames::changed, &activity,
                &ActivityModel::personalNamesChanged);
        const auto react = [&](const QString &id, const QString &sender,
                               const QString &name, const QString &room) {
            return activity.noteReaction(room, QStringLiteral("Bob"), id, kReply, sender,
                                         name, QStringLiteral("+1"), 1700000002000, true);
        };
        QVERIFY(react(QStringLiteral("$one"), kCarol, QStringLiteral("Carol"), kTeam));
        QVERIFY(react(QStringLiteral("$two"), QStringLiteral("@dan:example.org"),
                      QStringLiteral("Dan"), kDm));
        activity.setSearchQuery(QStringLiteral("zorro"));
        QCOMPARE(activity.count(), 2);
        activity.setSearchQuery(QStringLiteral("zorro cee"));
        QCOMPARE(activity.count(), 1);
        QVERIFY2(!flat(activity.entryAt(0)).contains(kSecret),
                 qPrintable(flat(activity.entryAt(0))));
        activity.setSearchQuery(QStringLiteral("zorro bee"));
        QCOMPARE(activity.count(), 1);

        names->refresh();
        client->answer(PersonalNames::eventType(), true,
                       { { QStringLiteral("version"), 1 },
                         { QStringLiteral("names"), QVariantMap{} } });
        QCOMPARE(activity.count(), 0);
    }

    void aMentionFoundByThePersonalNameInsertsThePublicOne()
    {
        MentionSuggestionModel mentions;
        mentions.setClient(client.get());
        mentions.setPersonalNames(lookup);
        mentions.setRoomId(kDm);
        const auto member = [](const QString &id, const QString &name) {
            return QVariantMap{ { QStringLiteral("userId"), id },
                                { QStringLiteral("displayName"), name },
                                { QStringLiteral("membership"), QStringLiteral("joined") } };
        };
        Q_EMIT client->roomMembersReceived(
            client->membersOp, kDm,
            { { QStringLiteral("ok"), true },
              { QStringLiteral("members"),
                QVariantList{ member(kBob, QStringLiteral("Bob")),
                              member(kCarol, QStringLiteral("Carol")) } } });
        mentions.setQuery(QStringLiteral("zorro b"));
        QCOMPARE(mentions.count(), 1);
        const QModelIndex row = mentions.index(0);
        QCOMPARE(mentions.data(row, MentionSuggestionModel::ShownNameRole).toString(),
                 QStringLiteral("Zorro Bee"));
        const QVariantMap chosen = mentions.get(0);
        QVERIFY(!flat(chosen).contains(kSecret));
        const mention::InsertResult inserted = mention::buildInsertion(
            QStringLiteral("@zor"), 0, 4, chosen.value(QStringLiteral("userId")).toString(),
            chosen.value(QStringLiteral("displayName")).toString());
        QVERIFY(inserted.text.contains(QStringLiteral("Bob")));
        const mention::Expansion sent = mention::expand(inserted.text, { inserted.ref });
        QVERIFY2(!(inserted.text + sent.body).contains(kSecret), qPrintable(sent.body));

        mentions.setQuery(QStringLiteral("carol"));
        QCOMPARE(mentions.count(), 1);
        QCOMPARE(mentions.data(mentions.index(0), MentionSuggestionModel::UserIdRole).toString(),
                 kCarol);
    }

    void exportsAndSummariesKeepThePublicName()
    {
        roomexport::Options options;
        options.roomId = kDm;
        options.roomName = rooms->findRoom(kDm).value(QStringLiteral("name")).toString();
        const QList<TimelineEvent> &events = timeline->events();
        const QStringList files = {
            roomexport::renderPlainText(events, options),
            roomexport::renderJson(events, options),
            QString::fromUtf8(roomexport::renderHtml(events, options)),
        };
        for (const QString &file : files) {
            QVERIFY(file.contains(QStringLiteral("Bob")));
            QVERIFY(!file.contains(kSecret));
        }
        QVERIFY(!roomexport::suggestedFileName(options, roomexport::Format::Html)
                     .contains(kSecret, Qt::CaseInsensitive));

        const summaries::SourceSet source = summaries::selectionSource(
            events, { kTheirs, kReply }, kDm, QString(), {},
            [this](const TimelineEvent &event) {
                return timeline->visibleTextForEvent(event.eventId);
            });
        QCOMPARE(source.items.size(), 2);
        for (const summaries::SourceItem &item : source.items)
            QVERIFY(!(item.speaker + item.text).contains(kSecret));
    }

    void aRoomTitleIsShownButItsRenameFieldIsNot()
    {
        Q_EMIT client->roomsChanged();
        QTRY_COMPARE(rooms->rowCount(), 2);
        const auto rowOf = [this](const QString &id) {
            for (int row = 0; row < rooms->rowCount(); ++row)
                if (rooms->data(rooms->index(row), RoomListModel::RoomIdRole).toString() == id)
                    return rooms->index(row);
            return QModelIndex();
        };
        QVERIFY(rowOf(kDm).isValid());
        QCOMPARE(rooms->data(rowOf(kDm), RoomListModel::ShownNameRole).toString(),
                 QStringLiteral("Zorro Bee"));
        QCOMPARE(rooms->data(rowOf(kDm), RoomListModel::NameRole).toString(),
                 QStringLiteral("Bob"));
        QVERIFY(!flat(rooms->findRoom(kDm)).contains(kSecret));
        QVERIFY2(rooms->data(rowOf(kTeam), RoomListModel::ShownNameRole).toString()
                     == QLatin1String("Bob"),
                 "a room that was given a name keeps it");

        QuickSwitcherModel switcher;
        switcher.setPersonalNames(lookup);
        switcher.setClient(client.get());
        switcher.setQuery(QStringLiteral("zorro"));
        QCOMPARE(switcher.rowCount(), 2);
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("roomId")).toString(), kDm);
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("name")).toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("shownName")).toString(),
                 QStringLiteral("Zorro Bee"));
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("subtitle")).toString(), kBob);
        QCOMPARE(switcher.resultAt(1).value(QStringLiteral("roomId")).toString(), kTeam);
        QCOMPARE(switcher.resultAt(1).value(QStringLiteral("name")).toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(switcher.resultAt(1).value(QStringLiteral("shownName")).toString(),
                 QStringLiteral("Bob"));
        QCOMPARE(switcher.resultAt(1).value(QStringLiteral("subtitle")).toString(),
                 QStringLiteral("Zorro Bee \u00b7 ") + kBob);
        switcher.setQuery(QStringLiteral("zorro bee"));
        QCOMPARE(switcher.rowCount(), 2);
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("roomId")).toString(), kDm);
        QCOMPARE(switcher.resultAt(1).value(QStringLiteral("roomId")).toString(), kTeam);
        switcher.setQuery(QStringLiteral("bob"));
        QCOMPARE(switcher.rowCount(), 2);
    }

    void aRenamedDirectChatIsFoundByPersonalNameInQuickSwitcher()
    {
        RoomInfo named;
        named.id = QStringLiteral("!plans:example.org");
        named.name = QStringLiteral("Weekend Plans");
        named.isDirect = true;
        named.directUserId = kBob;
        named.directUserIds = { kBob };
        RoomInfo invite;
        invite.id = QStringLiteral("!inv:example.org");
        invite.name = QStringLiteral("Secret Chat");
        invite.membership = RoomInfo::Invited;
        invite.isDirect = true;
        invite.directUserId = kBob;
        invite.directUserIds = { kBob };
        invite.namePeerId = kBob;
        RoomInfo groupDm;
        groupDm.id = QStringLiteral("!trio:example.org");
        groupDm.name = QStringLiteral("Trio");
        groupDm.isDirect = true;
        groupDm.directUserId = kBob;
        groupDm.directUserIds = { kBob, kCarol };
        client->roomRows = { named, invite, groupDm };

        QuickSwitcherModel switcher;
        switcher.setPersonalNames(lookup);
        switcher.setClient(client.get());

        switcher.setQuery(QStringLiteral("zorro"));
        QCOMPARE(switcher.rowCount(), 1);
        const QVariantMap hit = switcher.resultAt(0);
        QCOMPARE(hit.value(QStringLiteral("roomId")).toString(), named.id);
        QCOMPARE(hit.value(QStringLiteral("name")).toString(),
                 QStringLiteral("Weekend Plans"));
        QCOMPARE(hit.value(QStringLiteral("shownName")).toString(),
                 QStringLiteral("Weekend Plans"));
        QCOMPARE(hit.value(QStringLiteral("subtitle")).toString(),
                 QStringLiteral("Zorro Bee \u00b7 ") + kBob);

        switcher.setQuery(QStringLiteral("zorro weekend"));
        QCOMPARE(switcher.rowCount(), 1);
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("roomId")).toString(),
                 named.id);

        switcher.setQuery(QStringLiteral("secret"));
        QCOMPARE(switcher.rowCount(), 1);
        QVERIFY(!switcher.resultAt(0).value(QStringLiteral("subtitle")).toString()
                     .contains(kSecret));

        switcher.setQuery(QStringLiteral("trio"));
        QCOMPARE(switcher.rowCount(), 1);
        QCOMPARE(switcher.resultAt(0).value(QStringLiteral("subtitle")).toString(),
                 kBob);
    }

    void typingAPersonalNameAsksNoServer()
    {
        UserSearchModel search;
        search.setDebounceMs(0);
        search.setPersonalNameSearch(
            [this](const QString &query) { return names->matching(query); });
        search.setClient(client.get());
        search.setQuery(QStringLiteral("zorro"));
        QCOMPARE(search.rowCount(), 2);
        QCOMPARE(search.state(), QStringLiteral("results"));
        QVERIFY(!search.notice().isEmpty());
        QCOMPARE(search.userIdAt(0), kBob);
        QVERIFY2(search.displayNameAt(0).isEmpty(),
                 "the picked name can become a chip or a room name");
        QTest::qWait(50);
        QVERIFY(client->searches.isEmpty());
        // The room list asks for the peer's picture by its ID, search or not.
        for (const QString &asked : std::as_const(client->profileRequests))
            QVERIFY2(!asked.contains(kSecret, Qt::CaseInsensitive), qPrintable(asked));

        search.setQuery(QStringLiteral("someone else"));
        QTRY_COMPARE(client->searches.size(), 1);
        QCOMPARE(client->searches.constFirst(), QStringLiteral("someone else"));
    }

    void aNotificationShowsItOnlyWhenTheContextCarriesIt()
    {
        NotificationManager::Context context;
        context.selfUserId = kMe;
        context.roomName = QStringLiteral("Bob");
        context.roomIsDirect = true;
        context.previewMode = NotificationManager::SenderAndMessage;
        const TimelineEvent event = message(kTheirs, kBob, QStringLiteral("hi"));
        QVERIFY(!NotificationManager::decide(event, context).title.contains(kSecret));
        context.senderPersonalName = lookup(kBob);
        QVERIFY(NotificationManager::decide(event, context).title.contains(
            QStringLiteral("Zorro Bee")));
    }

    void aPublicNameThatArrivesLateRefreshesTheShownRolesToo()
    {
        QSignalSpy changed(timeline.get(), &QAbstractItemModel::dataChanged);
        client->names.insert(kMe, QStringLiteral("Me Again"));
        Q_EMIT client->membersChanged(kDm);
        QList<int> roles;
        for (const QList<QVariant> &call : changed)
            roles += call.at(2).value<QList<int>>();
        QVERIFY(roles.contains(TimelineModel::SenderDisplayNameRole));
        QVERIFY(roles.contains(TimelineModel::ShownSenderNameRole));
        QVERIFY(roles.contains(TimelineModel::ShownReplyToSenderRole));
        QVERIFY(roles.contains(TimelineModel::ShownThreadLatestSenderRole));
    }

    void givingOrRemovingANameReordersTheMemberListAtOnce()
    {
        const QString kGuiTester = QStringLiteral("@guitester1:example.org");
        RoomInfoController roomInfo;
        roomInfo.setClient(client.get());
        roomInfo.setPersonalNames(lookup);
        connect(names.get(), &PersonalNames::changed, &roomInfo,
                &RoomInfoController::personalNamesChanged);

        roomInfo.setRoomId(kDm);
        const auto member = [](const QString &id, const QString &name) {
            return QVariantMap{
                { QStringLiteral("userId"), id },
                { QStringLiteral("displayName"), name },
                { QStringLiteral("membership"), QStringLiteral("joined") },
                { QStringLiteral("powerLevel"), qlonglong(0) },
            };
        };
        Q_EMIT client->roomMembersReceived(
            client->membersOp, kDm,
            { { QStringLiteral("ok"), true },
              { QStringLiteral("members"),
                QVariantList{ member(kBob, QStringLiteral("Bob")),
                              member(kGuiTester, QStringLiteral("guitester1")) } } });

        bool leaked = false;
        auto ids = [&roomInfo, &leaked](bool alphabetical) {
            QStringList out;
            const QVariantList rows =
                roomInfo.memberRoleRows(QString(), QStringLiteral("joined"), alphabetical);
            for (const QVariant &v : rows) {
                const QVariantMap row = v.toMap();
                if (row.value(QStringLiteral("kind")).toString()
                    == QLatin1String("member")) {
                    out.append(row.value(QStringLiteral("userId")).toString());
                    leaked = leaked
                        || row.value(QStringLiteral("displayName")).toString()
                               .contains(kSecret);
                }
            }
            return out;
        };

        // Bob is already named "Zorro Bee" in init(), so guitester1 comes first.
        QCOMPARE(ids(false), (QStringList{ kGuiTester, kBob }));
        QCOMPARE(ids(true), (QStringList{ kGuiTester, kBob }));

        QSignalSpy replaced(&roomInfo, &RoomInfoController::memberRowsReplaced);
        names->refresh();
        client->answer(PersonalNames::eventType(), true,
                       { { QStringLiteral("version"), 1 },
                         { QStringLiteral("names"), QVariantMap{} } });
        QCOMPARE(replaced.size(), 1);
        QCOMPARE(ids(false), (QStringList{ kBob, kGuiTester }));
        QCOMPARE(ids(true), (QStringList{ kBob, kGuiTester }));

        names->refresh();
        client->answer(PersonalNames::eventType(), true,
                       { { QStringLiteral("version"), 1 },
                         { QStringLiteral("names"),
                           QVariantMap{ { kBob, QStringLiteral("Zorro Bob") } } } });
        QCOMPARE(replaced.size(), 2);
        QCOMPARE(ids(false), (QStringList{ kGuiTester, kBob }));
        QCOMPARE(ids(true), (QStringList{ kGuiTester, kBob }));
        QVERIFY(!leaked);
    }

    void aChangeRefreshesOnlyTheShownRoles()
    {
        QSignalSpy changed(timeline.get(), &QAbstractItemModel::dataChanged);
        QSignalSpy reset(timeline.get(), &QAbstractItemModel::modelReset);
        timeline->personalNameChanged(kBob);
        QVERIFY(!changed.isEmpty());
        QCOMPARE(reset.size(), 0);
        for (const QList<QVariant> &call : changed) {
            const QList<int> roles = call.at(2).value<QList<int>>();
            QVERIFY(!roles.isEmpty());
            QVERIFY(!roles.contains(TimelineModel::FormattedBodyRole));
            QVERIFY(!roles.contains(TimelineModel::BodyRole));
            QVERIFY(!roles.contains(TimelineModel::SenderDisplayNameRole));
        }
    }

private:
    QVariant role(const QString &eventId, int which) const
    {
        return timeline->data(timeline->index(timeline->rowForEventId(eventId)), which);
    }

    std::unique_ptr<PersonalNamesClient> client;
    std::unique_ptr<PersonalNames> names;
    std::unique_ptr<TimelineModel> timeline;
    std::unique_ptr<RoomListModel> rooms;
    PersonalNameLookup lookup;
};

QTEST_MAIN(PersonalNamesLeakTest)
#include "PersonalNamesLeakTest.moc"
