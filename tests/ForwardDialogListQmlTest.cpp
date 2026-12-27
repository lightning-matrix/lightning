#include <QtTest/QtTest>

#include <QAbstractListModel>
#include <QAccessible>
#include <QClipboard>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>

#include <algorithm>
#include <memory>

namespace {

struct Room {
    QString id;
    QString name;
    bool isSpace = false;
    QString membership;
    QString alias;
    QString directUserId;
};

// The forward pickers list joined rooms only; spaces and invites share the
// model, as they do in the app.
class FakeRooms final : public QAbstractListModel
{
    Q_OBJECT
public:
    enum Role {
        RoomIdRole = Qt::UserRole + 1,
        NameRole,
        AvatarUrlRole,
        EncryptedRole,
        IsSpaceRole,
        MembershipRole,
        CanonicalAliasRole,
        IdentityColorKeyRole,
        IsDirectRole,
        DirectUserIdRole,
    };

    explicit FakeRooms(QObject *parent = nullptr)
        : QAbstractListModel(parent)
    {
        for (int i = 0; i < 30; ++i) {
            m_rooms.append({
                QStringLiteral("!r%1:x").arg(i),
                QStringLiteral("Room number %1").arg(i),
                i % 7 == 3,
                i % 5 == 4 ? QStringLiteral("invited")
                           : QStringLiteral("joined"),
            });
        }
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : int(m_rooms.size());
    }

    QVariant data(const QModelIndex &index, int role) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_rooms.size())
            return {};
        const Room &room = m_rooms.at(index.row());
        switch (role) {
        case RoomIdRole:
            return room.id;
        case NameRole:
            return room.name;
        case AvatarUrlRole:
            return QString();
        case EncryptedRole:
            return index.row() % 2 == 0;
        case IsSpaceRole:
            return room.isSpace;
        case MembershipRole:
            return room.membership;
        case CanonicalAliasRole:
            return room.alias;
        case IdentityColorKeyRole:
            return room.id;
        case IsDirectRole:
            return !room.directUserId.isEmpty();
        case DirectUserIdRole:
            return room.directUserId;
        }
        return {};
    }

    QHash<int, QByteArray> roleNames() const override
    {
        return {
            { RoomIdRole, "roomId" },
            { NameRole, "name" },
            { AvatarUrlRole, "avatarUrl" },
            { EncryptedRole, "encrypted" },
            { IsSpaceRole, "isSpace" },
            { MembershipRole, "membership" },
            { CanonicalAliasRole, "canonicalAlias" },
            { IdentityColorKeyRole, "identityColorKey" },
            { IsDirectRole, "isDirect" },
            { DirectUserIdRole, "directUserId" },
        };
    }

    int visibleCount(const QString &query = {}) const
    {
        const auto tokens = query.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        int count = 0;
        for (const Room &room : m_rooms) {
            if (room.isSpace || room.membership != QLatin1String("joined"))
                continue;
            if (std::all_of(tokens.cbegin(), tokens.cend(), [&room](const QString &token) {
                return room.name.contains(token, Qt::CaseInsensitive);
            }))
                ++count;
        }
        return count;
    }

    void setMembership(int row, const QString &membership)
    {
        if (row < 0 || row >= m_rooms.size())
            return;
        m_rooms[row].membership = membership;
        Q_EMIT dataChanged(index(row), index(row), { MembershipRole });
    }

    void rename(int row, const QString &name, const QString &alias)
    {
        m_rooms[row].name = name;
        m_rooms[row].alias = alias;
        Q_EMIT dataChanged(index(row), index(row), { NameRole, CanonicalAliasRole });
    }

    void setDirectUser(int row, const QString &userId)
    {
        m_rooms[row].directUserId = userId;
        Q_EMIT dataChanged(index(row), index(row), { IsDirectRole, DirectUserIdRole });
    }

private:
    QList<Room> m_rooms;
};

class StubSpaces final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int count READ count CONSTANT)
public:
    QHash<QString, QString> spaceOfRoom;
    int count() const { return int(spaceOfRoom.size()); }
    Q_INVOKABLE QStringList directParentSpaceIds(const QString &roomId) const
    {
        const QString name = spaceOfRoom.value(roomId);
        return name.isEmpty() ? QStringList{} : QStringList{ name };
    }
    Q_INVOKABLE QString spaceName(const QString &spaceId) const { return spaceId; }
};

class StubForward final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool selectionActive READ selectionActive CONSTANT)
    Q_PROPERTY(QString error READ error CONSTANT)
    Q_PROPERTY(QString previewText READ previewText CONSTANT)
    Q_PROPERTY(int progressDone READ progressDone NOTIFY changed)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY changed)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY changed)
    Q_PROPERTY(QString forwardMode READ forwardMode NOTIFY changed)
    Q_PROPERTY(int failureCount READ failureCount NOTIFY changed)
    Q_PROPERTY(int unconfirmedCount READ unconfirmedCount NOTIFY changed)
    Q_PROPERTY(int retryableCount READ retryableCount NOTIFY changed)
    Q_PROPERTY(QVariantList failures READ failures NOTIFY changed)
    Q_PROPERTY(QVariantList blockedMessages READ blockedMessages NOTIFY changed)

public:
    bool active() const { return m_active; }
    void setActive(bool active)
    {
        if (m_active == active)
            return;
        m_active = active;
        Q_EMIT activeChanged();
    }

    bool busy() const { return m_busy; }
    bool selectionActive() const { return true; }
    QString error() const { return {}; }
    QString previewText() const { return QStringLiteral("hello"); }
    int progressDone() const { return m_done; }
    int progressTotal() const { return m_total; }
    int selectedCount() const { return selected; }
    QString forwardMode() const { return m_mode; }
    int failureCount() const { return m_failures; }
    int unconfirmedCount() const { return m_unconfirmed; }
    int retryableCount() const { return retryable; }
    QVariantList failures() const { return failureList; }
    QVariantList blockedMessages() const { return blocked; }

    Q_INVOKABLE void cancel() { setActive(false); }
    Q_INVOKABLE void forwardTo(const QString &roomId)
    {
        singleSends.append(roomId);
        m_busy = true;
        Q_EMIT changed();
    }
    Q_INVOKABLE void setForwardMode(const QString &mode)
    {
        m_mode = mode;
        Q_EMIT changed();
    }
    Q_INVOKABLE void cancelSelecting() { ++selectionCancellations; }
    Q_INVOKABLE void retryFailures() {}
    Q_INVOKABLE void cancelSending() { ++stops; }
    Q_INVOKABLE void settleInBackground()
    {
        ++backgrounded;
        m_busy = false;
        Q_EMIT changed();
    }
    Q_INVOKABLE void sendSelection(const QVariantList &destinations)
    {
        batchSends.append(destinations);
        m_busy = true;
        m_total = 2;
        Q_EMIT changed();
    }
    void settleBatch(int failed, int unconfirmed = 0)
    {
        m_busy = false;
        m_done = m_total;
        m_failures = failed;
        m_unconfirmed = unconfirmed;
        Q_EMIT changed();
    }

    QStringList singleSends;
    QList<QVariantList> batchSends;
    int selectionCancellations = 0;
    int stops = 0;
    int backgrounded = 0;
    int selected = 1;
    int retryable = 0;
    QVariantList failureList;
    QVariantList blocked;

