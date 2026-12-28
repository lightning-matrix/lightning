// The settings page's own controls: radio group, edit in place, link and pill
// buttons, section card, confirm dialog.
#include <QtTest/QtTest>
#include <QAccessible>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>

namespace {
constexpr const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ApplicationWindow {
    id: win
    width: 700
    height: 900
    visible: true

    property int stored: 2
    property int picks: 0
    property int lone: 7
    property string name: "Alice"
    property string owner: "@alice:example.org"
    property string failure: ""
    property bool saving: false
    property var saves: []
    property int cancels: 0
    property int accepted: 0
    property int confirmed: 0

    ColumnLayout {
        x: 20
        y: 20
        width: 600
        spacing: 12
        Button { objectName: "before"; text: "before" }
        SettingsRadioGroup {
            objectName: "group"
            model: [
                { label: "One", value: 0, tip: "A short help line." },
                { label: "Two", value: 1, enabled: false },
                { label: "Three", value: 2 },
            ]
            current: win.stored
            onActivated: (value) => { win.picks++; win.stored = value }
        }
        SettingsRadioGroup {
            objectName: "unset"
            model: ["a", "b"]
            current: "neither"
        }
        SettingsEditField {
            id: edit
            objectName: "edit"
            fieldName: "editField"
            saveName: "editSave"
            cancelName: "editCancel"
            errorName: "editError"
            label: "Name"
            value: win.name
            owner: win.owner
            error: win.failure
            busy: win.saving
            valid: draft.length > 0 && draft.length <= 10
            onSave: (text) => win.saves = win.saves.concat([text])
            onCancelled: win.cancels++
        }
        SettingsButton { objectName: "pill"; text: "Pill" }
        SettingsButton { objectName: "link"; kind: "ghost"; text: "Link" }
        AppButton { objectName: "plain"; text: "Plain" }
        AppButton { objectName: "plainGhost"; kind: "ghost"; text: "Ghost" }
        SettingsCard {
            objectName: "firstCard"
            separated: false
            Label { text: "first" }
        }
        SettingsCard {
            objectName: "nextCard"
            Label { objectName: "nextLabel"; text: "next" }
        }
        SettingsCard {
            objectName: "dangerCard"
            danger: true
            Label { text: "danger" }
        }
    }
    AppDialog {
        objectName: "tall"
        width: 300
        title: "Tall"
        showClose: true
        contentItem: DialogBody {
            Repeater { model: 60; Label { text: "Row " + index } }
            AppButton { objectName: "tallLast"; text: "Last" }
        }
    }
    ConfirmDialog {
        objectName: "dialog"
        title: "Really?"
        message: "A sentence that explains what is about to happen, long enough to wrap."
        confirmText: "Do it"
        confirmKind: "dangerPrimary"
        onAccepted: win.accepted++
        onConfirmed: win.confirmed++
    }
}
)QML";
}

class SettingsControlsQmlTest : public QObject
{
    Q_OBJECT

    QQmlEngine m_engine;
    QStringList m_warnings;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }
    QQuickItem *item(const char *name) const
    {
        return findItem(m_window->contentItem(), QLatin1String(name));
    }
    void focus(QQuickItem *it)
    {
        QVERIFY(it);
        it->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(it->hasActiveFocus());
    }
    void click(QQuickItem *it)
    {
        QVERIFY(it);
        QTest::mouseClick(m_window, Qt::LeftButton, {},
                          it->mapToScene(QPointF(it->width() / 2, it->height() / 2))
                              .toPoint());
    }
    QVariant attached(QQuickItem *it, const char *what) const
    {
        QQmlExpression expr(qmlContext(it), it,
                            QStringLiteral("Accessible.%1").arg(QLatin1String(what)));
        return expr.evaluate();
    }
    void typeName(const char *text)
    {
        auto *field = item("editField");
        focus(field);
        QTest::keyClick(m_window, Qt::Key_A, Qt::ControlModifier);
        for (const char *c = text; *c; ++c)
            QTest::keyClick(m_window, *c);
    }

