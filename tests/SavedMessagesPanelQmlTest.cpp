#include <QtTest/QtTest>

#include <memory>

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>

class SavedMessagesPanelQmlTest : public QObject
{
    Q_OBJECT

    static constexpr int kCloseOnPressOutside = 0x1;
    static constexpr int kCloseOnEscape = 0x10;

    struct Fixture {
        std::unique_ptr<QQmlApplicationEngine> engine;
        QObject *app = nullptr;
        QObject *saved = nullptr;
        QObject *window = nullptr;
        QObject *panel = nullptr;
    };

    static void settle()
    {
        for (int i = 0; i < 5; ++i) {
            QCoreApplication::processEvents();
            QTest::qWait(20);
        }
    }

    bool make(Fixture &f)
    {
        f.engine = std::make_unique<QQmlApplicationEngine>();
        QQmlComponent appComp(f.engine.get());
        appComp.setData(R"QML(
import QtQuick
QtObject {
    property var savedMessages: QtObject {
        property var entries: []
        property string typeFilter: ""
        property string roomFilter: ""
        property string query: ""
        property string collectionFilter: ""
        property bool searchLoading: false
        property bool searchPaused: false
        property bool loaded: true
        property string error: ""
        property string metaError: ""
        property string capacityNotice: ""
        property int count: entries.length
        property int unsearchedCount: 0
        property bool supported: true
        property bool busy: false
        property bool undoAvailable: false
        property var rooms: []
        property var collectionNames: []
        function refresh() {}
        function refreshPreviews() {}
        function pauseResolving() {}
        function resolveVisible(a, b) {}
        function clearFilters() {}
        function undoRemove() {}
        function remove(r, e) {}
        function setNoteFor(r, e, n) {}
        function setCollectionsFor(r, e, c) {}
        function setLinkRead(r, e, v) {}
        function retryPreview(r, e) {}
        function open(r, e, t) {}
        function openRoom(r) {}
        function openRoot(r, t) {}
        function openLink(u) {}
    }
    function noteClipboardCopy() {}
}
)QML",
                         QUrl());
        f.app = appComp.create();
        if (!f.app) {
            qWarning() << appComp.errorString();
            return false;
        }
        f.app->setParent(f.engine.get());
        f.saved = f.app->property("savedMessages").value<QObject *>();
        f.engine->rootContext()->setContextProperty("app", f.app);
        setEntries(f, 3);

        QQmlComponent comp(f.engine.get());
        comp.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    visible: true
    width: 900
    height: 800
    SavedMessagesPanel { id: panel; objectName: "panel" }
}
)QML",
                     QUrl());
        f.window = comp.create();
        if (!f.window) {
            qWarning() << comp.errorString();
            return false;
        }
        f.panel = f.window->findChild<QObject *>(QStringLiteral("panel"));
        if (!f.panel)
            return false;
        QMetaObject::invokeMethod(f.panel, "openPanel");
        settle();
        return true;
    }

    static void setEntries(Fixture &f, int n)
    {
        QVariantList entries;
        for (int i = 0; i < n; ++i) {
            QVariantMap e;
            e.insert(QStringLiteral("roomId"), QStringLiteral("!r:x"));
            e.insert(QStringLiteral("roomName"), QStringLiteral("Room"));
            e.insert(QStringLiteral("eventId"), QStringLiteral("$e%1").arg(i));
            e.insert(QStringLiteral("threadRootId"), QString());
            e.insert(QStringLiteral("senderName"), QStringLiteral("Bob"));
            e.insert(QStringLiteral("preview"), QStringLiteral("hello %1").arg(i));
            e.insert(QStringLiteral("note"), QString());
            e.insert(QStringLiteral("collections"), QVariantList());
            e.insert(QStringLiteral("savedAtMs"), 1000);
            e.insert(QStringLiteral("resolved"), true);
            e.insert(QStringLiteral("available"), true);
            e.insert(QStringLiteral("failed"), false);
            e.insert(QStringLiteral("linkRead"), false);
            e.insert(QStringLiteral("linkUrl"), QString());
            entries << e;
        }
        f.saved->setProperty("entries", entries);
    }

    static QList<QQuickItem *> rows(QObject *panel)
    {
        QList<QQuickItem *> out;
        auto *list = panel->findChild<QQuickItem *>(QStringLiteral("savedMessagesList"));
        if (!list)
            return out;
        auto *content = list->property("contentItem").value<QQuickItem *>();
        if (!content)
            return out;
        for (QQuickItem *child : content->childItems()) {
            if (child->property("editing").isValid())
                out << child;
        }
        return out;
    }

    static int policy(const Fixture &f) { return f.panel->property("closePolicy").toInt(); }

private Q_SLOTS:
    void aRowBeingEditedStopsTheBackdropFromClosingThePanel()
    {
        Fixture f;
        QVERIFY(make(f));
        const QList<QQuickItem *> r = rows(f.panel);
        QVERIFY2(r.size() >= 2, qPrintable(QString::number(r.size())));
        QVERIFY(policy(f) & kCloseOnPressOutside);
        QVERIFY(policy(f) & kCloseOnEscape);

        QVERIFY(r[0]->setProperty("editing", true));
        QVERIFY(r[1]->setProperty("editing", true));
        QVERIFY(!(policy(f) & kCloseOnPressOutside));
        QVERIFY(policy(f) & kCloseOnEscape);
        QCOMPARE(f.panel->property("editingRows").toInt(), 2);

        QVERIFY(r[0]->setProperty("editing", false));
        QVERIFY(!(policy(f) & kCloseOnPressOutside));
        QVERIFY(r[1]->setProperty("editing", false));
        QVERIFY(policy(f) & kCloseOnPressOutside);
        QCOMPARE(f.panel->property("editingRows").toInt(), 0);
    }

    void aBackdropPressKeepsThePanelOpenWhileARowIsEditedAndClosesItAfter()
    {
        Fixture f;
        QVERIFY(make(f));
        auto *w = qobject_cast<QQuickWindow *>(f.window);
        QVERIFY(w);
        const QList<QQuickItem *> r = rows(f.panel);
        QVERIFY(!r.isEmpty());
        QVERIFY(r[0]->setProperty("editing", true));
        QTest::mouseClick(w, Qt::LeftButton, {}, QPoint(10, 10));
        settle();
        QVERIFY(f.panel->property("visible").toBool());
        QVERIFY(r[0]->setProperty("editing", false));
        QTest::mouseClick(w, Qt::LeftButton, {}, QPoint(10, 10));
        QTRY_VERIFY(!f.panel->property("visible").toBool());
    }

    void rowsRemovedWhileEditedDoNotLeaveTheCounterRaised()
    {
        Fixture f;
        QVERIFY(make(f));
        const QList<QQuickItem *> r = rows(f.panel);
        QVERIFY(r.size() >= 2);
        QVERIFY(r[0]->setProperty("editing", true));
        QVERIFY(r[1]->setProperty("editing", true));
        QCOMPARE(f.panel->property("editingRows").toInt(), 2);

        setEntries(f, 1);
        settle();
        const QList<QQuickItem *> after = rows(f.panel);
        QVERIFY(after.size() >= 1);
        for (QQuickItem *row : after)
            QVERIFY(!row->property("editing").toBool());
        QCOMPARE(f.panel->property("editingRows").toInt(), 0);
        QVERIFY(policy(f) & kCloseOnPressOutside);
    }
};

QTEST_MAIN(SavedMessagesPanelQmlTest)
#include "SavedMessagesPanelQmlTest.moc"
