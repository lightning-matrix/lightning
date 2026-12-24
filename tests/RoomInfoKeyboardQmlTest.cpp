// Room information panel: keyboard operation, Escape, empty states, scrolling
// (swarm C33). The real RoomInfoPanel against the mock backend, driven with
// real key events; nothing here is a text scan.
//
//  * Pinned rows are tab stops, Enter and Space jump to the message, a Tab
//    onto a row below the fold scrolls it into view, the list has a scrollbar;
//  * member rows open on Enter, and Shift+F10 / Menu opens the member menu;
//  * Escape inside a text field leaves the field and does NOT reach the host's
//    close-the-panel shortcut (a ShortcutOverride case);
//  * a filter that matches nobody says so;
//  * an open combo popup freezes the Overview's wheel scrolling.

#include <QtTest/QtTest>

#include <QAccessible>
#include <QKeyEvent>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <memory>

#include "app/AppController.h"
#include "app/PinnedMessagesController.h"
#include "app/RoomInfoController.h"
#include "auth/AuthManager.h"
#include "crypto/IdentityChangeModel.h"
#include "matrix/MockMatrixClient.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 420
    height: 600
    visible: true
    property alias panel: p
    property alias review: identityReview
    IdentityReviewDialog {
        id: identityReview
    }
    RoomInfoPanel {
        id: p
        width: 360
        height: 600
        identityReview: identityReview
    }
}
)QML";

const QString kRoom = QStringLiteral("!general:mock.local");

// A mock whose pinned-events and roster reads are answered by the test (the
// stock mock's rooms have no members and it supports no pins).
class TestMock final : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;
    quint64 nextOp = 1000;
    quint64 lastOp = 0;
    QVariantList roster;
    QVariantList invites;
    QVariantList dates;
    QStringList withdrawal;
    quint64 withdrawalOp = 0;
    bool newest = false;
    quint64 requestRoomMembers(const QString &roomId) override
    {
        const quint64 op = nextOp++;
        QVariantMap snap;
        snap.insert(QStringLiteral("ok"), true);
        snap.insert(QStringLiteral("members"), roster);
        snap.insert(QStringLiteral("invites"), invites);
        snap.insert(QStringLiteral("invitedCount"), invites.size());
        snap.insert(QStringLiteral("ownPowerLevel"), 50);
        snap.insert(QStringLiteral("canKick"), true);
        QTimer::singleShot(0, this, [this, op, roomId, snap] {
            Q_EMIT roomMembersReceived(op, roomId, snap);
        });
        return op;
    }
    quint64 requestRoomMembersByJoin(const QString &roomId, bool newestFirst) override
    {
        newest = newestFirst;
        const quint64 op = nextOp++;
        QVariantList rows = dates;
        if (newest)
            std::reverse(rows.begin(), rows.end());
        const QVariantMap result{
            { QStringLiteral("ok"), true },
            { QStringLiteral("members"), rows },
            { QStringLiteral("complete"), complete },
            { QStringLiteral("total"), 501 },
        };
        QTimer::singleShot(0, this, [this, op, roomId, result] {
            Q_EMIT roomMembersByJoinReceived(op, roomId, result);
        });
        return op;
    }
    bool complete = true;
    quint64 withdrawInvites(const QString &, const QVariantList &targets) override
    {
        withdrawal.clear();
        for (const QVariant &target : targets)
            withdrawal.append(target.toMap().value(QStringLiteral("user_id")).toString());
        return withdrawalOp = nextOp++;
    }
    QStringList checkedRemovals;
    quint64 checkedOp = 0;
    int kicks = 0;
    quint64 withdrawInvite(const QString &roomId, const QString &userId,
                           const QString &, const QString &eventId) override
    {
        checkedRemovals.append(roomId + QLatin1Char(' ') + userId + QLatin1Char(' ') + eventId);
        return checkedOp = nextOp++;
    }
    quint64 kickUser(const QString &, const QString &, const QString &) override
    {
        ++kicks;
        return nextOp++;
    }
    bool supportsPinnedMessages() const override { return true; }
    bool supportsRoomManagement() const override { return true; }
    quint64 requestPinnedMessages(const QString &, bool) override
    {
        lastOp = nextOp++;
        return lastOp;
    }
};

QVariantMap pin(const QString &eventId, bool available)
{
    QVariantMap e;
    e.insert(QStringLiteral("eventId"), eventId);
    e.insert(QStringLiteral("available"), available);
    if (available) {
        e.insert(QStringLiteral("sender"), QStringLiteral("@bob:mock.local"));
        e.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Bob"));
        e.insert(QStringLiteral("senderAvatarUrl"), QString());
        e.insert(QStringLiteral("timestampMs"), qlonglong(1700000000000LL));
        e.insert(QStringLiteral("kind"), QStringLiteral("text"));
        e.insert(QStringLiteral("preview"), QStringLiteral("note ") + eventId);
    }
    return e;
}

}

class RoomInfoKeyboardQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QObject> m_window;
    std::unique_ptr<TestMock> m_mock;
    QQuickItem *m_panel = nullptr;
    QQuickWindow *m_quick = nullptr;

    static void walk(QQuickItem *parent, QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            out.append(child);
            walk(child, out);
        }
    }
    QList<QQuickItem *> all() const
    {
        QList<QQuickItem *> out;
        walk(m_panel, out);
        return out;
    }
    QQuickItem *itemNamed(const QString &name) const
    {
        for (QQuickItem *it : all())
            if (it->objectName() == name)
                return it;
        return nullptr;
    }
    QList<QQuickItem *> itemsNamed(const QString &name) const
    {
        QList<QQuickItem *> out;
        for (QQuickItem *it : all())
            if (it->objectName() == name)
                out.append(it);
        return out;
    }
    QQuickItem *textFieldWithPlaceholder(const QString &text) const
    {
        for (QQuickItem *it : all())
            if (it->property("placeholderText").toString() == text)
                return it;
        return nullptr;
    }
    static void settle()
    {
        for (int i = 0; i < 8; ++i)
            QCoreApplication::processEvents();
    }
    void showSection(const QString &section)
    {
        m_panel->setProperty("section", section);
        settle();
    }
    void reopen()
    {
        QMetaObject::invokeMethod(m_panel, "openForRoom", Q_ARG(QVariant, kRoom));
        settle();
    }
    bool focusOn(QQuickItem *item)
    {
        item->forceActiveFocus();
        return QTest::qWaitFor([&] { return item->hasActiveFocus(); }, 2000);
    }
    static QVariantMap bob(const QString &membership, const QString &event = {})
    {
        return { { QStringLiteral("userId"), QStringLiteral("@bob:mock.local") },
                 { QStringLiteral("displayName"), QStringLiteral("Bob") },
                 { QStringLiteral("avatarUrl"), QString() },
                 { QStringLiteral("membership"), membership },
                 { QStringLiteral("inviteEventId"), event },
                 { QStringLiteral("powerLevel"), 0 },
                 { QStringLiteral("isOwn"), false } };
    }
    void loadRoster(const QVariantList &rows)
    {
        m_mock->roster = rows;
        m_controller->roomInfo()->refreshMembers();
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        settle();
    }
    // Opens the member card in the open room the way the member menu does.
    QObject *openCard(const QVariantMap &member, const QString &op)
    {
        m_mock->invites.clear();
        m_mock->checkedRemovals.clear();
        m_mock->kicks = 0;
        m_controller->openRoom(kRoom);
        const auto paneRoom = [&] {
            auto *pane = m_controller->property("focusedPane").value<QObject *>();
            return pane ? pane->property("roomId").toString() : QString();
        };
        if (!QTest::qWaitFor([&] { return paneRoom() == kRoom; }, 3000))
            return nullptr;
        settle();
        reopen();
        auto *info = m_controller->roomInfo();
        if (!QTest::qWaitFor([&] {
                return !info->loading()
                    && (m_mock->roster.isEmpty()
                        || info->memberFor(member.value(QStringLiteral("userId")).toString())
                               .contains(QStringLiteral("powerLevel")));
            }, 3000))
            return nullptr;
        auto *card = m_panel->findChild<QObject *>(QStringLiteral("roomMemberProfile"));
        if (!card
            || !QMetaObject::invokeMethod(card, "openForAction",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant(op)),
                                          Q_ARG(QVariant, QVariant())))
            return nullptr;
        return QTest::qWaitFor([&] { return card->property("opened").toBool(); }, 3000)
            ? card : nullptr;
    }
    static bool pressRemove(QObject *card)
    {
        auto *button = card->findChild<QObject *>(QStringLiteral("profileModConfirmButton"));
        return button && QMetaObject::invokeMethod(button, "clicked");
    }
    static void closeCard(QObject *card)
    {
        QMetaObject::invokeMethod(card, "close");
        QTRY_VERIFY(!card->property("visible").toBool());
    }
    void publishWarning(const QString &userId, const QString &kind)
    {
        auto *model = m_controller->identityChanges();
        model->resetForAccount();
        model->roomViewOpened(kRoom, 1, 1);
        const QVariantMap warning{
            { QStringLiteral("user_id"), userId },
            { QStringLiteral("kind"), kind },
            { QStringLiteral("fingerprint"), QStringLiteral("FP") },
        };
        auto *stock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(stock);
        stock->publishIdentityWarningsForTest(QVariantMap{
            { QStringLiteral("room_id"), kRoom },
            { QStringLiteral("lifecycle"), qulonglong(1) },
            { QStringLiteral("view_generation"), qulonglong(1) },
            { QStringLiteral("revision"), qulonglong(1) },
            { QStringLiteral("state"), QStringLiteral("ready") },
            { QStringLiteral("complete"), true },
            { QStringLiteral("warnings"), QVariantList{ warning } },
            { QStringLiteral("added"), QVariantList{ warning } },
            { QStringLiteral("removed"), QStringList{} },
        });
        settle();
    }
    void sendPins(const QVariantList &entries)
    {
        QVariantMap snap;
        snap.insert(QStringLiteral("ok"), true);
        snap.insert(QStringLiteral("canPin"), false);
        snap.insert(QStringLiteral("total"), int(entries.size()));
        snap.insert(QStringLiteral("truncated"), false);
        QStringList ids;
        for (const QVariant &e : entries)
            ids << e.toMap().value(QStringLiteral("eventId")).toString();
        snap.insert(QStringLiteral("ids"), ids);
        snap.insert(QStringLiteral("entries"), entries);
        snap.insert(QStringLiteral("category"), QString());
        m_mock->lastOp = 0;
        m_controller->pinned()->setRoomId(QString());
        m_controller->pinned()->setRoomId(kRoom);
        m_controller->roomInfo()->setRoomId(kRoom);
        QTRY_VERIFY(m_mock->lastOp != 0);
        Q_EMIT m_mock->pinnedReceived(m_mock->lastOp, kRoom, snap);
        settle();
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("room-info-keyboard-qml-test"));

        m_controller = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy spy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(spy.wait(3000));
        m_mock = std::make_unique<TestMock>();
        m_controller->pinned()->setClient(m_mock.get());
        m_controller->roomInfo()->setClient(m_mock.get());
        m_controller->inviteWithdraw()->setClient(m_mock.get());

        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty("app", m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("roominfo-keyboard.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        m_window.reset(component.create());
        QVERIFY(m_window);
        m_quick = qobject_cast<QQuickWindow *>(m_window.get());
        QVERIFY(m_quick);
        m_panel = m_window->property("panel").value<QQuickItem *>();
        QVERIFY(m_panel);
        m_quick->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(m_quick));
        reopen();
    }

    void cleanupTestCase()
    {
        m_window.reset();
        m_engine.reset();
        m_controller.reset();
        m_mock.reset();
    }

    void thePinnedListHasAScrollBar()
    {
        QVariantList pins;
        for (int i = 0; i < 40; ++i)
            pins << pin(QStringLiteral("$p%1").arg(i), true);
        sendPins(pins);
        showSection(QStringLiteral("pinned"));
        QQuickItem *list = itemNamed(QStringLiteral("pinnedMessagesList"));
        QVERIFY(list);
        bool hasBar = false;
        for (QQuickItem *child : list->childItems())
            hasBar = hasBar || child->inherits("QQuickScrollBar");
        QVERIFY2(hasBar, "the pinned list has no scrollbar");
    }

    void pinnedRowsAreTabStopsAndEnterJumps()
    {
        sendPins({pin(QStringLiteral("$ok"), true),
                  pin(QStringLiteral("$gone"), false)});
        showSection(QStringLiteral("pinned"));
        QTRY_COMPARE(itemsNamed(QStringLiteral("pinnedMessageRow")).size(), 2);
        QQuickItem *gone = nullptr;
        QQuickItem *ok = nullptr;
        for (QQuickItem *row : itemsNamed(QStringLiteral("pinnedMessageRow")))
            (row->property("resolved").toBool() ? ok : gone) = row;
        QVERIFY(ok && gone);
        QVERIFY2(ok->activeFocusOnTab(), "a resolved pin must be a tab stop");
        QVERIFY2(!gone->activeFocusOnTab(), "an unavailable pin goes nowhere");

        QSignalSpy jump(m_panel, SIGNAL(jumpToEventRequested(QString)));
        QVERIFY(focusOn(ok));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(jump.count(), 1);
        QCOMPARE(jump.last().at(0).toString(), QStringLiteral("$ok"));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QCOMPARE(jump.count(), 2);
    }

    void aFocusedPinBelowTheFoldScrollsIntoView()
    {
        QVariantList pins;
        for (int i = 0; i < 40; ++i)
            pins << pin(QStringLiteral("$s%1").arg(i), true);
        sendPins(pins);
        showSection(QStringLiteral("pinned"));
        QQuickItem *list = itemNamed(QStringLiteral("pinnedMessagesList"));
        QVERIFY(list);
        QTRY_VERIFY(!itemsNamed(QStringLiteral("pinnedMessageRow")).isEmpty());
        list->setProperty("contentY", 0.0);
        settle();
        QQuickItem *below = nullptr;
        for (QQuickItem *row : itemsNamed(QStringLiteral("pinnedMessageRow"))) {
            const qreal bottom = row->y() + row->height();
            if (bottom > list->height() + list->property("contentY").toReal()
                && (!below || row->y() < below->y()))
                below = row;
        }
        QVERIFY2(below, "no instantiated row lies past the viewport");
        QVERIFY(focusOn(below));
        QTRY_VERIFY2(below->y() + below->height()
                         <= list->property("contentY").toReal() + list->height()
                                + 1.0,
                     "the focused row is still clipped");
    }

    void anEmptyListSaysWhy()
    {
        m_mock->roster.clear();
        reopen();
        showSection(QStringLiteral("people"));
        QQuickItem *search = textFieldWithPlaceholder(QStringLiteral("Type name…"));
        QVERIFY(search);
        QQuickItem *empty = itemNamed(QStringLiteral("memberEmptyState"));
        QVERIFY(empty);
        auto text = [&]() -> QString {
            auto *label = empty->property("item").value<QQuickItem *>();
            return label ? label->property("text").toString() : QString();
        };
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QTRY_COMPARE(text(), QStringLiteral("No members to show."));
        search->setProperty("text", QStringLiteral("zzz-nobody-has-this-name"));
        QTRY_COMPARE(text(), QStringLiteral("No members match this name."));
        search->setProperty("text", QString());
        QTRY_COMPARE(text(), QStringLiteral("No members to show."));
        QVariantMap m;
        m.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        m.insert(QStringLiteral("displayName"), QStringLiteral("Bob"));
        m.insert(QStringLiteral("avatarUrl"), QString());
        m.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        m.insert(QStringLiteral("role"), QStringLiteral("default"));
        m.insert(QStringLiteral("ambiguous"), false);
        m.insert(QStringLiteral("isOwn"), false);
        m_mock->roster = {m};
        reopen();
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QTRY_VERIFY(!empty->property("active").toBool());
        search->setProperty("text", QStringLiteral("zzz-nobody-has-this-name"));
        QTRY_COMPARE(text(), QStringLiteral("No members match this name."));
    }

    void escapeInATextFieldLeavesTheFieldNotThePanel()
    {
        reopen();
        showSection(QStringLiteral("people"));
        QQuickItem *search = textFieldWithPlaceholder(QStringLiteral("Type name…"));
        QVERIFY(search);
        QVERIFY(focusOn(search));

        // The host's Shortcut only fires when nothing accepts this first.
        QKeyEvent override(QEvent::ShortcutOverride, Qt::Key_Escape,
                           Qt::NoModifier);
        override.setAccepted(false);
        QCoreApplication::sendEvent(m_quick, &override);
        QVERIFY2(override.isAccepted(),
                 "a focused text field must claim Escape before the host "
                 "shortcut can close the panel");

        QTest::keyClick(m_quick, Qt::Key_Escape);
        QTRY_VERIFY(!search->hasActiveFocus());

        QKeyEvent second(QEvent::ShortcutOverride, Qt::Key_Escape, Qt::NoModifier);
        second.setAccepted(false);
        QCoreApplication::sendEvent(m_quick, &second);
        QVERIFY(!second.isAccepted());
    }

    void memberRowsOpenFromTheKeyboard()
    {
        QVariantMap m;
        m.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        m.insert(QStringLiteral("displayName"), QStringLiteral("Bob"));
        m.insert(QStringLiteral("avatarUrl"), QString());
        m.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        m.insert(QStringLiteral("role"), QStringLiteral("default"));
        m.insert(QStringLiteral("ambiguous"), false);
        m.insert(QStringLiteral("isOwn"), false);
        m_mock->roster = {m};
        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QQuickItem *list = itemNamed(QStringLiteral("memberRoleList"));
        QVERIFY(list);
        auto findRow = [&]() -> QQuickItem * {
            auto *content = list->property("contentItem").value<QQuickItem *>();
            for (QQuickItem *loader : content->childItems()) {
                auto *item = loader->property("item").value<QQuickItem *>();
                if (item && item->metaObject()->indexOfProperty("member") >= 0
                    && !item->property("member").toMap()
                            .value(QStringLiteral("userId")).toString().isEmpty())
                    return item;
            }
            return nullptr;
        };
        QTRY_VERIFY(findRow() != nullptr);
        QQuickItem *row = findRow();
        QVERIFY2(row->property("focusPolicy").toInt() & Qt::TabFocus,
                 "a member row must be a tab stop");

        QSignalSpy clicked(row, SIGNAL(clicked()));
        QVERIFY(focusOn(row));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(clicked.count(), 1);
        QTest::keyClick(m_quick, Qt::Key_Escape);
        settle();

        auto *menu = m_panel->findChild<QObject *>(QStringLiteral("roomMemberMenu"));
        QVERIFY(menu);
        QVERIFY(!menu->property("visible").toBool());
        QVERIFY(focusOn(row));
        QTest::keyClick(m_quick, Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY(menu->property("visible").toBool());
    }

    void anOpenComboFreezesTheOverviewWheel()
    {
        reopen();
        showSection(QStringLiteral("overview"));
        QQuickItem *flick = itemNamed(QStringLiteral("roomInfoOverviewFlick"));
        QQuickItem *combo = itemNamed(QStringLiteral("roomNotificationModeCombo"));
        QVERIFY(flick && combo);
        QVERIFY(flick->property("interactive").toBool());
        QObject *popup = combo->property("popup").value<QObject *>();
        QVERIFY(popup);
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("visible").toBool());
        QVERIFY2(!flick->property("interactive").toBool(),
                 "the Overview must not scroll under an open combo popup");
        QVERIFY(QMetaObject::invokeMethod(popup, "close"));
        QTRY_VERIFY(flick->property("interactive").toBool());
    }

    void identityWarningChipOpensTheReviewFromTheKeyboard()
    {
        QVariantMap member;
        member.insert(QStringLiteral("userId"),
                      QStringLiteral("@bob:mock.local"));
        member.insert(QStringLiteral("displayName"), QStringLiteral("Bob"));
        member.insert(QStringLiteral("avatarUrl"), QString());
        member.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        member.insert(QStringLiteral("role"), QStringLiteral("default"));
        member.insert(QStringLiteral("ambiguous"), false);
        member.insert(QStringLiteral("isOwn"), false);
        m_mock->roster = {member};

        auto *model = m_controller->identityChanges();
        model->resetForAccount();
        model->roomViewOpened(kRoom, 1, 1);
        QVariantMap warning;
        warning.insert(QStringLiteral("user_id"),
                       QStringLiteral("@bob:mock.local"));
        warning.insert(QStringLiteral("kind"),
                       QStringLiteral("pin_violation"));
        warning.insert(QStringLiteral("fingerprint"), QStringLiteral("FP-BOB"));
        QVariantMap event;
        event.insert(QStringLiteral("room_id"), kRoom);
        event.insert(QStringLiteral("lifecycle"), qulonglong(1));
        event.insert(QStringLiteral("view_generation"), qulonglong(1));
        event.insert(QStringLiteral("revision"), qulonglong(1));
        event.insert(QStringLiteral("state"), QStringLiteral("ready"));
        event.insert(QStringLiteral("complete"), true);
        event.insert(QStringLiteral("warnings"), QVariantList{warning});
        event.insert(QStringLiteral("added"), QVariantList{warning});
        event.insert(QStringLiteral("removed"), QStringList{});
        auto *stock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(stock != nullptr);
        stock->publishIdentityWarningsForTest(event);

        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QQuickItem *chip = itemNamed(QStringLiteral("memberIdentityWarningChip"));
        QVERIFY(chip != nullptr);
        QTRY_VERIFY(chip->isVisible());
        QCOMPARE(chip->property("text").toString(),
                 QStringLiteral("Identity changed"));

        QAccessibleInterface *accessible =
            QAccessible::queryAccessibleInterface(chip);
        QVERIFY(accessible != nullptr);
        QCOMPARE(accessible->role(), QAccessible::Button);
        QCOMPARE(accessible->text(QAccessible::Name),
                 QStringLiteral("Identity changed"));

        QVERIFY(focusOn(chip));
        QTest::keyClick(m_quick, Qt::Key_Return);
        auto *review = m_window->property("review").value<QObject *>();
        QVERIFY(review != nullptr);
        QTRY_VERIFY(review->property("opened").toBool());
        QCOMPARE(review->property("focusUserId").toString(),
                 QStringLiteral("@bob:mock.local"));
        model->resetForAccount();
    }

    void invitedRowsSelectWithTheKeyboardAndKeepReadOnlyInvitesVisible()
    {
        const auto invite = [](const QString &name, int power) {
            return QVariantMap{
                { QStringLiteral("userId"), QStringLiteral("@%1:mock.local").arg(name) },
                { QStringLiteral("displayName"), name },
                { QStringLiteral("powerLevel"), power },
                { QStringLiteral("inviteEventId"), QStringLiteral("$") + name },
                { QStringLiteral("invitedBy"), QStringLiteral("@mod:mock.local") },
                { QStringLiteral("invitedByName"), QStringLiteral("Moderator") },
                { QStringLiteral("invitedAtMs"), 1700000000000.0 },
            };
        };
        m_mock->invites = {
            invite(QStringLiteral("amy"), 0), invite(QStringLiteral("peer"), 50),
            invite(QStringLiteral("zoe"), 0),
        };
        m_panel->setWidth(260);
        m_quick->resize(1280, 720);
        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        auto *filter = itemNamed(QStringLiteral("roomMemberFilterButton"));
        QVERIFY(filter && focusOn(filter));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_COMPARE(itemsNamed(QStringLiteral("inviteWithdrawRow")).size(), 3);
        const auto rows = itemsNamed(QStringLiteral("inviteWithdrawRow"));
        auto *withdraw = m_controller->inviteWithdraw();
        QVERIFY(!itemNamed(QStringLiteral("roomMemberSortButton"))->isVisible());
        auto *spoken = QAccessible::queryAccessibleInterface(rows.first());
        QVERIFY(spoken);
        QVERIFY(spoken->text(QAccessible::Name).contains(QStringLiteral("@amy:mock.local")));
        QVERIFY(spoken->text(QAccessible::Name).contains(QStringLiteral("@mod:mock.local")));

        QVERIFY(focusOn(rows.at(1)));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QCOMPARE(withdraw->selectedCount(), 0);
        QTest::keyClick(m_quick, Qt::Key_F10, Qt::ShiftModifier);
        auto *menu = m_panel->findChild<QObject *>(QStringLiteral("roomMemberMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("visible").toBool());
        QTest::keyClick(m_quick, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QVERIFY(focusOn(rows.first()));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(withdraw->selectedCount(), 1);
        QCOMPARE(itemsNamed(QStringLiteral("inviteWithdrawRow")).first(), rows.first());

        auto *selectAll = itemNamed(QStringLiteral("inviteWithdrawSelectAll"));
        QVERIFY(selectAll && focusOn(selectAll));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QCOMPARE(withdraw->selectedCount(), 2);

        auto *openConfirm = itemNamed(QStringLiteral("inviteWithdrawOpenConfirm"));
        QVERIFY(openConfirm && focusOn(openConfirm));
        QTest::keyClick(m_quick, Qt::Key_Return);
        auto *dialog = m_panel->findChild<QObject *>(QStringLiteral("inviteWithdrawConfirm"));
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(dialog->property("count").toInt(), 2);
        QVERIFY(dialog->property("message").toString().contains(QStringLiteral("2")));
        QTRY_VERIFY(m_quick->activeFocusItem()
                    && m_quick->activeFocusItem()->objectName() == QStringLiteral("confirmDialogCancel"));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(m_mock->withdrawal.isEmpty());

        QVERIFY(focusOn(openConfirm));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(m_quick, Qt::Key_Tab);
        QTRY_VERIFY(m_quick->activeFocusItem()
                    && m_quick->activeFocusItem()->objectName() == QStringLiteral("confirmDialogConfirm"));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(m_mock->withdrawal, QStringList({QStringLiteral("@amy:mock.local"),
                                                 QStringLiteral("@zoe:mock.local")}));
        QTRY_VERIFY(withdraw->running());
        QVERIFY(focusOn(rows.first()));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QCOMPARE(withdraw->selectedCount(), 2);
        Q_EMIT m_mock->inviteWithdrawProgress(m_mock->withdrawalOp, kRoom, 1, 2);
        QCOMPARE(withdraw->done(), 1);
        Q_EMIT m_mock->inviteWithdrawFinished(m_mock->withdrawalOp, kRoom, QVariantMap{
            { QStringLiteral("withdrawn"), QStringList{ QStringLiteral("@amy:mock.local") } },
            { QStringLiteral("failed"), QStringList{ QStringLiteral("@zoe:mock.local") } },
        });
        QTRY_VERIFY(itemNamed(QStringLiteral("inviteWithdrawRetry"))->isVisible());
    }

    void somebodyWhoJoinsWhileTheCardIsOpenIsNotKicked()
    {
        const QString event = QStringLiteral("$invite");
        m_mock->roster = { bob(QStringLiteral("invited"), event) };
        auto *card = openCard(bob(QStringLiteral("invited"), event), QStringLiteral("kick"));
        QVERIFY(card);
        QVERIFY(card->property("inviteOnly").toBool());
        QCOMPARE(card->property("modAction").toString(), QStringLiteral("kick"));

        loadRoster({ bob(QStringLiteral("joined")) });
        QVERIFY(card->property("inviteOnly").toBool());
        QVERIFY(!card->property("showKick").toBool());
        QVERIFY(pressRemove(card));
        QVERIFY(!card->property("modError").toString().isEmpty());
        QVERIFY(m_mock->checkedRemovals.isEmpty());
        QCOMPARE(m_mock->kicks, 0);
        closeCard(card);
    }

    void theSecondPressAfterAFailureIsStillAWithdrawal()
    {
        const QString event = QStringLiteral("$invite");
        const QString sent = kRoom + QStringLiteral(" @bob:mock.local $invite");
        m_mock->roster = { bob(QStringLiteral("invited"), event) };
        auto *card = openCard(bob(QStringLiteral("invited"), event), QStringLiteral("kick"));
        QVERIFY(card);
        QVERIFY(pressRemove(card));
        QCOMPARE(m_mock->checkedRemovals, QStringList{ sent });
        Q_EMIT m_mock->moderationFinished(m_mock->checkedOp, kRoom,
                                          QStringLiteral("@bob:mock.local"),
                                          QStringLiteral("kick"), false,
                                          QStringLiteral("uncertain"));
        QVERIFY(card->property("modError").toString().startsWith(QStringLiteral("Not sure")));
        QVERIFY(pressRemove(card));
        QCOMPARE(m_mock->checkedRemovals, QStringList({ sent, sent }));
        Q_EMIT m_mock->moderationFinished(m_mock->checkedOp, kRoom,
                                          QStringLiteral("@bob:mock.local"),
                                          QStringLiteral("kick"), false,
                                          QStringLiteral("network"));

        loadRoster({ bob(QStringLiteral("joined")) });
        QVERIFY(pressRemove(card));
        QCOMPARE(m_mock->checkedRemovals.size(), 2);
        QCOMPARE(m_mock->kicks, 0);
        closeCard(card);
    }

    void aCardOpenedBeforeTheRosterSettlesOnItsFirstAnswer_data()
    {
        QTest::addColumn<bool>("invited");
        QTest::newRow("invited") << true;
        QTest::newRow("joined") << false;
    }
    void aCardOpenedBeforeTheRosterSettlesOnItsFirstAnswer()
    {
        QFETCH(bool, invited);
        // A mention knows a user id and nothing else.
        const QVariantMap mention{
            { QStringLiteral("userId"), QStringLiteral("@bob:mock.local") } };
        m_mock->roster.clear();
        auto *card = openCard(mention, QStringLiteral("kick"));
        QVERIFY(card);
        QVERIFY(!card->property("showKick").toBool());
        QCOMPARE(card->property("modAction").toString(), QString());
        QCOMPARE(card->property("roleLabel").toString(), QString());

        const QVariantMap invitedRow =
            bob(QStringLiteral("invited"), QStringLiteral("$invite"));
        const QVariantMap joinedRow = bob(QStringLiteral("joined"));
        loadRoster({ invited ? invitedRow : joinedRow });
        QVERIFY(card->property("showKick").toBool());
        QCOMPARE(card->property("inviteOnly").toBool(), invited);
        QVERIFY(!card->property("roleLabel").toString().isEmpty());

        loadRoster({ invited ? joinedRow : invitedRow });
        QVERIFY(!card->property("showKick").toBool());
        QCOMPARE(card->property("inviteOnly").toBool(), invited);
        card->setProperty("modAction", QStringLiteral("kick"));
        QVERIFY(pressRemove(card));
        QVERIFY(m_mock->checkedRemovals.isEmpty());
        QCOMPARE(m_mock->kicks, 0);
        closeCard(card);
    }

    void anotherRoomClosesTheCardAndItsAction()
    {
        const QString event = QStringLiteral("$invite");
        const QString other = QStringLiteral("!devs:mock.local");
        m_mock->roster = { bob(QStringLiteral("invited"), event) };
        auto *card = openCard(bob(QStringLiteral("invited"), event), QStringLiteral("kick"));
        QVERIFY(card);
        QCOMPARE(card->property("modAction").toString(), QStringLiteral("kick"));

        m_controller->openRoom(other);
        m_controller->roomInfo()->setRoomId(other);
        QTRY_VERIFY(!card->property("visible").toBool());
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QVERIFY(m_controller->roomInfo()->canModerate(QStringLiteral("@bob:mock.local"),
                                                      QStringLiteral("kick")));
        QVERIFY(pressRemove(card));
        m_controller->openRoom(kRoom);
        m_controller->roomInfo()->setRoomId(kRoom);
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        QVERIFY(pressRemove(card));
        QVERIFY(m_mock->checkedRemovals.isEmpty());
        QCOMPARE(m_mock->kicks, 0);
    }

    void aWarningOnNobodyShownIsStillOneClickAway()
    {
        m_mock->roster = { bob(QStringLiteral("joined")) };
        m_mock->invites.clear();
        publishWarning(QStringLiteral("@hidden:mock.local"), QStringLiteral("pin_violation"));
        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        for (QQuickItem *chip : itemsNamed(QStringLiteral("memberIdentityWarningChip")))
            QVERIFY(!chip->isVisible());
        auto *button = itemNamed(QStringLiteral("roomIdentityWarnings"));
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        QCOMPARE(button->property("count").toInt(), 1);
        auto *search = textFieldWithPlaceholder(QStringLiteral("Type name…"));
        QVERIFY(search);
        search->setProperty("text", QStringLiteral("nobody"));
        settle();
        QVERIFY(button->isVisible());
        search->setProperty("text", QString());

        QVERIFY(focusOn(button));
        QTest::keyClick(m_quick, Qt::Key_Return);
        auto *review = m_window->property("review").value<QObject *>();
        QVERIFY(review);
        QTRY_VERIFY(review->property("opened").toBool());
        QCOMPARE(review->property("roomId").toString(), kRoom);
        QVERIFY(QMetaObject::invokeMethod(review, "close"));
        QTRY_VERIFY(!review->property("visible").toBool());
        m_controller->identityChanges()->resetForAccount();
        settle();
        QVERIFY(!button->isVisible());
    }

    void anInvitedRowKeepsItsWarningApartFromItsSelection()
    {
        const QString amy = QStringLiteral("@amy:mock.local");
        m_mock->invites = { QVariantMap{
            { QStringLiteral("userId"), amy },
            { QStringLiteral("displayName"), QStringLiteral("Amy") },
            { QStringLiteral("powerLevel"), 0 },
            { QStringLiteral("inviteEventId"), QStringLiteral("$amy") },
        } };
        publishWarning(amy, QStringLiteral("verification_violation"));
        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());
        auto *filter = itemNamed(QStringLiteral("roomMemberFilterButton"));
        QVERIFY(filter && focusOn(filter));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_COMPARE(itemsNamed(QStringLiteral("inviteWithdrawRow")).size(), 1);
        QQuickItem *chip = nullptr;
        for (QQuickItem *it : itemsNamed(QStringLiteral("memberIdentityWarningChip")))
            if (it->isVisible())
                chip = it;
        QVERIFY(chip);
        QCOMPARE(chip->property("text").toString(), QStringLiteral("Verification warning"));
        QVERIFY(focusOn(chip));
        QTest::keyClick(m_quick, Qt::Key_Return);
        auto *review = m_window->property("review").value<QObject *>();
        QVERIFY(review);
        QTRY_VERIFY(review->property("opened").toBool());
        QCOMPARE(review->property("focusUserId").toString(), amy);
        QCOMPARE(m_controller->inviteWithdraw()->selectedCount(), 0);
        QVERIFY(QMetaObject::invokeMethod(review, "close"));
        QTRY_VERIFY(!review->property("visible").toBool());
        m_controller->identityChanges()->resetForAccount();
    }

    void dateOrderUsesDatedRowsAndResetsOutsideJoinedMembers()
    {
        const auto member = [](const QString &id, double time, bool exact) {
            return QVariantMap{
                { QStringLiteral("userId"), id },
                { QStringLiteral("displayName"), id },
                { QStringLiteral("membership"), QStringLiteral("joined") },
                { QStringLiteral("powerLevel"), 0 },
                { QStringLiteral("joinedAtMs"), time },
                { QStringLiteral("joinedExact"), exact },
            };
        };
        const QString older = QStringLiteral("@older:mock.local");
        const QString newer = QStringLiteral("@newer:mock.local");
        m_mock->dates = { member(older, 1600000000000.0, true),
                          member(newer, 1700000000000.0, false) };
        reopen();
        showSection(QStringLiteral("people"));
        QTRY_VERIFY(!m_controller->roomInfo()->loading());

        auto *sort = itemNamed(QStringLiteral("roomMemberSortButton"));
        auto *menu = m_panel->findChild<QObject *>(QStringLiteral("roomMemberSortMenu"));
        QVERIFY(sort && menu);
        QVERIFY(focusOn(sort));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *newestFirst = menu->findChild<QQuickItem *>(QStringLiteral("memberSortNewest"));
        QVERIFY(newestFirst && focusOn(newestFirst));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QTRY_VERIFY(m_mock->newest);
        QTRY_COMPARE(itemsNamed(QStringLiteral("memberRosterJoinDate")).size(), 2);
        const auto dateLabels = itemsNamed(QStringLiteral("memberRosterJoinDate"));
        const QString firstDate = dateLabels.first()->property("text").toString();
        QVERIFY(firstDate.startsWith(QStringLiteral("by ")));
        QVERIFY(!dateLabels.last()->property("text").toString().startsWith(QStringLiteral("by ")));
        auto *row = dateLabels.first()->parentItem()->parentItem()->parentItem();
        auto *accessible = QAccessible::queryAccessibleInterface(row);
        QVERIFY(accessible);
        QVERIFY(accessible->text(QAccessible::Name).contains(firstDate));

        QVERIFY(focusOn(sort));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *oldestFirst = menu->findChild<QQuickItem *>(QStringLiteral("memberSortOldest"));
        QVERIFY(oldestFirst && focusOn(oldestFirst));
        QTest::keyClick(m_quick, Qt::Key_Space);
        QTRY_VERIFY(!m_mock->newest);
        QCOMPARE(m_controller->roomInfo()->joinOrder(), QStringLiteral("oldest"));
        QVERIFY(!itemNamed(QStringLiteral("memberOrderIncomplete")));
        m_mock->complete = false;
        m_controller->roomInfo()->refreshMembers();
        QTRY_VERIFY(itemNamed(QStringLiteral("memberOrderIncomplete")));
        m_mock->complete = true;

        auto *filter = itemNamed(QStringLiteral("roomMemberFilterButton"));
        QVERIFY(filter && focusOn(filter));
        QTest::keyClick(m_quick, Qt::Key_Return);
        QCOMPARE(m_controller->roomInfo()->joinOrder(), QString());
        QTRY_VERIFY(itemNamed(QStringLiteral("inviteWithdrawList"))->isVisible());
    }
};

QTEST_MAIN(RoomInfoKeyboardQmlTest)
#include "RoomInfoKeyboardQmlTest.moc"