private slots:
    void initTestCase()
    {
        connect(&m_engine, &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &errors) {
                    for (const QQmlError &e : errors)
                        m_warnings << e.toString();
                });
        QQmlComponent component(&m_engine);
        component.setData(QByteArray(kScene), QUrl(QStringLiteral("settingscontrols.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        m_window->requestActivate();
        QTRY_VERIFY(m_window->isActive());
    }
    void cleanupTestCase() { delete m_root; }

    void init()
    {
        m_root->setProperty("name", QStringLiteral("Alice"));
        m_root->setProperty("failure", QString());
        m_root->setProperty("saving", false);
        m_root->setProperty("saves", QVariantList{});
        m_root->setProperty("cancels", 0);
        QVERIFY(QMetaObject::invokeMethod(item("edit"), "reset",
                                          Q_ARG(QVariant, QStringLiteral("Alice"))));
        focus(item("before"));
    }

    // Every case runs first against the value the scene was created with.
    void theStoredValueIsSelectedFromTheStart()
    {
        QVERIFY(item("group_2")->property("selected").toBool());
        QVERIFY(!item("group_0")->property("selected").toBool());
        QVERIFY(attached(item("group_2"), "checked").toBool());
        QCOMPARE(m_root->property("picks").toInt(), 0);
        m_root->setProperty("stored", 0);
        QVERIFY(item("group_0")->property("selected").toBool());
        QVERIFY(!item("group_2")->property("selected").toBool());
        m_root->setProperty("stored", 2);
    }

    void arrowKeysMoveAndSelectAndSkipADisabledOption()
    {
        m_root->setProperty("stored", 0);
        m_root->setProperty("picks", 0);
        focus(item("group_0"));
        QTest::keyClick(m_window, Qt::Key_Down);
        QCOMPARE(m_root->property("stored").toInt(), 2);
        QTRY_VERIFY(item("group_2")->hasActiveFocus());
        QVERIFY(item("group_2")->property("visualFocus").toBool());
        QTest::keyClick(m_window, Qt::Key_Right);
        QCOMPARE(m_root->property("stored").toInt(), 0);
        QTRY_VERIFY(item("group_0")->hasActiveFocus());
        QTest::keyClick(m_window, Qt::Key_Up);
        QCOMPARE(m_root->property("stored").toInt(), 2);
        QCOMPARE(m_root->property("picks").toInt(), 3);
    }

    void theGroupIsOneTabStop()
    {
        m_root->setProperty("stored", 2);
        QVERIFY(item("group_2")->property("focusPolicy").toInt() & Qt::TabFocus);
        QVERIFY(!(item("group_0")->property("focusPolicy").toInt() & Qt::TabFocus));
        QVERIFY(!(item("group_1")->property("focusPolicy").toInt() & Qt::TabFocus));
        // With nothing chosen the first option still has to be reachable.
        QVERIFY(item("unset_a")->property("focusPolicy").toInt() & Qt::TabFocus);
        QVERIFY(!(item("unset_b")->property("focusPolicy").toInt() & Qt::TabFocus));
    }

    void aClickAndSpaceSelect()
    {
        m_root->setProperty("stored", 2);
        click(item("group_0"));
        QCOMPARE(m_root->property("stored").toInt(), 0);
        QVERIFY2(item("group_0")->hasActiveFocus(), "the arrow keys go elsewhere after a click");
        click(item("group_1"));
        QCOMPARE(m_root->property("stored").toInt(), 0);
        m_root->setProperty("stored", 2);
        focus(item("group_0"));
        QTest::keyClick(m_window, Qt::Key_Space);
        QCOMPARE(m_root->property("stored").toInt(), 0);
    }

    void anOptionSaysWhatItIsToAScreenReader()
    {
        auto *one = item("group_0");
        QCOMPARE(attached(one, "role").toInt(), int(QAccessible::RadioButton));
        QCOMPARE(attached(one, "name").toString(), QStringLiteral("One"));
        QCOMPARE(attached(one, "description").toString(),
                 QStringLiteral("A short help line."));
        QVERIFY(one->height() >= 28);
    }

    void enterSavesAChangedValueOnce()
    {
        QVERIFY2(!item("editSave"), "the buttons show while nothing is edited");
        focus(item("editField"));
        QTRY_VERIFY(item("editSave") && item("editCancel"));
        QVERIFY(!item("editSave")->isEnabled());
        QTest::keyClick(m_window, Qt::Key_Return);
        QVERIFY(m_root->property("saves").toList().isEmpty());

        typeName("Bob");
        QTRY_VERIFY(item("editSave")->isEnabled());
        QTest::keyClick(m_window, Qt::Key_Return);
        QCOMPARE(m_root->property("saves").toList(),
                 QVariantList{QStringLiteral("Bob")});
    }

    void aStoredValueWithOuterSpacesIsNoUnsavedChange()
    {
        auto *edit = item("edit");
        QVERIFY(edit);
        m_root->setProperty("name", QStringLiteral("Rokas "));
        QTRY_VERIFY(!edit->property("changed").toBool());
        m_root->setProperty("name", QStringLiteral("Dana"));
        QTRY_COMPARE(item("editField")->property("text").toString(), QStringLiteral("Dana"));
        QVERIFY(!edit->property("changed").toBool());
    }

    void leavingTheFieldNeitherSavesNorForgets()
    {
        typeName("Bob");
        focus(item("before"));
        QVERIFY(m_root->property("saves").toList().isEmpty());
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Bob"));
        QVERIFY2(item("editSave"), "an unsaved change lost its save button");
        // A value arriving from elsewhere does not eat the draft either.
        m_root->setProperty("name", QStringLiteral("Carol"));
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Bob"));
        click(item("editSave"));
        QCOMPARE(m_root->property("saves").toList().size(), 1);
    }

    void escapeAndTheCrossPutTheStoredValueBack()
    {
        typeName("Bob");
        QTest::keyClick(m_window, Qt::Key_Escape);
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Alice"));
        QCOMPARE(m_root->property("cancels").toInt(), 1);
        typeName("Bob");
        click(item("editCancel"));
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Alice"));
        // SettingsScreen's own Escape takes this way in.
        typeName("Bob");
        QVERIFY(QMetaObject::invokeMethod(item("editField"), "revertTyped"));
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Alice"));
        QVERIFY(m_root->property("saves").toList().isEmpty());
    }

    void anInvalidDraftCannotBeSaved()
    {
        typeName("elevenchars");
        QTRY_VERIFY(item("editSave"));
        QVERIFY(!item("editSave")->isEnabled());
        QVERIFY(item("editField")->property("invalid").toBool());
        QTest::keyClick(m_window, Qt::Key_Return);
        QVERIFY(m_root->property("saves").toList().isEmpty());
    }

    void savingThenFailingThenSucceedingIsSaid()
    {
        typeName("Bob");
        m_root->setProperty("saving", true);
        auto *note = item("settingsEditNote");
        QVERIFY(note);
        QCOMPARE(note->property("text").toString(), QStringLiteral("Saving…"));
        QVERIFY(item("editField")->property("readOnly").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Bob"));

        m_root->setProperty("saving", false);
        m_root->setProperty("failure", QStringLiteral("The server refused that name."));
        auto *error = item("editError");
        QVERIFY(error);
        QCOMPARE(error->property("text").toString(),
                 QStringLiteral("The server refused that name."));
        QVERIFY(item("editField")->property("invalid").toBool());
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Bob"));

        m_root->setProperty("failure", QString());
        QVERIFY(QMetaObject::invokeMethod(item("edit"), "markSaved"));
        note = item("settingsEditNote");
        QVERIFY(note);
        QCOMPARE(note->property("text").toString(), QStringLiteral("Saved"));
        QVERIFY(!item("edit")->property("changed").toBool());
        m_root->setProperty("name", QStringLiteral("Bob"));
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Bob"));
        QTRY_VERIFY_WITH_TIMEOUT(!item("settingsEditNote"), 4000);
    }

    void aDraftNeverCrossesToAnotherAccount()
    {
        typeName("Secret");
        m_root->setProperty("owner", QStringLiteral("@bob:example.org"));
        QCOMPARE(item("editField")->property("text").toString(), QStringLiteral("Alice"));
        m_root->setProperty("owner", QStringLiteral("@alice:example.org"));
    }

    void everyButtonIsAPillAndOnlyASettingsGhostIsALink()
    {
        const auto radius = [this](const char *name) {
            auto *bg = item(name)->property("background").value<QQuickItem *>();
            return bg->property("radius").toReal() / bg->height();
        };
        QCOMPARE(radius("pill"), 0.5);
        QCOMPARE(radius("plain"), 0.5);
        QVERIFY(item("plainGhost")->property("leftPadding").toReal() > 0.0);
        QVERIFY(!findItem(item("plainGhost"), QStringLiteral("buttonLabel"))
                     ->property("font").value<QFont>().underline());
        auto *link = item("link");
        QCOMPARE(link->property("leftPadding").toReal(), 0.0);
        auto *label = findItem(link, QStringLiteral("buttonLabel"));
        QVERIFY(label && label->property("font").value<QFont>().underline());
        QVERIFY(!findItem(item("pill"), QStringLiteral("buttonLabel"))
                     ->property("font").value<QFont>().underline());
    }

    void aCardIsALineAboveItsContentAndNothingElse()
    {
        auto *first = findItem(item("firstCard"), QStringLiteral("settingsCardSurface"));
        auto *next = findItem(item("nextCard"), QStringLiteral("settingsCardSurface"));
        auto *danger = findItem(item("dangerCard"), QStringLiteral("settingsCardSurface"));
        QVERIFY(first && next && danger);
        QVERIFY(!first->isVisible());
        QCOMPARE(item("firstCard")->property("topPadding").toReal(), 0.0);
        QVERIFY(next->isVisible());
        QCOMPARE(next->height(), 1.0);
        QCOMPARE(next->width(), item("nextCard")->width());
        QCOMPARE(danger->height(), 2.0);
        auto *label = item("nextLabel");
        QVERIFY(label->mapToItem(item("nextCard"), QPointF(0, 0)).y()
                >= next->y() + next->height() + 12);
    }

    void theConfirmDialogStartsOnCancelAndReturnsFocus()
    {
        auto *dialog = m_root->findChild<QObject *>(QStringLiteral("dialog"));
        QVERIFY(dialog);
        auto *before = item("before");
        focus(before);
        QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *cancel = item("confirmDialogCancel");
        auto *confirm = item("confirmDialogConfirm");
        auto *message = item("confirmDialogMessage");
        QVERIFY(cancel && confirm && message);
        QTRY_VERIFY(cancel->hasActiveFocus());
        QVERIFY(message->property("lineCount").toInt() > 1);
        QVERIFY(message->mapToScene(QPointF(0, message->height())).y()
                <= cancel->mapToScene(QPointF(0, 0)).y());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(m_root->property("accepted").toInt(), 0);
        QTRY_VERIFY(before->hasActiveFocus());

        QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(item("confirmDialogConfirm"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(m_root->property("accepted").toInt(), 1);
        QCOMPARE(m_root->property("confirmed").toInt(), 1);
    }

    void aTallDialogStaysInsideTheWindowAndScrolls()
    {
        auto *dialog = m_root->findChild<QObject *>(QStringLiteral("tall"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(dialog->property("implicitHeight").toReal() > m_window->height());
        QCOMPARE(dialog->property("height").toReal(), m_window->height() - 32.0);
        auto *body = dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(body && body->property("overflowing").toBool());
        auto *last = findItem(body, QStringLiteral("tallLast"));
        QVERIFY(last);
        last->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(last->mapToItem(body, QPointF(0, last->height())).y()
                    <= body->height() + 1.0);
        auto *close = findItem(dialog->property("header").value<QQuickItem *>(),
                               QStringLiteral("dialogCloseButton"));
        QVERIFY(close);
        click(close);
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }

    void aConfirmThatCanFailStaysOpen()
    {
        auto *dialog = m_root->findChild<QObject *>(QStringLiteral("dialog"));
        QVERIFY(dialog);
        m_root->setProperty("accepted", 0);
        m_root->setProperty("confirmed", 0);
        dialog->setProperty("closeOnConfirm", false);
        dialog->setProperty("confirmEnabled", false);
        QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(!item("confirmDialogConfirm")->isEnabled());
        dialog->setProperty("confirmEnabled", true);
        click(item("confirmDialogConfirm"));
        QCOMPARE(m_root->property("confirmed").toInt(), 1);
        QCOMPARE(m_root->property("accepted").toInt(), 0);
        QVERIFY(dialog->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        dialog->setProperty("closeOnConfirm", true);
    }

    void noQmlWarnings() { QCOMPARE(m_warnings, QStringList{}); }
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    SettingsControlsQmlTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "SettingsControlsQmlTest.moc"
