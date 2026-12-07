#include "app/MeetingNotesController.h"

#include <QFile>
#include <QFont>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>

#include <memory>

// The call stage's meeting-notes panel, driven against the REAL controller:
// add an agenda point and a follow-up, mark the follow-up done, edit a note,
// export through the chooser stub, close. Nothing in this path touches the
// network — the controller holds no client at all.
class CallAgendaPanelQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_home;

    struct Fixture {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<MeetingNotesController> notes;
        QObject *app = nullptr;
        QObject *window = nullptr;
        QQuickItem *panel = nullptr;
        QStringList warnings;
    };

    bool make(Fixture &f, const QString &fileName)
    {
        f.engine = std::make_unique<QQmlApplicationEngine>();
        f.notes = std::make_unique<MeetingNotesController>();
        f.notes->setAuthorSource([] { return QStringLiteral("Alice"); });
        f.notes->openFor(m_home.filePath(fileName));
        connect(f.engine.get(), &QQmlEngine::warnings, this,
                [&f](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        f.warnings << e.toString();
                });
        f.engine->rootContext()->setContextProperty(QStringLiteral("testNotes"),
                                                    f.notes.get());
        QQmlComponent appComp(f.engine.get());
        appComp.setData(R"QML(
import QtQuick
QtObject {
    property var meetingNotes: testNotes
    property var settings: QtObject { property string clockTimeFormat: "hh:mm" }
    function defaultFileDialogFolder() { return "" }
    property var files: QtObject {
        property var lastRequest: null
        property int requestCount: 0
        signal finished(int id, bool ok, var urls, string filter)
        function open(options) {
            lastRequest = options
            requestCount += 1
            return requestCount
        }
    }
}
)QML",
                             QUrl());
        f.app = appComp.create();
        if (!f.app) {
            qWarning() << appComp.errorString();
            return false;
        }
        f.app->setParent(f.engine.get());
        f.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    f.app);

        QQmlComponent comp(f.engine.get());
        comp.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    visible: true
    width: 900
    height: 700
    CallAgendaPanel {
        id: panel
        objectName: "panel"
        anchors.centerIn: parent
        width: 360
        height: 520
        roomId: "!room:example.org"
    }
}
)QML",
                      QUrl());
        f.window = comp.create();
        if (!f.window) {
            qWarning() << comp.errorString();
            return false;
        }
        f.window->setParent(f.engine.get());
        f.panel = f.window->findChild<QQuickItem *>(QStringLiteral("panel"));
        if (!f.panel)
            return false;
        auto *w = qobject_cast<QQuickWindow *>(f.window);
        if (!w)
            return false;
        w->show();
        if (!QTest::qWaitForWindowExposed(w, 5000))
            return false;
        settle();
        return true;
    }

    static void settle()
    {
        for (int i = 0; i < 5; ++i) {
            QCoreApplication::processEvents();
            QTest::qWait(20);
        }
    }

    static QObject *child(const Fixture &f, const QString &name)
    {
        return f.panel->findChild<QObject *>(name);
    }

    // A view's delegate objects are children of its content item, not of the
    // item tree QObject::findChild walks, so visuals are searched by hand.
    static QQuickItem *visual(QQuickItem *root, const QString &name)
    {
        if (!root)
            return nullptr;
        if (root->objectName() == name)
            return root;
        for (QQuickItem *c : root->childItems())
            if (QQuickItem *found = visual(c, name))
                return found;
        return nullptr;
    }

    static QQuickItem *rowAt(const Fixture &f, int index)
    {
        auto *list = qobject_cast<QQuickItem *>(
            child(f, QStringLiteral("callAgendaList")));
        if (!list)
            return nullptr;
        auto *content =
            list->property("contentItem").value<QQuickItem *>();
        if (!content)
            return nullptr;
        for (QQuickItem *c : content->childItems())
            if (c->objectName() == QLatin1String("callAgendaRow")
                && c->property("index").toInt() == index)
                return c;
        return nullptr;
    }

    static QQuickItem *rowVisual(const Fixture &f, int index,
                                 const QString &name)
    {
        return visual(rowAt(f, index), name);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("call-agenda-test"));
    }

    void thePanelFeedsTheRealController()
    {
        Fixture f;
        QVERIFY(make(f, QStringLiteral("meeting-notes.json")));
        // The room binding landed: the controller is scoped to the call's room.
        QTRY_COMPARE(f.notes->currentRoomId(),
                     QStringLiteral("!room:example.org"));

        auto *field = child(f, QStringLiteral("callAgendaInput"));
        QVERIFY(field);
        field->setProperty("text",
                           QStringLiteral("Decide the launch date"));
        QVERIFY(QMetaObject::invokeMethod(
            child(f, QStringLiteral("callAgendaAddButton")), "clicked"));
        QTRY_COMPARE(f.notes->entries().size(), 1);
        QCOMPARE(f.notes->entries().constFirst().kind,
                 QStringLiteral("agenda"));
        QCOMPARE(f.notes->entries().constFirst().author,
                 QStringLiteral("Alice"));
        QCOMPARE(field->property("text").toString(), QString());

        // The view instantiates its delegate on a later polish pass.
        QTRY_COMPARE(qobject_cast<QQuickItem *>(
                         child(f, QStringLiteral("callAgendaList")))
                         ->property("count").toInt(), 1);
        QTRY_VERIFY(rowAt(f, 0) != nullptr);
        QTRY_VERIFY(rowVisual(f, 0, QStringLiteral("callAgendaRowMeta"))
                    != nullptr);
        auto *meta = rowVisual(f, 0, QStringLiteral("callAgendaRowMeta"));
        QVERIFY(meta);
        QTRY_VERIFY(meta->property("text").toString().contains(
            QStringLiteral("Alice")));
        auto *agendaText = rowVisual(f, 0, QStringLiteral("callAgendaRowText"));
        QVERIFY(agendaText);
        QCOMPARE(agendaText->property("text").toString(),
                 QStringLiteral("Decide the launch date"));

        // Follow-ups tab: the agenda row is out of the list, a new follow-up
        // is added and marked done from the row.
        auto *tabs = visual(f.panel, QStringLiteral("callAgendaTabs_followup"));
        QVERIFY(tabs);
        QVERIFY(QMetaObject::invokeMethod(tabs, "clicked"));
        QTRY_COMPARE(qobject_cast<QQuickItem *>(
                         child(f, QStringLiteral("callAgendaList")))
                         ->property("count").toInt(), 0);
        QCOMPARE(f.notes->entries().size(), 1);
        field->setProperty("text", QStringLiteral("Send the summary"));
        QVERIFY(QMetaObject::invokeMethod(
            child(f, QStringLiteral("callAgendaAddButton")), "clicked"));
        QTRY_COMPARE(qobject_cast<QQuickItem *>(
                         child(f, QStringLiteral("callAgendaList")))
                         ->property("count").toInt(), 1);
        QCOMPARE(f.notes->entries().size(), 2);
        QVERIFY(!f.notes->entries().at(1).done);
        QTRY_VERIFY(rowVisual(f, 0, QStringLiteral("callAgendaDoneToggle"))
                    != nullptr);
        QVERIFY(QMetaObject::invokeMethod(
            rowVisual(f, 0, QStringLiteral("callAgendaDoneToggle")),
            "clicked"));
        QTRY_VERIFY(f.notes->entries().at(1).done);
        // The done row renders struck through and offers the clear action.
        // The model reset rebuilds the delegate, so it is looked up per poll.
        QTRY_VERIFY(rowVisual(f, 0, QStringLiteral("callAgendaRowText"))
                    && rowVisual(f, 0, QStringLiteral("callAgendaRowText"))
                           ->property("font").value<QFont>().strikeOut());
        QTRY_VERIFY(child(f, QStringLiteral("callAgendaClearDone")) != nullptr);
        QVERIFY(QMetaObject::invokeMethod(
            child(f, QStringLiteral("callAgendaClearDone")), "clicked"));
        QTRY_COMPARE(f.notes->entries().size(), 1);

        QVERIFY2(f.warnings.isEmpty(),
                 qPrintable(f.warnings.join(QLatin1Char('\n'))));
    }

    void thePanelEditsAndExportsTheNotes()
    {
        Fixture f;
        QVERIFY(make(f, QStringLiteral("meeting-notes-edit.json")));
        QCOMPARE(f.notes->add(QStringLiteral("!room:example.org"),
                              QStringLiteral("agenda"),
                              QStringLiteral("Welcome")),
                 QStringLiteral("1"));

        QTRY_VERIFY(rowVisual(f, 0, QStringLiteral("callAgendaRowText"))
                    != nullptr);
        auto *text = rowVisual(f, 0, QStringLiteral("callAgendaRowText"));
        QVERIFY(text);
        QTRY_COMPARE(text->property("text").toString(),
                     QStringLiteral("Welcome"));
        QTRY_VERIFY(text->width() > 0 && text->height() > 0);
        QVERIFY(QMetaObject::invokeMethod(
            f.panel, "startEdit",
            Q_ARG(QVariant, QVariant(f.notes->items().at(0).toMap()))));
        auto *edit = rowVisual(f, 0, QStringLiteral("callAgendaEditField"));
        QVERIFY(edit);
        QTRY_VERIFY(edit->property("visible").toBool());
        QCOMPARE(edit->property("text").toString(), QStringLiteral("Welcome"));
        edit->setProperty("text",
                          QStringLiteral("Welcome and the agenda"));
        QVERIFY(QMetaObject::invokeMethod(edit, "accepted"));
        QTRY_COMPARE(f.notes->entries().constFirst().text,
                     QStringLiteral("Welcome and the agenda"));

        QVERIFY(QMetaObject::invokeMethod(
            child(f, QStringLiteral("callAgendaExportButton")), "clicked"));
        QObject *chooser = f.app->property("files").value<QObject *>();
        QVERIFY(chooser);
        QCOMPARE(chooser->property("requestCount").toInt(), 1);
        const QVariantMap request = chooser->property("lastRequest").toMap();
        QVERIFY(request.value(QStringLiteral("currentName"))
                    .toString()
                    .startsWith(QStringLiteral("lightning-meeting-notes-")));

        const QString out =
            m_home.filePath(QStringLiteral("exported-notes.txt"));
        QSignalSpy finished(f.notes.get(),
                            &MeetingNotesController::exportFinished);
        QVERIFY(QMetaObject::invokeMethod(chooser, "finished", Q_ARG(int, 1),
                                          Q_ARG(bool, true),
                                          Q_ARG(QVariant,
                                                QVariantList{ QUrl::fromLocalFile(out) }),
                                          Q_ARG(QString, QString())));
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(0).toBool(), true);
        QFile exportedFile(out);
        QVERIFY(exportedFile.open(QIODevice::ReadOnly));
        const QString written = QString::fromUtf8(exportedFile.readAll());
        QVERIFY(written.contains(QStringLiteral("Welcome and the agenda")));
        QVERIFY(written.contains(QStringLiteral("(Alice)")));

        QSignalSpy closed(f.panel, SIGNAL(closeRequested()));
        QVERIFY(QMetaObject::invokeMethod(
            child(f, QStringLiteral("callAgendaCloseButton")), "clicked"));
        QCOMPARE(closed.size(), 1);
        QVERIFY2(f.warnings.isEmpty(),
                 qPrintable(f.warnings.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(CallAgendaPanelQmlTest)
#include "CallAgendaPanelQmlTest.moc"
