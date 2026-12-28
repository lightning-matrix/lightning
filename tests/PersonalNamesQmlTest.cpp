#include "PersonalNamesFixture.h"

#include "app/AppController.h"
#include "app/RoomInfoController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MentionSuggestionModel.h"
#include "profile/PersonalNames.h"

#include <QJSValue>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <algorithm>
#include <memory>

namespace {

const QString kAlice = QStringLiteral("@alice:mock.local");
const QString kCarol = QStringLiteral("@carol:mock.local");

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 1280
    height: 720
    visible: true

    MemberProfilePopover {
        objectName: "popover"
        parent: Overlay.overlay
        function openPerson(userId, displayName) {
            openFor({ userId: userId, displayName: displayName,
                      membership: "joined", role: "", avatarUrl: "", isOwn: false })
        }
    }
    MentionPopup {
        objectName: "mentionPopup"
        suggestions: mentionModel
    }
    ListView {
        width: 300
        height: 80
        model: ListModel {
            ListElement { roomId: "!r:x"; name: "Bob"; shownName: "Zorro"
                          membership: "joined"
                          hasUnread: false; markedUnread: false
                          unreadCount: 0; highlightCount: 0
                          threadUnreadKind: 0; isDirect: true
                          lastMessagePreview: "hello"; lastActivity: 0
                          avatarUrl: ""; encrypted: false; isSpace: false
                          invitePending: false; inviter: ""; isFavourite: false
                          identityColorKey: "!r:x"; network: ""; networkLabel: ""
                          category: "conversation"; memberCount: 2 }
        }
        delegate: RoomDelegate { width: 300 }
    }
    Text {
        objectName: "headerTitle"
        text: ShownNames.roomTitle("!dm:mock.local", "Carol")
    }
    Text {
        objectName: "who"
        text: ShownNames.who("@carol:mock.local", "Carol")
    }
}
)QML";

// Delegates are only visual children of their view.
QQuickItem *visualChild(QQuickItem *from, const QString &name)
{
    if (!from)
        return nullptr;
    if (from->objectName() == name)
        return from;
    const QList<QQuickItem *> children = from->childItems();
    for (QQuickItem *child : children)
        if (QQuickItem *found = visualChild(child, name))
            return found;
    return nullptr;
}

QVariantMap record(const QVariantMap &names)
{
    return { { QStringLiteral("version"), 1 }, { QStringLiteral("names"), names } };
}

}

class PersonalNamesQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(5000));
        QTRY_VERIFY(m_controller->loggedIn());

        m_client.user = kAlice;
        RoomInfo dm;
        dm.id = QStringLiteral("!dm:mock.local");
        dm.name = QStringLiteral("Carol");
        dm.namePeerId = kCarol;
        m_client.roomRows = { dm };
        m_controller->personalNames()->setClient(&m_client);
        m_client.answer(PersonalNames::eventType(), false);

        m_mentions.setClient(&m_client);
        m_mentions.setPersonalNames(
            [this](const QString &id) { return m_controller->personalNames()->nameFor(id); });
        m_mentions.setRoomId(dm.id);
        Q_EMIT m_client.roomMembersReceived(
            m_client.membersOp, dm.id,
            { { QStringLiteral("ok"), true },
              { QStringLiteral("members"),
                QVariantList{ QVariantMap{
                    { QStringLiteral("userId"), kCarol },
                    { QStringLiteral("displayName"), QStringLiteral("Carol") },
                    { QStringLiteral("membership"), QStringLiteral("joined") } } } } });

        m_engine = std::make_unique<QQmlEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        m_engine->rootContext()->setContextProperty(QStringLiteral("mentionModel"),
                                                    &m_mentions);
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("personalnamesscene.qml")));
        m_root.reset(component.create());
        QVERIFY2(m_root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(m_root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
    }

    void cleanupTestCase()
    {
        m_root.reset();
        m_engine.reset();
        if (m_controller)
            m_controller->personalNames()->setClient(nullptr);
        m_controller.reset();
    }

    void aNameIsGivenFromTheMenuAndThePublicOneStays()
    {
        openPerson(kCarol, QStringLiteral("Carol"));
        QVERIFY(popover()->property("canNamePerson").toBool());
        QVERIFY(!item("profileNameEditor")->isVisible());
        startFromMenu();
        QVERIFY(item("profileNameEditor")->isVisible());
        QVERIFY(!item("profileNameRemove")->isVisible());

        const auto bottom = [this] {
            return popover()->property("y").toReal() + popover()->property("height").toReal();
        };
        QTRY_VERIFY2(popover()->property("y").toReal() >= 0 && bottom() <= 720,
                     qPrintable(QString::number(bottom())));

        item("profileNameField")->setProperty("text", QStringLiteral(" Caz "));
        QVERIFY(QMetaObject::invokeMethod(item("profileNameSave"), "clicked"));
        QVERIFY(m_controller->personalNames()->busy());
        m_client.answer(PersonalNames::eventType(), false);
        QCOMPARE(m_client.writes.size(), 1);
        accepted();

        QTRY_VERIFY(!popover()->property("namingPerson").toBool());
        QTRY_VERIFY(item("profilePersonalName")->isVisible());
        QVERIFY(item("profilePersonalName")->property("text").toString()
                    .contains(QStringLiteral("Caz")));
        QCOMPARE(item("profileDisplayName")->property("text").toString(),
                 QStringLiteral("Carol"));
        QCOMPARE(item("profileUserId")->property("text").toString(), kCarol);
        QCOMPARE(m_root->findChild<QObject *>(QStringLiteral("headerTitle"))
                     ->property("text").toString(),
                 QStringLiteral("Caz"));
        const QString who = m_root->findChild<QObject *>(QStringLiteral("who"))
                                ->property("text").toString();
        QVERIFY(who.contains(QStringLiteral("Carol")) && who.contains(kCarol));
    }

    void theMentionPopupShowsItAndInsertsThePublicOne()
    {
        give(QStringLiteral("Caz"));
        m_mentions.personalNamesChanged();
        m_mentions.setQuery(QStringLiteral("caz"));
        QCOMPARE(m_mentions.count(), 1);
        QObject *popup = m_root->findChild<QObject *>(QStringLiteral("mentionPopup"));
        QVERIFY(popup);
        QSignalSpy chosen(popup, SIGNAL(chosen(QString,QString)));
        QVERIFY(chosen.isValid());
        popup->setProperty("tokenActive", true);
        QTRY_VERIFY(popup->property("opened").toBool());
        QQuickItem *label = nullptr;
        QTRY_VERIFY((label = visualChild(popup->property("contentItem").value<QQuickItem *>(),
                                         QStringLiteral("mentionName"))));
        QVERIFY(label->property("text").toString().contains(QStringLiteral("Caz")));
        QVERIFY(QMetaObject::invokeMethod(popup, "accept"));
        QCOMPARE(chosen.size(), 1);
        QCOMPARE(chosen.constFirst().at(0).toString(), kCarol);
        QCOMPARE(chosen.constFirst().at(1).toString(), QStringLiteral("Carol"));
        popup->setProperty("tokenActive", false);
    }

    void aFailedSaveKeepsTheFieldAndSaysWhy()
    {
        give(QStringLiteral("Caz"));
        openPerson(kCarol, QStringLiteral("Carol"));
        startFromMenu();
        QVERIFY(item("profileNameRemove")->isVisible());
        QCOMPARE(item("profileNameField")->property("text").toString(),
                 QStringLiteral("Caz"));
        item("profileNameField")->setProperty("text", QStringLiteral("Cazza"));
        QVERIFY(QMetaObject::invokeMethod(item("profileNameSave"), "clicked"));
        const auto writes = m_client.writes.size();
        m_client.answer(PersonalNames::eventType(), true,
                        { { QStringLiteral("version"), 2 },
                          { QStringLiteral("names"), QVariantMap{} } });
        QCOMPARE(m_client.writes.size(), writes);
        QVERIFY(popover()->property("namingPerson").toBool());
        QTRY_VERIFY(item("profileNameError")->isVisible());
        QCOMPARE(item("profileNameField")->property("text").toString(),
                 QStringLiteral("Cazza"));
        QVERIFY(QMetaObject::invokeMethod(item("profileNameCancel"), "clicked"));
        QVERIFY(!popover()->property("namingPerson").toBool());
        QCOMPARE(m_controller->personalNames()->nameFor(kCarol), QStringLiteral("Caz"));
    }

    void removeTakesTheNameAway()
    {
        give(QStringLiteral("Caz"));
        openPerson(kCarol, QStringLiteral("Carol"));
        startFromMenu();
        QVERIFY(QMetaObject::invokeMethod(item("profileNameRemove"), "clicked"));
        m_client.answer(PersonalNames::eventType(), true,
                        record({ { kCarol, QStringLiteral("Caz") } }));
        QVERIFY(m_client.writes.constLast().value(QStringLiteral("names")).toMap().isEmpty());
        accepted();
        QTRY_VERIFY(!popover()->property("namingPerson").toBool());
        QVERIFY(!item("profilePersonalName")->isVisible());
        QCOMPARE(m_root->findChild<QObject *>(QStringLiteral("headerTitle"))
                     ->property("text").toString(),
                 QStringLiteral("Carol"));
    }

    void thereIsNoEntryForYourselfOrDuringAModerationAction()
    {
        openPerson(kAlice, QStringLiteral("Alice"));
        QVERIFY(!popover()->property("canNamePerson").toBool());
        QMetaObject::invokeMethod(popover(), "startNaming");
        QVERIFY(!popover()->property("namingPerson").toBool());

        openPerson(kCarol, QStringLiteral("Carol"));
        startFromMenu();
        popover()->setProperty("modAction", QStringLiteral("ban"));
        QVERIFY(!popover()->property("namingPerson").toBool());
        QVERIFY(!popover()->property("canNamePerson").toBool());
        popover()->setProperty("modAction", QString());
    }

    void aRoomRowShowsTheShownName()
    {
        auto *window = qobject_cast<QQuickWindow *>(m_root.get());
        QQuickItem *label = nullptr;
        QTRY_VERIFY((label = visualChild(window->contentItem(),
                                         QStringLiteral("roomNameLabel"))));
        QCOMPARE(label->property("text").toString(), QStringLiteral("Zorro"));
    }

    void roomInfoShowsPersonalTitleKeepsEditPublicAndReordersMembersLive()
    {
        auto *window = qobject_cast<QQuickWindow *>(m_root.get());
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        const QString kNamedDm = QStringLiteral("!named:mock.local");
        const QString kGuiTester = QStringLiteral("@guitester1:mock.local");
        const QList<RoomInfo> savedRooms = m_client.roomRows;
        RoomInfo namedDm;
        namedDm.id = kNamedDm;
        namedDm.name = QStringLiteral("Project");
        namedDm.isDirect = true;
        namedDm.directUserId = kCarol;
        namedDm.directUserIds = { kCarol };
        m_client.roomRows.append(namedDm);
        m_controller->roomInfo()->setClient(&m_client);
        const auto restore = qScopeGuard([&] {
            m_client.roomRows = savedRooms;
            m_controller->roomInfo()->setRoomId(QString());
            m_controller->roomInfo()->setClient(mock);
        });

        QQmlComponent comp(m_engine.get());
        comp.setData(R"QML(
import QtQuick
import MatrixClient
RoomInfoPanel { width: 360; height: 600 }
)QML",
                     QUrl(QStringLiteral("personalnames-roominfo.qml")));
        std::unique_ptr<QObject> holder(comp.beginCreate(m_engine->rootContext()));
        QVERIFY2(holder, qPrintable(comp.errorString()));
        auto *panel = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(panel);
        panel->setParentItem(window->contentItem());
        comp.completeCreate();
        QVERIFY2(!comp.isError(), qPrintable(comp.errorString()));

        const QString dmId = QStringLiteral("!dm:mock.local");
        m_controller->roomInfo()->setRoomId(dmId);
        const auto member = [](const QString &id, const QString &name) {
            return QVariantMap{
                { QStringLiteral("userId"), id },
                { QStringLiteral("displayName"), name },
                { QStringLiteral("membership"), QStringLiteral("joined") },
                { QStringLiteral("powerLevel"), qlonglong(0) },
            };
        };
        Q_EMIT m_client.roomMembersReceived(
            m_client.membersOp, dmId,
            { { QStringLiteral("ok"), true },
              { QStringLiteral("canEditName"), true },
              { QStringLiteral("members"),
                QVariantList{ member(kCarol, QStringLiteral("Carol")),
                              member(kGuiTester, QStringLiteral("guitester1")) } } });

        panel->setProperty("roomData",
                           QVariantMap{ { QStringLiteral("id"), dmId },
                                        { QStringLiteral("name"), QStringLiteral("Carol") },
                                        { QStringLiteral("isDirect"), true },
                                        { QStringLiteral("avatarUrl"), QString() } });
        give(QStringLiteral("Zorro Carol"));

        auto *title = visualChild(panel, QStringLiteral("roomInfoName"));
        auto *avatar = visualChild(panel, QStringLiteral("roomInfoAvatar"));
        auto *editField = visualChild(panel, QStringLiteral("roomEditNameField"));
        QVERIFY(title && avatar && editField);
        QTRY_COMPARE(title->property("text").toString(), QStringLiteral("Zorro Carol"));
        QCOMPARE(avatar->property("name").toString(), QStringLiteral("Zorro Carol"));
        QCOMPARE(editField->property("text").toString(), QStringLiteral("Carol"));

        // A direct chat with its own room name keeps that title.
        panel->setProperty("roomData",
                           QVariantMap{ { QStringLiteral("id"), kNamedDm },
                                        { QStringLiteral("name"), QStringLiteral("Project") },
                                        { QStringLiteral("isDirect"), true },
                                        { QStringLiteral("avatarUrl"), QString() } });
        QTRY_COMPARE(title->property("text").toString(), QStringLiteral("Project"));
        QCOMPARE(editField->property("text").toString(), QStringLiteral("Project"));

        // Member list reorders live when the personal name is removed and re-given.
        panel->setProperty("section", QStringLiteral("people"));
        auto *list = visualChild(panel, QStringLiteral("memberRoleList"));
        QVERIFY(list);
        auto memberMap = [](QQuickItem *row) {
            QVariant value = row->property("member");
            if (value.metaType() == QMetaType::fromType<QJSValue>())
                value = value.value<QJSValue>().toVariant();
            return value.toMap();
        };
        auto memberOrder = [list, memberMap] {
            QList<QQuickItem *> rows;
            const auto collect = [&rows](auto &&self, QQuickItem *from) -> void {
                if (!from)
                    return;
                if (from->objectName() == QLatin1String("memberRosterRow")
                    && from->isVisible())
                    rows.append(from);
                const auto children = from->childItems();
                for (QQuickItem *child : children)
                    self(self, child);
            };
            // Not childItems: rows kept for reuse still count as visible.
            const int count = list->property("count").toInt();
            for (int i = 0; i < count; ++i) {
                QQuickItem *row = nullptr;
                QMetaObject::invokeMethod(list, "itemAtIndex",
                                          Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, i));
                collect(collect, row);
            }
            std::sort(rows.begin(), rows.end(), [](QQuickItem *a, QQuickItem *b) {
                return a->mapToItem(nullptr, QPointF(0, 0)).y()
                     < b->mapToItem(nullptr, QPointF(0, 0)).y();
            });
            QStringList ids;
            for (QQuickItem *row : rows)
                ids.append(memberMap(row).value(QStringLiteral("userId")).toString());
            return ids;
        };
        QTRY_COMPARE(memberOrder(), (QStringList{ kGuiTester, kCarol }));
        const auto tooltipFor = [list, memberMap](const QString &uid) {
            QString tip;
            const auto walk = [&](auto &&self, QQuickItem *from) -> void {
                if (!from || !tip.isEmpty())
                    return;
                if (from->objectName() == QLatin1String("memberRosterRow")
                    && from->isVisible()
                    && memberMap(from).value(QStringLiteral("userId")).toString()
                           == uid) {
                    if (QObject *t = from->findChild<QObject *>(
                            QStringLiteral("memberUserIdTip")))
                        tip = t->property("text").toString();
                    return;
                }
                const auto children = from->childItems();
                for (QQuickItem *child : children)
                    self(self, child);
            };
            walk(walk, list);
            return tip;
        };
        const QString namedTip = tooltipFor(kCarol);
        QVERIFY2(namedTip.contains(QStringLiteral("Carol"))
                     && namedTip.contains(kCarol),
                 qPrintable(namedTip));

        m_controller->personalNames()->refresh();
        m_client.answer(PersonalNames::eventType(), true, record({}));
        QTRY_COMPARE(memberOrder(), (QStringList{ kCarol, kGuiTester }));
        QCOMPARE(tooltipFor(kCarol), kCarol);

        give(QStringLiteral("Zorro Carol"));
        QTRY_COMPARE(memberOrder(), (QStringList{ kGuiTester, kCarol }));
    }

    void threadSummaryFacepileUsesTheShownName()
    {
        auto *window = qobject_cast<QQuickWindow *>(m_root.get());
        give(QStringLiteral("Zorro Carol"));
        QQmlComponent comp(m_engine.get());
        comp.setData(R"QML(
import QtQuick
import MatrixClient
ThreadSummaryCard {
    replyCount: 2
    latestSender: "Someone Else"
    latestSenderId: "@other:mock.local"
    latestPreview: "hi"
    participants: [{ userId: "@carol:mock.local", displayName: "Carol", avatarUrl: "" }]
}
)QML",
                     QUrl(QStringLiteral("personalnames-threadcard.qml")));
        std::unique_ptr<QObject> holder(comp.beginCreate(m_engine->rootContext()));
        QVERIFY2(holder, qPrintable(comp.errorString()));
        auto *card = qobject_cast<QQuickItem *>(holder.get());
        QVERIFY(card);
        card->setParentItem(window->contentItem());
        comp.completeCreate();
        QVERIFY2(!comp.isError(), qPrintable(comp.errorString()));
        QString avatarName;
        QTRY_VERIFY(([&] {
            const auto findAvatar = [&](auto &&self, QQuickItem *from) -> bool {
                if (!from)
                    return false;
                if (QByteArray(from->metaObject()->className()).startsWith("Avatar")
                    && from->isVisible()) {
                    avatarName = from->property("name").toString();
                    return !avatarName.isEmpty();
                }
                const auto children = from->childItems();
                for (QQuickItem *child : children)
                    if (self(self, child))
                        return true;
                return false;
            };
            return findAvatar(findAvatar, card);
        })());
        QCOMPARE(avatarName, QStringLiteral("Zorro Carol"));
    }