Q_SIGNALS:
    void activeChanged();
    void changed();
    void forwarded();

private:
    bool m_active = false;
    bool m_busy = false;
    int m_done = 0;
    int m_total = 0;
    int m_failures = 0;
    int m_unconfirmed = 0;
    QString m_mode = QStringLiteral("content");
};

class StubSettings final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool forwardWithSenderByDefault MEMBER withSender CONSTANT)
    Q_PROPERTY(bool autoCloseSuccessfulForward MEMBER autoClose CONSTANT)
public:
    bool withSender = false;
    bool autoClose = false;
};

class StubShortcuts final : public QObject
{
    Q_OBJECT
public:
    bool customClose = false;
    bool submitOnToggle = false;

    Q_INVOKABLE QString dialogActionForKey(int key, int modifiers, bool copying) const
    {
        if (submitOnToggle && key == Qt::Key_Space && modifiers == Qt::ControlModifier)
            return QStringLiteral("dialog.submit");
        if (customClose && key == Qt::Key_X && modifiers == Qt::AltModifier)
            return QStringLiteral("dialog.close");
        if (!customClose && !copying && key == Qt::Key_C && modifiers == Qt::ControlModifier)
            return QStringLiteral("dialog.close");
        if (modifiers == Qt::ControlModifier) {
            if (key == Qt::Key_J)
                return QStringLiteral("dialog.nextItem");
            if (key == Qt::Key_K)
                return QStringLiteral("dialog.previousItem");
            if (key == Qt::Key_L)
                return QStringLiteral("dialog.focusInput");
            if (key == Qt::Key_Return)
                return QStringLiteral("dialog.activate");
            if (key == Qt::Key_S || key == Qt::Key_V)
                return QStringLiteral("dialog.submit");
        }
        return {};
    }
};

class StubApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *forward READ forward CONSTANT)
    Q_PROPERTY(QAbstractListModel *allRooms READ allRooms CONSTANT)
    Q_PROPERTY(QObject *settings READ settings CONSTANT)
    Q_PROPERTY(QObject *shortcuts READ shortcuts CONSTANT)
    Q_PROPERTY(QObject *spaces READ spaces CONSTANT)

public:
    StubApp(StubForward *forward, FakeRooms *rooms)
        : m_forward(forward)
        , m_rooms(rooms)
    {
    }

    QObject *forward() const { return m_forward; }
    QAbstractListModel *allRooms() const { return m_rooms; }
    QObject *settings() { return &preferences; }
    QObject *shortcuts() { return &bindings; }
    QObject *spaces() { return &spaceTree; }

    StubSettings preferences;
    StubShortcuts bindings;
    StubSpaces spaceTree;

private:
    StubForward *m_forward;
    FakeRooms *m_rooms;
};

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: testWindow
    objectName: "window"
    property int competingShortcutHits: 0
    Shortcut {
        sequence: "Ctrl+K"
        onActivated: testWindow.competingShortcutHits++
    }
    width: 760
    height: 720
    visible: true

    ForwardMessageDialog {
        objectName: "forwardMessageDialog"
        parent: Overlay.overlay
    }
    ForwardSelectionDialog { objectName: "forwardSelectionDialog" }
}
)QML";

struct Row {
    QQuickItem *item;
    int index;
    qreal y;
    qreal height;
    QString roomId;
};

QList<Row> rowsOf(QQuickItem *list)
{
    QList<Row> rows;
    auto *content = list->property("contentItem").value<QQuickItem *>();
    if (!content)
        return rows;
    for (QQuickItem *child : content->childItems()) {
        const QVariant roomId = child->property("roomId");
        if (!roomId.isValid())
            continue;
        rows.append({ child,
                      child->property("index").toInt(),
                      child->y(),
                      child->height(),
                      roomId.toString() });
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        return a.index < b.index;
    });
    return rows;
}

void collectTexts(QQuickItem *item, QStringList &out)
{
    if (!item || !item->isVisible())
        return;
    const QVariant text = item->property("text");
    if (text.isValid() && !text.toString().isEmpty())
        out << text.toString();
    for (QQuickItem *child : item->childItems())
        collectTexts(child, out);
}

QQuickItem *childNamed(QQuickItem *item, const QString &name)
{
    if (!item)
        return nullptr;
    if (item->objectName() == name)
        return item;
    for (QQuickItem *child : item->childItems()) {
        if (auto *found = childNamed(child, name))
            return found;
    }
    return nullptr;
}

QString accessibleName(QQuickItem *item)
{
    auto *iface = QAccessible::queryAccessibleInterface(item);
    return iface ? iface->text(QAccessible::Name) : QString();
}

qreal firstRowHeight(QQuickItem *list)
{
    const QList<Row> rows = rowsOf(list);
    return rows.isEmpty() ? 0 : rows.first().height;
}

void settle()
{
    for (int i = 0; i < 5; ++i) {
        QCoreApplication::processEvents();
        QTest::qWait(20);
    }
}

// Every row the view lays out is a real room at the picker's one row height,
// stacked one spacing apart in model order. A filtered room must not keep a
// place in the list: its delegate's old height is what leaves the rows below
// it where they were, which is the overlap the user sees.
void verifyRows(QQuickItem *list, qreal rowHeight, int expectedCount,
                const QString &when)
{
    const qreal spacing = list->property("spacing").toReal();
    const qreal contentY = list->property("contentY").toReal();
    const qreal viewport = list->height();
    const QList<Row> rows = rowsOf(list);
    QVERIFY2(!rows.isEmpty(), qPrintable(when + QStringLiteral(": no delegates")));

    // Offscreen delegates are the view's buffer: it may release one of them
    // between two it keeps, which is invisible. Rows the viewport can show
    // must be one horizontal run: contiguous model indices, one spacing
    // apart, never overlapping.
    QList<Row> shown;
    for (const Row &row : rows) {
        QVERIFY2(row.height == rowHeight,
                 qPrintable(QStringLiteral("%1: %2 is %3 high, not %4 — a "
                                           "filtered room is still a delegate")
                                .arg(when, row.roomId)
                                .arg(row.height)
                                .arg(rowHeight)));
        if (row.y + row.height > contentY + 0.5
            && row.y < contentY + viewport - 0.5)
            shown.append(row);
    }
    QVERIFY2(!shown.isEmpty(),
             qPrintable(when + QStringLiteral(": no row intersects the viewport")));

    QStringList created;
    for (const Row &row : rows)
        created << QString::number(row.index);

    for (int i = 1; i < shown.size(); ++i) {
        const Row &previous = shown.at(i - 1);
        const Row &row = shown.at(i);
        QVERIFY2(row.index == previous.index + 1,
                 qPrintable(QStringLiteral("%1: delegate %2 has index %3 after "
                                           "%4 at index %5 — rows were skipped "
                                           "(created indices %6)")
                                .arg(when, row.roomId)
                                .arg(row.index)
                                .arg(previous.roomId)
                                .arg(previous.index)
                                .arg(created.join(u','))));
        const qreal gap = row.y - (previous.y + previous.height);
        QVERIFY2(qAbs(gap - spacing) < 0.01,
                 qPrintable(QStringLiteral("%1: %2 follows %3 with a %4 px gap, "
                                           "not %5 — rows overlap or leave a band")
                                .arg(when, row.roomId, previous.roomId)
                                .arg(gap)
                                .arg(spacing)));
    }

    QCOMPARE(list->property("count").toInt(), expectedCount);
    const qreal expectedHeight = expectedCount > 0
            ? expectedCount * rowHeight + (expectedCount - 1) * spacing
            : 0;
    QCOMPARE(list->property("contentHeight").toReal(), expectedHeight);
}

}

class ForwardDialogListQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Fixture {
        QQmlEngine engine;
        std::unique_ptr<FakeRooms> rooms = std::make_unique<FakeRooms>();
        std::unique_ptr<StubForward> forward = std::make_unique<StubForward>();
        std::unique_ptr<StubApp> app;
        std::unique_ptr<QObject> window;

        Fixture()
        {
            app = std::make_unique<StubApp>(forward.get(), rooms.get());
            engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                     app.get());
        }

        bool build()
        {
            QQmlComponent component(&engine);
            component.setData(QByteArray(kScene), QUrl());
            window.reset(component.create());
            if (!window) {
                qWarning() << component.errorString();
                return false;
            }
            auto *quickWindow = qobject_cast<QQuickWindow *>(window.get());
            if (!quickWindow || !QTest::qWaitForWindowExposed(quickWindow))
                return false;
            settle();
            return true;
        }

        QObject *dialog(const QString &name) const
        {
            return window->findChild<QObject *>(name);
        }

        QQuickItem *listOf(QObject *dialog, const QString &name) const
        {
            return dialog ? dialog->findChild<QQuickItem *>(name) : nullptr;
        }
    };

    static void openMessageDialog(Fixture &f, QObject *dialog)
    {
        f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle();
    }

    static void clickItem(QQuickWindow *window, QQuickItem *item)
    {
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          item->mapToScene(item->boundingRect().center()).toPoint());
    }

