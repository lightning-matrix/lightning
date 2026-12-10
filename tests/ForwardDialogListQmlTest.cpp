#include <QtTest/QtTest>

#include <QAbstractListModel>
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
            return QString();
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
        };
    }

    int visibleCount(const QString &query = {}) const
    {
        const QString needle = query.trimmed();
        int count = 0;
        for (const Room &room : m_rooms) {
            if (room.isSpace || room.membership != QLatin1String("joined"))
                continue;
            if (needle.isEmpty()
                || room.name.contains(needle, Qt::CaseInsensitive))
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

private:
    QList<Room> m_rooms;
};

class StubForward final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(bool busy READ busy CONSTANT)
    Q_PROPERTY(QString error READ error CONSTANT)
    Q_PROPERTY(QString previewText READ previewText CONSTANT)
    Q_PROPERTY(int progressDone READ progressDone CONSTANT)
    Q_PROPERTY(int progressTotal READ progressTotal CONSTANT)
    Q_PROPERTY(int selectedCount READ selectedCount CONSTANT)
    Q_PROPERTY(QString forwardMode READ forwardMode CONSTANT)
    Q_PROPERTY(int failureCount READ failureCount CONSTANT)
    Q_PROPERTY(int unconfirmedCount READ unconfirmedCount CONSTANT)
    Q_PROPERTY(QVariantList failures READ failures CONSTANT)

public:
    bool active() const { return m_active; }
    void setActive(bool active)
    {
        if (m_active == active)
            return;
        m_active = active;
        Q_EMIT activeChanged();
    }

    bool busy() const { return false; }
    QString error() const { return {}; }
    QString previewText() const { return QStringLiteral("hello"); }
    int progressDone() const { return 0; }
    int progressTotal() const { return 0; }
    int selectedCount() const { return 1; }
    QString forwardMode() const { return QStringLiteral("content"); }
    int failureCount() const { return 0; }
    int unconfirmedCount() const { return 0; }
    QVariantList failures() const { return {}; }

    Q_INVOKABLE void cancel() { setActive(false); }
    Q_INVOKABLE void forwardTo(const QString &) {}
    Q_INVOKABLE void setForwardMode(const QString &) {}
    Q_INVOKABLE void cancelSelecting() {}
    Q_INVOKABLE void retryFailures() {}
    Q_INVOKABLE void sendSelection(const QVariant &) {}

Q_SIGNALS:
    void activeChanged();
    void forwarded();

private:
    bool m_active = false;
};

class StubApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *forward READ forward CONSTANT)
    Q_PROPERTY(QAbstractListModel *allRooms READ allRooms CONSTANT)

public:
    StubApp(StubForward *forward, FakeRooms *rooms)
        : m_forward(forward)
        , m_rooms(rooms)
    {
    }

    QObject *forward() const { return m_forward; }
    QAbstractListModel *allRooms() const { return m_rooms; }

private:
    StubForward *m_forward;
    FakeRooms *m_rooms;
};

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    objectName: "window"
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
        verifyRows(list, 64, f.rooms->visibleCount(),
                   QStringLiteral("after open"));

        list->setProperty("contentY", 8 * 60.0);
        settle();
        verifyRows(list, 64, f.rooms->visibleCount(),
                   QStringLiteral("scrolled past the first screen"));

        dialog->setProperty("searchText", QStringLiteral("Room number 1"));
        settle();
        verifyRows(list, 64, f.rooms->visibleCount(QStringLiteral("Room number 1")),
                   QStringLiteral("searching while scrolled"));

        dialog->setProperty("searchText", QString());
        settle();
        verifyRows(list, 64, f.rooms->visibleCount(),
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
        list->setProperty("contentY", 8 * 60.0);
        settle();
        const int before = f.rooms->visibleCount();
        verifyRows(list, 64, before, QStringLiteral("scrolled"));

        f.rooms->setMembership(12, QStringLiteral("invited"));
        settle();
        verifyRows(list, 64, before - 1,
                   QStringLiteral("after a joined room became an invite"));

        f.rooms->setMembership(12, QStringLiteral("joined"));
        settle();
        verifyRows(list, 64, before,
                   QStringLiteral("after the room was joined again"));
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
        verifyRows(list, 38, f.rooms->visibleCount(),
                   QStringLiteral("after open"));

        list->setProperty("contentY", 8 * 42.0);
        settle();
        verifyRows(list, 38, f.rooms->visibleCount(),
                   QStringLiteral("scrolled past the first screen"));

        dialog->setProperty("filter", QStringLiteral("Room number 1"));
        settle();
        verifyRows(list, 38, f.rooms->visibleCount(QStringLiteral("Room number 1")),
                   QStringLiteral("filtering while scrolled"));

        dialog->setProperty("filter", QString());
        settle();
        verifyRows(list, 38, f.rooms->visibleCount(),
                   QStringLiteral("filter cleared while scrolled"));
    }
};

QTEST_MAIN(ForwardDialogListQmlTest)
#include "ForwardDialogListQmlTest.moc"