private:
    QObject *popover() const
    {
        return m_root->findChild<QObject *>(QStringLiteral("popover"));
    }
    QQuickItem *item(const char *name) const
    {
        return m_root->findChild<QQuickItem *>(QString::fromLatin1(name));
    }
    void openPerson(const QString &userId, const QString &displayName)
    {
        QMetaObject::invokeMethod(popover(), "openPerson", Q_ARG(QVariant, userId),
                                  Q_ARG(QVariant, displayName));
        QTRY_VERIFY(popover()->property("opened").toBool());
    }
    void startFromMenu()
    {
        QObject *entry = m_root->findChild<QObject *>(QStringLiteral("profileNameButton"));
        QVERIFY(entry);
        QVERIFY(QMetaObject::invokeMethod(entry, "clicked"));
        QTRY_VERIFY(popover()->property("namingPerson").toBool());
    }
    void accepted()
    {
        Q_EMIT m_client.accountPrefWritten(PersonalNames::eventType(), true, QString());
        // The read that follows a write settles on what was written.
        m_client.answer(PersonalNames::eventType(), true, m_client.writes.constLast());
    }
    void give(const QString &name)
    {
        m_controller->personalNames()->refresh();
        m_client.answer(PersonalNames::eventType(), true, record({ { kCarol, name } }));
        QCOMPARE(m_controller->personalNames()->nameFor(kCarol), name);
    }

    PersonalNamesClient m_client;
    MentionSuggestionModel m_mentions;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlEngine> m_engine;
    std::unique_ptr<QObject> m_root;
};

QTEST_MAIN(PersonalNamesQmlTest)
#include "PersonalNamesQmlTest.moc"