private Q_SLOTS:
    void messageDialogKeepsOneRowPerRoom()
    {
        Fixture f;
        QVERIFY(f.build());
        QObject *dialog = f.dialog(QStringLiteral("forwardMessageDialog"));
        QVERIFY(dialog);
        QQuickItem *list =
                f.listOf(dialog, QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);

        openMessageDialog(f, dialog);
        const qreal rowHeight = firstRowHeight(list);
        QVERIFY(rowHeight > 0);
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("after open"));

        list->setProperty("contentY", 8 * 60.0);
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("scrolled past the first screen"));

        dialog->setProperty("searchText", QStringLiteral("Room number 1"));
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(QStringLiteral("Room number 1")),
                   QStringLiteral("searching while scrolled"));
        QVERIFY(qAbs(list->property("contentY").toReal()
                   - list->property("originY").toReal()) < 0.5);

        dialog->setProperty("searchText", QString());
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("search cleared while scrolled"));
    }

    void messageDialogDropsARoomThatLeavesTheSync()
    {
        Fixture f;
        QVERIFY(f.build());
        QObject *dialog = f.dialog(QStringLiteral("forwardMessageDialog"));
        QVERIFY(dialog);
        QQuickItem *list =
                f.listOf(dialog, QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);

        openMessageDialog(f, dialog);
        const qreal rowHeight = firstRowHeight(list);
        QVERIFY(rowHeight > 0);
        list->setProperty("contentY", 8 * 60.0);
        settle();
        const int before = f.rooms->visibleCount();
        verifyRows(list, rowHeight, before, QStringLiteral("scrolled"));

        f.rooms->setMembership(12, QStringLiteral("invited"));
        settle();
        verifyRows(list, rowHeight, before - 1,
                   QStringLiteral("after a joined room became an invite"));

        f.rooms->setMembership(12, QStringLiteral("joined"));
        settle();
        verifyRows(list, rowHeight, before,
                   QStringLiteral("after the room was joined again"));
    }

    void enterSendsOnlyToAnExplicitlyHighlightedDestination_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::newRow("single") << false;
        QTest::newRow("bulk") << true;
    }

    void enterSendsOnlyToAnExplicitlyHighlightedDestination()
    {
        QFETCH(bool, bulk);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(dialog);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *search = dialog->findChild<QQuickItem *>(bulk
            ? QStringLiteral("forwardDestinationSearchField")
            : QStringLiteral("forwardRoomSearchField"));
        QVERIFY(search);
        QTRY_VERIFY(search->hasActiveFocus());
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QVERIFY(search->setProperty("text", QStringLiteral("number room")));
        QTRY_VERIFY(list->property("count").toInt() > 2);
        QTRY_COMPARE(list->property("currentIndex").toInt(), 0);
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QCOMPARE(window->property("competingShortcutHits").toInt(), 0);
        QVERIFY(search->hasActiveFocus());
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        f.rooms->setMembership(0, QStringLiteral("invited"));
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());

        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        const int selected = list->property("currentIndex").toInt();
        auto *current = list->property("currentItem").value<QQuickItem *>();
        QVERIFY(current);
        QCOMPARE(current->property("index").toInt(), selected);
        const QString destination = current->property("roomId").toString();
        QVERIFY(!destination.isEmpty());
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        if (bulk) {
            QCOMPARE(f.forward->batchSends.size(), 1);
            QCOMPARE(f.forward->batchSends.first().size(), 1);
            QCOMPARE(f.forward->batchSends.first().first().toMap().value("roomId").toString(),
                     destination);
            QVERIFY(f.forward->singleSends.isEmpty());
        } else {
            QCOMPARE(f.forward->singleSends, QStringList{destination});
            QVERIFY(f.forward->batchSends.isEmpty());
        }
    }

    void aBulkSendCanChooseMultipleRoomsWithoutLeavingSearch()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *search = dialog->findChild<QQuickItem *>(QStringLiteral("forwardDestinationSearchField"));
        QVERIFY(search);
        QTRY_VERIFY(search->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QCOMPARE(dialog->property("targets").toList().size(), 2);
        QVERIFY(f.forward->batchSends.isEmpty());
        QCOMPARE(search->property("text").toString(), QString());
        QVERIFY(search->hasActiveFocus());
        QVERIFY(search->setProperty("text", QStringLiteral("no room matches here")));
        auto *list = f.listOf(dialog, QStringLiteral("forwardDestinationList"));
        QVERIFY(list);
        QTRY_COMPARE(list->property("count").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        QCOMPARE(f.forward->batchSends.first().size(), 2);
        QCOMPARE(f.forward->batchSends.first().at(0).toMap().value("roomId").toString(),
                 QStringLiteral("!r0:x"));
        QCOMPARE(f.forward->batchSends.first().at(1).toMap().value("roomId").toString(),
                 QStringLiteral("!r1:x"));
    }

    void checkedRoomsKeepTheForwardControlsInsideThePanel_data()
    {
        QTest::addColumn<int>("rooms");
        QTest::newRow("one") << 1;
        QTest::newRow("two") << 2;
    }

    void checkedRoomsKeepTheForwardControlsInsideThePanel()
    {
        QFETCH(int, rooms);
        Fixture f;
        QVERIFY(f.build());
        auto *theme = f.engine.singletonInstance<QObject *>(QStringLiteral("MatrixClient"),
                                                             QStringLiteral("AppTheme"));
        QVERIFY(theme);
        QVERIFY(theme->setProperty("textScale", 1.8));
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        for (int i = 0; i < rooms; ++i) {
            QTest::keyClick(window, Qt::Key_Down);
            QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        }
        QCOMPARE(dialog->property("targets").toList().size(), rooms);
        auto *background = dialog->property("background").value<QQuickItem *>();
        QVERIFY(background);
        QList<QQuickItem *> controls;
        for (const auto *name : {"forwardDestinationSearchField", "forwardDestinationList",
                                 "forwardChosenCount", "forwardClearSelection"}) {
            auto *control = f.listOf(dialog, QString::fromLatin1(name));
            QVERIFY(control);
            controls.append(control);
        }
        for (auto *control : dialog->findChildren<QQuickItem *>()) {
            if (control->property("text").toString() == QStringLiteral("Send")) {
                controls.prepend(control);
                break;
            }
        }
        QCOMPARE(controls.size(), 5);
        settle();
        for (auto *control : controls) {
            QVERIFY(control->isVisible());
            const QRectF rect = control->mapRectToItem(background, control->boundingRect());
            QVERIFY2(background->boundingRect().adjusted(-1, -1, 1, 1).contains(rect),
                     qPrintable(QStringLiteral("%1 at [%2,%3 %4x%5] exceeds the panel %6x%7")
                         .arg(control->objectName().isEmpty()
                                  ? control->property("text").toString() : control->objectName())
                         .arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height())
                         .arg(background->width()).arg(background->height())));
        }
    }

    void sharedConfirmationUsesAVisibleForwardTarget_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::addColumn<int>("confirmationKey");
        QTest::newRow("single-activate") << false << int(Qt::Key_Return);
        QTest::newRow("bulk-activate") << true << int(Qt::Key_Return);
        QTest::newRow("single-submit") << false << int(Qt::Key_S);
        QTest::newRow("bulk-submit") << true << int(Qt::Key_S);
    }

    void sharedConfirmationUsesAVisibleForwardTarget()
    {
        QFETCH(bool, bulk);
        QFETCH(int, confirmationKey);
        const auto confirm = static_cast<Qt::Key>(confirmationKey);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = dialog->findChild<QQuickItem *>(bulk
            ? QStringLiteral("forwardDestinationSearchField") : QStringLiteral("forwardRoomSearchField"));
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(field && list);
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QVERIFY(field->setProperty("text", QStringLiteral("number room")));
        QVERIFY(field->setProperty("cursorPosition", 2));
        QTRY_VERIFY(list->property("count").toInt() > 2);
        list->forceActiveFocus();
        QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(field->hasActiveFocus());
        QCOMPARE(field->property("cursorPosition").toInt(), 2);
        QVERIFY(field->property("selectedText").toString().isEmpty());
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        auto *current = list->property("currentItem").value<QQuickItem *>();
        QVERIFY(current);
        const QString destination = current->property("roomId").toString();
        QVERIFY(!destination.isEmpty());
        const int selected = list->property("currentIndex").toInt();
        const qreal last = list->property("contentHeight").toReal() - list->height();
        QVERIFY(last > list->height());
        QVERIFY(list->setProperty("contentY", last));
        settle();
        QCOMPARE(list->property("currentIndex").toInt(), selected);
        const auto rowRect = [&] {
            auto *row = list->property("currentItem").value<QQuickItem *>();
            return row ? row->mapRectToItem(list, row->boundingRect()) : QRectF(0, -last, 0, 0);
        };
        const auto rowFullyVisible = [&] {
            const QRectF rect = rowRect();
            return rect.height() > 0 && rect.top() >= 0 && rect.bottom() <= list->height();
        };
        QVERIFY(rowRect().bottom() < 0);
        QTest::keyClick(window, confirm, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QTRY_VERIFY(rowFullyVisible());

        const auto clipToBottomPixel = [&] {
            return list->setProperty("contentY",
                list->property("contentY").toReal() + rowRect().bottom() - 1);
        };
        QVERIFY(clipToBottomPixel());
        settle();
        QCOMPARE(list->property("currentIndex").toInt(), selected);
        QVERIFY(rowRect().top() < 0 && rowRect().bottom() > 0 && rowRect().bottom() <= 2);
        if (bulk) {
            QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
            QVERIFY(dialog->property("targets").toList().isEmpty());
            QTRY_VERIFY(rowFullyVisible());
            QVERIFY(clipToBottomPixel());
            settle();
            QVERIFY(rowRect().top() < 0 && rowRect().bottom() > 0 && rowRect().bottom() <= 2);
        }
        QTest::keyClick(window, confirm, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QTRY_VERIFY(rowFullyVisible());
        QKeyEvent repeat(QEvent::KeyPress, confirm, Qt::ControlModifier, QString(), true);
        QCoreApplication::sendEvent(window, &repeat);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QTest::keyClick(window, confirm, Qt::ControlModifier);
        QTest::keyClick(window, confirm, Qt::ControlModifier);
        QVERIFY(f.forward->busy());
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        if (bulk) {
            QCOMPARE(f.forward->batchSends.size(), 1);
            QCOMPARE(f.forward->batchSends.first().size(), 1);
            QCOMPARE(f.forward->batchSends.first().first().toMap().value("roomId").toString(),
                     destination);
            QVERIFY(f.forward->singleSends.isEmpty());
        } else {
            QCOMPARE(f.forward->singleSends, QStringList{destination});
            QVERIFY(f.forward->batchSends.isEmpty());
        }
    }

    void initiallyUnhighlightedForwardPickerStartsAtTheRequestedEnd_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::addColumn<int>("key");
        QTest::addColumn<bool>("last");
        QTest::newRow("single-previous") << false << int(Qt::Key_K) << true;
        QTest::newRow("single-next") << false << int(Qt::Key_J) << false;
        QTest::newRow("bulk-previous") << true << int(Qt::Key_K) << true;
        QTest::newRow("bulk-next") << true << int(Qt::Key_J) << false;
    }

    void initiallyUnhighlightedForwardPickerStartsAtTheRequestedEnd()
    {
        QFETCH(bool, bulk);
        QFETCH(int, key);
        QFETCH(bool, last);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = dialog->findChild<QQuickItem *>(bulk
            ? QStringLiteral("forwardDestinationSearchField") : QStringLiteral("forwardRoomSearchField"));
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(field && list);
        QTRY_VERIFY(field->hasActiveFocus());
        QVERIFY(field->property("text").toString().isEmpty());
        const int count = list->property("count").toInt();
        QVERIFY(count > 2);
        QCOMPARE(list->property("currentIndex").toInt(), -1);
        QTest::keyClick(window, static_cast<Qt::Key>(key), Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), last ? count - 1 : 0);
        const auto currentRoomFullyVisible = [&] {
            auto *row = list->property("currentItem").value<QQuickItem *>();
            if (!row)
                return false;
            const QRectF rect = row->mapRectToItem(list, row->boundingRect());
            return rect.top() >= -0.5 && rect.bottom() <= list->height() + 0.5;
        };
        QTRY_VERIFY(currentRoomFullyVisible());
        QVERIFY(field->hasActiveFocus());
        QCOMPARE(window->property("competingShortcutHits").toInt(), 0);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        if (bulk)
            QVERIFY(dialog->property("targets").toList().isEmpty());
    }

    void sharedKeysAndArrowsStepTheFilteredForwardList()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = dialog->findChild<QQuickItem *>(QStringLiteral("forwardDestinationSearchField"));
        auto *list = f.listOf(dialog, QStringLiteral("forwardDestinationList"));
        QVERIFY(field && list);
        QTRY_VERIFY(field->hasActiveFocus());
        const int before = list->property("count").toInt();
        QVERIFY(field->setProperty("text", QStringLiteral("Room number 1")));
        QTRY_VERIFY(list->property("count").toInt() < before);
        const int count = list->property("count").toInt();
        QVERIFY(count > 2);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        for (int row = 1; row < count; ++row) {
            QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
            QCOMPARE(list->property("currentIndex").toInt(), row);
        }
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(list->property("currentIndex").toInt(), count - 1);
        QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), count - 2);
        QTest::keyClick(window, Qt::Key_Up);
        QCOMPARE(list->property("currentIndex").toInt(), count - 3);
        QVERIFY(field->hasActiveFocus());
    }

    void pasteDoesNotSubmitTheForwardPicker()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = dialog->findChild<QQuickItem *>(QStringLiteral("forwardRoomSearchField"));
        auto *list = f.listOf(dialog, QStringLiteral("forwardTargetRoomList"));
        QVERIFY(field && list);
        QTRY_VERIFY(field->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        QVERIFY(list->property("currentItem").value<QQuickItem *>());
        QGuiApplication::clipboard()->setText(QStringLiteral("number room"));
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty());
        QCOMPARE(field->property("text").toString(), QStringLiteral("number room"));
    }

    void firstPointerMoveIntoForwardPickerDisarmsKeyboardTarget_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::newRow("single") << false;
        QTest::newRow("bulk") << true;
    }

    void firstPointerMoveIntoForwardPickerDisarmsKeyboardTarget()
    {
        QFETCH(bool, bulk);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        const QPoint outside(5, 5);
        QTest::mouseMove(window, outside);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);
        QVERIFY(!list->contains(list->mapFromScene(outside)));
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
        settle();
        const auto rows = rowsOf(list);
        const auto row = std::find_if(rows.cbegin(), rows.cend(), [](const Row &r) { return r.index == 2; });
        QVERIFY(row != rows.cend());
        const QPoint rowTwo = row->item->mapToScene(row->item->boundingRect().center()).toPoint();
        QVERIFY(list->contains(list->mapFromScene(rowTwo)));
        QTest::mouseMove(window, rowTwo);
        QTRY_COMPARE(list->property("currentIndex").toInt(), -1);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 3);
    }

    void submitReboundToControlSpaceStillTogglesBulkRecipients()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QCOMPARE(dialog->property("targets").toList().size(), 1);
        f.app->bindings.submitOnToggle = true;
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QVERIFY(f.forward->batchSends.isEmpty());
        QVERIFY(dialog->property("targets").toList().isEmpty());
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QVERIFY(f.forward->batchSends.isEmpty());
        QCOMPARE(dialog->property("targets").toList().size(), 1);
    }

    void forwardPointerHandoffRequiresMotionAndCannotSend_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::newRow("single") << false;
        QTest::newRow("bulk") << true;
    }

    void forwardPointerHandoffRequiresMotionAndCannotSend()
    {
        QFETCH(bool, bulk);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        const auto openPicker = [&] {
            if (bulk)
                QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
            else
                f.forward->setActive(true);
            QTRY_VERIFY(dialog->property("opened").toBool());
            settle();
        };
        openPicker();
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);
        const auto delegate = [&](int index) -> QQuickItem * {
            const auto rows = rowsOf(list);
            for (const auto &row : rows)
                if (row.index == index)
                    return row.item;
            return nullptr;
        };
        const auto colour = [](QQuickItem *row) {
            auto *surface = row->findChild<QObject *>(QStringLiteral("forwardDestinationBackground"));
            return surface ? surface->property("color").value<QColor>() : QColor();
        };
        const auto centre = [](QQuickItem *row) {
            return row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint();
        };
        QTRY_VERIFY(delegate(0));
        const QPoint parked = centre(delegate(0));
        QVERIFY(list->contains(list->mapFromScene(parked)));
        QTest::mouseMove(window, parked);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        openPicker();
        QTRY_VERIFY(delegate(0) && delegate(1) && delegate(2));
        auto *first = delegate(0);
        auto *second = delegate(1);
        auto *third = delegate(2);
        QCOMPARE(centre(first), parked);
        QCOMPARE(colour(first).alpha(), 0);
        QCOMPARE(list->property("currentIndex").toInt(), -1);
        QTest::mouseMove(window, parked - QPoint(8, 0));
        QTest::mouseMove(window, parked);
        QTRY_VERIFY(colour(first).alpha() > 0);
        QCOMPARE(list->property("currentIndex").toInt(), -1);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());

        QTest::keyClick(window, Qt::Key_J, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QCOMPARE(colour(first).alpha(), 0);
        QVERIFY(colour(second).alpha() > 0);

        const qreal top = list->property("contentY").toReal();
        const qreal scroll = centre(third).y() - parked.y();
        QVERIFY(scroll > 0);
        QVERIFY(list->setProperty("contentY", top + scroll));
        settle();
        QCOMPARE(centre(third), parked);
        QCOMPARE(colour(third).alpha(), 0);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QVERIFY(list->setProperty("contentY", top));
        settle();

        QVERIFY(list->contains(list->mapFromScene(centre(third))));
        QTest::mouseMove(window, centre(third));
        QTRY_VERIFY(colour(third).alpha() > 0);
        QCOMPARE(colour(second).alpha(), 0);
        QCOMPARE(list->property("currentIndex").toInt(), -1);
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_S, Qt::ControlModifier);
        if (bulk) {
            QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
            QVERIFY(dialog->property("targets").toList().isEmpty());
        }
        QVERIFY(f.forward->singleSends.isEmpty() && f.forward->batchSends.isEmpty());

        QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QVERIFY(colour(second).alpha() > 0);
        QCOMPARE(colour(third).alpha(), 0);
        const QString expected = second->property("roomId").toString();
        if (bulk) {
            QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
            QCOMPARE(dialog->property("targets").toList().size(), 1);
            QTest::mouseMove(window, parked);
            QTRY_VERIFY(colour(first).alpha() > 0);
            QCOMPARE(list->property("currentIndex").toInt(), -1);
            QCOMPARE(dialog->property("targets").toList().size(), 1);
        }
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        if (bulk) {
            QCOMPARE(f.forward->batchSends.size(), 1);
            QCOMPARE(f.forward->batchSends.first().first().toMap().value("roomId").toString(),
                     expected);
        } else {
            QCOMPARE(f.forward->singleSends, QStringList{expected});
        }
    }

    void singlePickerCloseCopiesSelectedSearchTextFirst()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardMessageDialog"));
        QVERIFY(window && dialog);
        f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *search = dialog->findChild<QQuickItem *>(QStringLiteral("forwardRoomSearchField"));
        QVERIFY(search);
        QTRY_VERIFY(search->hasActiveFocus());
        QVERIFY(search->setProperty("text", QStringLiteral("room")));
        QVERIFY(QMetaObject::invokeMethod(search, "selectAll"));
        auto *clipboard = QGuiApplication::clipboard();
        clipboard->setText(QStringLiteral("untouched"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(clipboard->text(), QStringLiteral("room"));
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(search, "deselect"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(!f.forward->active());
        QVERIFY(f.forward->singleSends.isEmpty());
    }

    void bulkPickerClosePreservesCopyAndUsesSharedBindings()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *search = dialog->findChild<QQuickItem *>(QStringLiteral("forwardDestinationSearchField"));
        QVERIFY(search);
        QTRY_VERIFY(search->hasActiveFocus());
        QVERIFY(search->setProperty("text", QStringLiteral("room")));
        QVERIFY(QMetaObject::invokeMethod(search, "selectAll"));
        QCOMPARE(search->property("selectedText").toString(), QStringLiteral("room"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(search, "deselect"));
        QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());

        f.app->bindings.customClose = true;
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        QTest::keyClick(window, Qt::Key_X, Qt::AltModifier);
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(dialog->property("opened").toBool());
        f.forward->settleBatch(1);
        QTest::keyClick(window, Qt::Key_X, Qt::AltModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }

    void escapeClearsFinishedSelectionButPreservesUnsentPointerSelection_data()
    {
        QTest::addColumn<bool>("range");
        QTest::addColumn<bool>("sent");
        QTest::addColumn<int>("expectedCancellations");
        QTest::newRow("unsent pointer") << false << false << 0;
        QTest::newRow("finished pointer") << false << true << 1;
        QTest::newRow("unsent range") << true << false << 1;
        QTest::newRow("finished range") << true << true << 1;
    }

    void escapeClearsFinishedSelectionButPreservesUnsentPointerSelection()
    {
        QFETCH(bool, range);
        QFETCH(bool, sent);
        QFETCH(int, expectedCancellations);
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(dialog->setProperty("rangeSelection", range));
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        if (sent) {
            QTest::keyClick(window, Qt::Key_Down);
            QTest::keyClick(window, Qt::Key_Return);
            QCOMPARE(f.forward->batchSends.size(), 1);
            f.forward->settleBatch(1);
        }
        QCOMPARE(dialog->property("finished").toBool(), sent);
        QCOMPARE(f.forward->selectionCancellations, 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(f.forward->selectionCancellations, expectedCancellations);
        QVERIFY(!dialog->property("rangeSelection").toBool());
    }

    void theResultClosesOnlyOnOptedInFullSuccess_data()
    {
        QTest::addColumn<bool>("autoClose");
        QTest::addColumn<int>("failed");
        QTest::addColumn<int>("unconfirmed");
        QTest::newRow("default") << false << 0 << 0;
        QTest::newRow("full success") << true << 0 << 0;
        QTest::newRow("partial") << true << 1 << 0;
        QTest::newRow("unconfirmed") << true << 0 << 1;
    }

    void theResultClosesOnlyOnOptedInFullSuccess()
    {
        QFETCH(bool, autoClose);
        QFETCH(int, failed);
        QFETCH(int, unconfirmed);
        Fixture f;
        f.app->preferences.autoClose = autoClose;
        f.app->preferences.withSender = autoClose;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(f.forward->forwardMode(), autoClose ? QStringLiteral("context")
                                                     : QStringLiteral("content"));
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        QVERIFY(dialog->property("visible").toBool());
        f.forward->settleBatch(failed, unconfirmed);
        if (autoClose && failed == 0 && unconfirmed == 0)
            QTRY_VERIFY(!dialog->property("visible").toBool());
        else {
            settle();
            QVERIFY(dialog->property("opened").toBool());
        }
    }

    void selectionDialogKeepsOneRowPerRoom()
    {
        Fixture f;
        QVERIFY(f.build());
        QObject *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QQuickItem *list =
                f.listOf(dialog, QStringLiteral("forwardDestinationList"));
        QVERIFY(list);

        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle();
        const qreal rowHeight = firstRowHeight(list);
        QVERIFY(rowHeight > 0);
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("after open"));

        list->setProperty("contentY", 8 * (rowHeight + list->property("spacing").toReal()));
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("scrolled past the first screen"));

        dialog->setProperty("filter", QStringLiteral("Room number 1"));
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(QStringLiteral("Room number 1")),
                   QStringLiteral("filtering while scrolled"));
        QVERIFY(qAbs(list->property("contentY").toReal()
                   - list->property("originY").toReal()) < 0.5);

        dialog->setProperty("filter", QString());
        settle();
        verifyRows(list, rowHeight, f.rooms->visibleCount(),
                   QStringLiteral("filter cleared while scrolled"));
    }

    void selectionDialogTellsSameNamedRoomsApartInsideTheirRows()
    {
        Fixture f;
        f.rooms->rename(0, QStringLiteral("General"), QStringLiteral("#general:one.example"));
        f.rooms->rename(1, QStringLiteral("General"), QStringLiteral("#general:two.example"));
        f.rooms->rename(2, QStringLiteral("General"), QString());
        QVERIFY(f.build());
        QObject *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(dialog);
        QQuickItem *list = f.listOf(dialog, QStringLiteral("forwardDestinationList"));
        QVERIFY(list);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        dialog->setProperty("filter", QStringLiteral("General"));
        settle();

        const QList<Row> rows = rowsOf(list);
        QStringList addresses;
        for (const Row &row : rows) {
            auto *name = row.item->findChild<QQuickItem *>(QStringLiteral("forwardDestinationName"));
            auto *address = row.item->findChild<QQuickItem *>(QStringLiteral("forwardDestinationAddress"));
            auto *check = row.item->findChild<QQuickItem *>(QStringLiteral("forwardDestinationCheck"));
            auto *band = row.item->property("background").value<QQuickItem *>();
            QVERIFY2(name && address && check && band, qPrintable(row.roomId));
            QCOMPARE(name->property("text").toString(), QStringLiteral("General"));
            addresses << address->property("text").toString();

            QCOMPARE(band->y(), 0.0);
            QCOMPARE(band->height(), row.height);
            for (QQuickItem *part : { name, address, check }) {
                const QRectF box = part->mapRectToItem(row.item, QRectF(0, 0, part->width(), part->height()));
                QVERIFY2(box.top() >= -0.5 && box.bottom() <= row.height + 0.5,
                         qPrintable(QStringLiteral("%1: %2 spans %3..%4 in a %5 px row")
                                        .arg(row.roomId, part->objectName())
                                        .arg(box.top()).arg(box.bottom()).arg(row.height)));
            }
            QVERIFY2(address->y() >= name->y() + name->height() - 0.5,
                     qPrintable(row.roomId + QStringLiteral(": the address overlaps the name")));
        }
        addresses.sort();
        QCOMPARE(addresses, (QStringList{ QStringLiteral("#general:one.example"),
                                          QStringLiteral("#general:two.example"),
                                          QStringLiteral("ID r2") }));
    }

    void noRoomIdIsOnScreen_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::newRow("single") << false;
        QTest::newRow("bulk") << true;
    }

    void noRoomIdIsOnScreen()
    {
        QFETCH(bool, bulk);
        Fixture f;
        f.rooms->rename(0, QString(), QString());
        f.rooms->rename(1, QStringLiteral("Twin"), QString());
        f.rooms->rename(2, QStringLiteral("Twin"), QString());
        QVERIFY(f.build());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(dialog);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        if (bulk) {
            for (const auto *id : {"!r0:x", "!r1:x", "!r5:x"})
                QVERIFY(QMetaObject::invokeMethod(dialog, "toggleTarget",
                                                  Q_ARG(QVariant, QString::fromLatin1(id))));
        }
        settle();
        QStringList texts;
        collectTexts(dialog->property("contentItem").value<QQuickItem *>(), texts);
        QVERIFY(texts.contains(QStringLiteral("Unnamed room")));
        QVERIFY(texts.contains(QStringLiteral("Room number 5")));
        QVERIFY(texts.contains(QStringLiteral("ID r1")));
        QCOMPARE(texts.count(QStringLiteral("Room number 5")), bulk ? 2 : 1);
        for (const QString &text : std::as_const(texts))
            QVERIFY2(!text.contains(QLatin1Char('!')) && !text.contains(QStringLiteral(":x")),
                     qPrintable(text));
    }

    void sameNamedRoomsAreDistinguishable_data()
    {
        QTest::addColumn<bool>("bulk");
        QTest::newRow("single") << false;
        QTest::newRow("bulk") << true;
    }

    void sameNamedRoomsAreDistinguishable()
    {
        QFETCH(bool, bulk);
        Fixture f;
        const QString name = QStringLiteral("Twin");
        for (int row : {0, 1, 2, 5, 6})
            f.rooms->rename(row, name, QString());
        f.rooms->rename(6, name, QStringLiteral("#twin:example"));
        f.rooms->setDirectUser(5, QStringLiteral("@twin:example"));
        f.app->spaceTree.spaceOfRoom = {
            { QStringLiteral("!r0:x"), QStringLiteral("Work") },
            { QStringLiteral("!r1:x"), QStringLiteral("Work") },
            { QStringLiteral("!r2:x"), QStringLiteral("Home") },
            { QStringLiteral("!r7:x"), QStringLiteral("Home") },
        };
        QVERIFY(f.build());
        auto *dialog = f.dialog(bulk ? QStringLiteral("forwardSelectionDialog")
                                     : QStringLiteral("forwardMessageDialog"));
        QVERIFY(dialog);
        if (bulk)
            QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        else
            f.forward->setActive(true);
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle();
        auto *list = f.listOf(dialog, bulk ? QStringLiteral("forwardDestinationList")
                                          : QStringLiteral("forwardTargetRoomList"));
        QVERIFY(list);
        QHash<QString, QString> lines;
        QHash<QString, QString> spoken;
        for (const Row &row : rowsOf(list)) {
            lines.insert(row.roomId, row.item->property("detail").toString());
            spoken.insert(row.roomId, accessibleName(row.item));
        }
        const QHash<QString, QString> expected = {
            { QStringLiteral("!r0:x"), QStringLiteral("Work · ID r0") },
            { QStringLiteral("!r1:x"), QStringLiteral("Work · ID r1") },
            { QStringLiteral("!r2:x"), QStringLiteral("Home") },
            { QStringLiteral("!r5:x"), QStringLiteral("@twin:example") },
            { QStringLiteral("!r6:x"), QStringLiteral("#twin:example") },
        };
        for (auto it = expected.cbegin(); it != expected.cend(); ++it) {
            QCOMPARE(lines.value(it.key()), it.value());
            QCOMPARE(spoken.value(it.key()), QStringLiteral("Twin (%1)").arg(it.value()));
        }
        QCOMPARE(lines.value(QStringLiteral("!r7:x")), QStringLiteral("Home"));

        f.rooms->rename(1, QStringLiteral("Renamed"), QString());
        settle();
        for (const Row &row : rowsOf(list)) {
            if (row.roomId == QStringLiteral("!r0:x"))
                QCOMPARE(row.item->property("detail").toString(), QStringLiteral("Work"));
        }
    }

    void stopReplacesCancelWhileSending()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *stop = f.listOf(dialog, QStringLiteral("forwardStopButton"));
        QVERIFY(stop && !stop->isVisible());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        settle();
        QVERIFY(stop->isVisible() && stop->isEnabled());
        QCOMPARE(f.forward->stops, 0);
        clickItem(window, stop);
        clickItem(window, stop);
        QCOMPARE(f.forward->stops, 1);
        QVERIFY(!stop->isEnabled());
        QVERIFY(dialog->property("opened").toBool());
        f.forward->settleBatch(1);
        settle();
        QVERIFY(!stop->isVisible());
        QVERIFY(!dialog->property("stopping").toBool());
    }

    void aRunningForwardCanBeLeftOnceStopped()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        settle();
        auto *dismiss = f.listOf(dialog, QStringLiteral("forwardDismissButton"));
        QVERIFY(dismiss && !dismiss->isVisible());
        QVERIFY(QMetaObject::invokeMethod(dialog, "dismiss"));
        QVERIFY(dialog->property("opened").toBool());

        QVERIFY(QMetaObject::invokeMethod(dialog, "stop"));
        settle();
        QVERIFY(dismiss->isVisible());
        clickItem(window, dismiss);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(f.forward->backgrounded, 1);
        QCOMPARE(f.forward->selectionCancellations, 1);
        QVERIFY(!dialog->property("stopping").toBool());
    }

    void aRunningForwardSurvivesTheScreenLock()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        settle();

        // What AppController does to a popup that asks to be kept.
        const auto lock = [&] {
            dialog->setProperty("lockHidden", true);
            dialog->setProperty("visible", false);
            QTRY_VERIFY(!dialog->property("visible").toBool());
            settle();
        };
        QVERIFY(dialog->property("lockPreserveDraft").toBool());
        lock();
        QCOMPARE(f.forward->backgrounded, 0);
        QCOMPARE(f.forward->selectionCancellations, 0);
        QVERIFY(dialog->property("lockRequestActive").toBool());
        dialog->setProperty("visible", true);
        dialog->setProperty("lockHidden", false);
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle();
        auto *stop = f.listOf(dialog, QStringLiteral("forwardStopButton"));
        QVERIFY(stop && stop->isVisible() && stop->isEnabled());
        QVERIFY(stop->hasActiveFocus());
        clickItem(window, stop);
        QCOMPARE(f.forward->stops, 1);

        // Not brought back: the rest goes on unwatched, as on any close.
        lock();
        dialog->setProperty("lockHidden", false);
        QTRY_COMPARE(f.forward->backgrounded, 1);
        QCOMPARE(f.forward->selectionCancellations, 1);
    }

    void failuresNameTheMessageAndRetryFollowsWhatCanBeRetried()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        const QString preview = QStringLiteral("Alice — <b>Photo</b> (a.png)");
        f.forward->failureList = { QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!r5:x") },
            { QStringLiteral("eventId"), QStringLiteral("$e") },
            { QStringLiteral("message"), QStringLiteral("Polls can't be forwarded.") },
            { QStringLiteral("preview"), preview },
            { QStringLiteral("retryable"), false },
        } };
        f.forward->settleBatch(1);
        settle();
        auto *retry = f.listOf(dialog, QStringLiteral("forwardRetryButton"));
        auto *list = f.listOf(dialog, QStringLiteral("forwardFailureList"));
        QVERIFY(retry && list);
        QVERIFY(list->isVisible());
        QVERIFY(!retry->isVisible());
        auto *room = childNamed(list, QStringLiteral("forwardProblemRoom"));
        auto *message = childNamed(list, QStringLiteral("forwardProblemPreview"));
        QVERIFY(room && room->isVisible() && message && message->isVisible());
        QCOMPARE(room->property("text").toString(), QStringLiteral("Room number 5"));
        QCOMPARE(message->property("text").toString(), preview);
        QCOMPARE(message->property("textFormat").toInt(), int(Qt::PlainText));

        f.forward->retryable = 1;
        f.forward->settleBatch(1);
        QTRY_VERIFY(retry->isVisible());
    }

    void blockedMessagesAreExplainedBeforeSending_data()
    {
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("canSend");
        QTest::newRow("some") << 3 << true;
        QTest::newRow("all") << 1 << false;
    }

    void blockedMessagesAreExplainedBeforeSending()
    {
        QFETCH(int, selected);
        QFETCH(bool, canSend);
        Fixture f;
        f.forward->selected = selected;
        f.forward->blocked = { QVariantMap{
            { QStringLiteral("eventId"), QStringLiteral("$e") },
            { QStringLiteral("preview"), QStringLiteral("Alice — Poll: Lunch?") },
            { QStringLiteral("message"), QStringLiteral("Polls can't be forwarded.") },
        } };
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle();
        auto *label = f.listOf(dialog, QStringLiteral("forwardBlockedLabel"));
        auto *toggle = f.listOf(dialog, QStringLiteral("forwardBlockedToggle"));
        auto *list = f.listOf(dialog, QStringLiteral("forwardBlockedList"));
        auto *send = f.listOf(dialog, QStringLiteral("forwardSendButton"));
        QVERIFY(label && toggle && list && send);
        QVERIFY(label->isVisible());
        QCOMPARE(list->isVisible(), !canSend);
        if (canSend)
            clickItem(window, toggle);
        settle();
        QVERIFY(list->isVisible());
        QStringList texts;
        collectTexts(list, texts);
        QVERIFY(texts.contains(QStringLiteral("Alice — Poll: Lunch?")));
        QVERIFY(texts.contains(QStringLiteral("Polls can't be forwarded.")));

        QVERIFY(QMetaObject::invokeMethod(dialog, "toggleTarget",
                                          Q_ARG(QVariant, QStringLiteral("!r0:x"))));
        QCOMPARE(send->isEnabled(), canSend);
        auto *search = f.listOf(dialog, QStringLiteral("forwardDestinationSearchField"));
        QVERIFY(search);
        search->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), canSend ? 1 : 0);
    }

    void aChipRemovesItsDestination()
    {
        Fixture f;
        QVERIFY(f.build());
        auto *window = qobject_cast<QQuickWindow *>(f.window.get());
        auto *dialog = f.dialog(QStringLiteral("forwardSelectionDialog"));
        QVERIFY(window && dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openDialog"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *panel = dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(!childNamed(panel, QStringLiteral("forwardChip_0")));
        auto *list = f.listOf(dialog, QStringLiteral("forwardDestinationList"));
        QVERIFY(list);
        const qreal listTop = list->mapToScene(QPointF()).y();
        for (const auto *id : {"!r0:x", "!r1:x"})
            QVERIFY(QMetaObject::invokeMethod(dialog, "toggleTarget",
                                              Q_ARG(QVariant, QString::fromLatin1(id))));
        settle();
        QCOMPARE(list->mapToScene(QPointF()).y(), listTop);
        QVERIFY(childNamed(panel, QStringLiteral("forwardChip_1")));
        auto *remove = childNamed(panel, QStringLiteral("forwardChipRemove_0"));
        QVERIFY(remove && remove->isVisible());
        QCOMPARE(accessibleName(remove), QStringLiteral("Remove Room number 0"));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          remove->mapToScene(remove->boundingRect().center()).toPoint());
        settle();
        const QVariantList targets = dialog->property("targets").toList();
        QCOMPARE(targets.size(), 1);
        QCOMPARE(targets.first().toMap().value(QStringLiteral("roomId")).toString(),
                 QStringLiteral("!r1:x"));
        QVERIFY(!childNamed(panel, QStringLiteral("forwardChip_1")));
        auto *search = f.listOf(dialog, QStringLiteral("forwardDestinationSearchField"));
        QVERIFY(search && search->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(f.forward->batchSends.size(), 1);
        QCOMPARE(f.forward->batchSends.first().size(), 1);
    }
};

QTEST_MAIN(ForwardDialogListQmlTest)
#include "ForwardDialogListQmlTest.moc"
