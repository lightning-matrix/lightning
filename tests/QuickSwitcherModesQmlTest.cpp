
#include <QtTest/QtTest>

#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlExpression>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QTranslator>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AccountManager.h"
#include "support/SettledClick.h"

namespace {

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 900
    height: 700
    visible: true
    color: AppTheme.background

    QuickSwitcher { id: switcher; objectName: "switcher" }
    function openSwitcher() { switcher.open() }
    function openCommand() { switcher.openCommandMode() }
}
)QML";

}

namespace {

class FreeGermanTranslator : public QTranslator
{
public:
    QString translate(const char *context, const char *sourceText,
                      const char *disambiguation, int n) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        if (qstrcmp(context, "QuickSwitcher") != 0)
            return {};
        const QString src = QString::fromUtf8(sourceText);
        if (src == QLatin1String("Theme: %1"))
            return QStringLiteral("Design: %1");
        if (src == QLatin1String("Open %1"))
            return QStringLiteral("%1 \u00f6ffnen");
        if (src == QLatin1String("Switch to %1"))
            return QStringLiteral("Zu %1 wechseln");
        if (src == QLatin1String("Privacy & security"))
            return QStringLiteral("Datenschutz & Sicherheit");
        if (src == QLatin1String("Try %1"))
            return QStringLiteral("Versuche %1");
        return {};
    }
    bool isEmpty() const override { return false; }
};

}

class QuickSwitcherModesQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;

    QObject *switcher() const
    {
        return m_root->findChild<QObject *>(QStringLiteral("switcher"));
    }

    QQuickItem *field() const
    {
        return m_root->findChild<QQuickItem *>(
            QStringLiteral("quickSwitcherField"));
    }

    QQuickItem *commandRow(int index) const
    {
        auto *list = m_root->findChild<QQuickItem *>(
            QStringLiteral("quickSwitcherCommandList"));
        if (!list)
            return nullptr;
        QMetaObject::invokeMethod(list, "forceLayout");
        QQuickItem *item = nullptr;
        QMetaObject::invokeMethod(list, "itemAtIndex",
                                  Q_RETURN_ARG(QQuickItem *, item),
                                  Q_ARG(int, index));
        return item;
    }

    int commandCount() const
    {
        auto *list = m_root->findChild<QQuickItem *>(
            QStringLiteral("quickSwitcherCommandList"));
        return list ? list->property("count").toInt() : -1;
    }

    QStringList commandTitles() const
    {
        QStringList titles;
        const QVariantList rows =
            switcher()->property("commandRows").value<QVariantList>();
        for (const QVariant &row : rows) {
            const QVariantMap map = row.toMap();
            const QString label = map.value(QStringLiteral("label"))
                                      .toString();
            titles << (label.isEmpty()
                           ? map.value(QStringLiteral("name")).toString()
                           : label);
        }
        return titles;
    }

    void closeSwitcher()
    {
        QMetaObject::invokeMethod(switcher(), "close");
        QTRY_VERIFY(!switcher()->property("visible").toBool());
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("quick-switcher-modes-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("quickswitcherscene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_engine;
        delete m_controller;
    }

    void prefixEntersCommandModeAndLoneBackspaceReturns()
    {
        QMetaObject::invokeMethod(m_root, "openSwitcher");
        QTRY_VERIFY(switcher()->property("opened").toBool());
        QVERIFY(!switcher()->property("commandMode").toBool());

        QVERIFY(field());
        QTest::keyClick(m_window, Qt::Key_Greater);
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QCOMPARE(field()->property("text").toString(), QString());

        QTest::keyClick(m_window, Qt::Key_Backspace);
        QTRY_VERIFY(!switcher()->property("commandMode").toBool());
        QVERIFY(switcher()->property("opened").toBool());
        closeSwitcher();
    }

    void openCommandModeFunctionLandsInCommandMode()
    {
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("opened").toBool());
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        closeSwitcher();
    }

    void commandListOffersOnlyHonestActions()
    {
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);

        (void) m_window->grabWindow();
        QTRY_VERIFY(commandTitles().contains(QStringLiteral("Open Settings")));
        const QStringList titles = commandTitles();
        QVERIFY(titles.contains(QStringLiteral("Saved messages")));
        QVERIFY(titles.contains(QStringLiteral("Threads activity")));
        QVERIFY(titles.contains(QStringLiteral("Use compact layout"))
                || titles.contains(QStringLiteral("Use Lightning layout")));
        QVERIFY(titles.contains(QStringLiteral("Return to room")));
        QVERIFY(titles.contains(QStringLiteral("Open thread root in room")));
        int themeActions = 0;
        for (const QString &title : titles) {
            if (title.startsWith(QStringLiteral("Theme:")))
                ++themeActions;
            QVERIFY2(!title.contains(QStringLiteral("Mute"),
                                     Qt::CaseInsensitive),
                     qPrintable(title));
            QVERIFY2(!title.contains(QStringLiteral("Leave"),
                                     Qt::CaseInsensitive),
                     qPrintable(title));
            QVERIFY2(!title.contains(QStringLiteral("Sign out"),
                                     Qt::CaseInsensitive),
                     qPrintable(title));
            QVERIFY2(!title.contains(QStringLiteral("file"),
                                     Qt::CaseInsensitive),
                     qPrintable(title));
        }
        QCOMPARE(themeActions, 12);
        closeSwitcher();
    }

    void themeActionAppliesTheExistingWritableProperty()
    {
        const SettingsManager::Theme before = m_controller->settings()->theme();
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);

        QVERIFY(field());
        field()->setProperty("text", QStringLiteral("deep teal"));
        QTRY_VERIFY(commandCount() >= 1);
        auto findDeepTeal = [this]() -> QQuickItem * {
            for (int i = 0; i < commandCount(); ++i) {
                QQuickItem *candidate = commandRow(i);
                if (!candidate)
                    continue;
                auto *title = candidate->findChild<QQuickItem *>(
                    QStringLiteral("commandRowTitle"));
                if (title && title->property("text").toString().contains(
                        QStringLiteral("Deep Teal")))
                    return candidate;
            }
            return nullptr;
        };
        QTRY_VERIFY2(findDeepTeal() != nullptr,
                     "no Deep Teal theme action after filtering");
        QVERIFY(testsupport::clickWhenSettled(m_window, findDeepTeal()));
        QTRY_COMPARE(int(m_controller->settings()->theme()), 10);
        QTRY_VERIFY(!switcher()->property("visible").toBool());
        m_controller->settings()->setTheme(before);
    }

private:
    int rowsFor(const QString &query)
    {
        field()->setProperty("text", query);
        return switcher()->property("commandRows").value<QVariantList>().size();
    }

    void checkHintExamplesWork(int minExamples)
    {
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);
        const QStringList examples =
            switcher()->property("commandHintExamples").toStringList();
        QVERIFY2(examples.size() >= minExamples, qPrintable(examples.join('|')));
        const QString hint = switcher()->property("commandHintText").toString();
        for (const QString &example : examples) {
            QVERIFY2(hint.contains(example), qPrintable(example));
            QVERIFY2(rowsFor(example) >= 1,
                     qPrintable(QStringLiteral("no action for hint example: ")
                                + example));
        }
        field()->setProperty("text", QString());
        closeSwitcher();
    }

private slots:
    void everyWordMatchesInAnyOrderIgnoringCasePunctuationAndAccents()
    {
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);
        QVERIFY(rowsFor(QStringLiteral("theme indigo night")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("night indigo theme")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("THEME: Indigo-Night")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("indigo-night")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("open  privacy")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("security privacy")) >= 1);
        QCOMPARE(rowsFor(QStringLiteral("indigo zzzz")), 0);
        QVERIFY(rowsFor(QStringLiteral("priv")) >= 1);
        field()->setProperty("text", QString());
        closeSwitcher();
    }

    void hintExamplesWorkVerbatimInEnglish()
    {
        checkHintExamplesWork(2);
    }

    // Repeater delegates have no QObject parent, so the visual tree is the way
    // in; the chip is the item that is selectable and names itself "People".
    static QQuickItem *scopeChipIn(QQuickItem *parent, const QString &label)
    {
        for (QQuickItem *child : parent->childItems()) {
            if (child->property("selected").isValid()) {
                if (QQmlContext *ctx = qmlContext(child)) {
                    QQmlExpression ex(ctx, child,
                                      QStringLiteral("Accessible.name"));
                    if (!ex.hasError()
                        && ex.evaluate().toString().compare(
                               label, Qt::CaseInsensitive) == 0)
                        return child;
                }
            }
            if (QQuickItem *hit = scopeChipIn(child, label))
                return hit;
        }
        return nullptr;
    }
    QQuickItem *scopeChip(const QString &label) const
    {
        return scopeChipIn(m_window->contentItem(), label);
    }

    void commandScopeListsOnlyPeopleAndActivatesTheDm()
    {
        if (switcher()->property("opened").toBool())
            closeSwitcher();
        const QString before = m_controller->property("currentRoomId").toString();
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);
        auto *model = m_controller->property("quickSwitcher").value<QObject *>();
        QVERIFY(model);
        QTRY_VERIFY(model->property("count").toInt() > 0);
        int roomsInModel = 0;
        const int modelCount = model->property("count").toInt();
        for (int i = 0; i < modelCount; ++i) {
            QVariantMap row;
            QMetaObject::invokeMethod(model, "resultAt", Q_RETURN_ARG(QVariantMap, row),
                                      Q_ARG(int, i));
            if (row.value(QStringLiteral("category")).toString()
                != QLatin1String("dm"))
                ++roomsInModel;
        }
        QVERIFY2(roomsInModel > 0,
                 "the fixture offers no non-DM row for the scope to hide");

        QQuickItem *people = scopeChip(QStringLiteral("people"));
        QVERIFY2(people, "no People scope chip");
        QQmlExpression checked(qmlContext(people), people,
                               QStringLiteral("Accessible.checked"));
        QVERIFY2(!checked.hasError(), qPrintable(checked.error().toString()));
        QVERIFY2(!checked.evaluate().toBool(),
                 "the People scope reads as selected before it is chosen");
        QVERIFY(testsupport::clickWhenSettled(m_window, people));

        QTRY_COMPARE(switcher()->property("commandScope").toString(),
                     QStringLiteral("people"));
        QVERIFY2(checked.evaluate().toBool(),
                 "the selected People scope is not Accessible.checked");
        const QVariantList rows =
            switcher()->property("commandRows").value<QVariantList>();
        QVERIFY2(!rows.isEmpty(), "the People scope hid every person");
        QStringList ids;
        for (const QVariant &row : rows) {
            const QVariantMap map = row.toMap();
            QVERIFY2(map.value(QStringLiteral("kind")).toString()
                         == QLatin1String("entity")
                         && map.value(QStringLiteral("category")).toString()
                                == QLatin1String("dm"),
                     qPrintable(map.value(QStringLiteral("name")).toString()
                                + " leaked into the People scope"));
            const QString roomId = map.value(QStringLiteral("roomId")).toString();
            // Display values stay exactly what the model holds: the fold is
            // for matching, never for what the row shows or routes to.
            int index = -1;
            QVERIFY(QMetaObject::invokeMethod(model, "indexOfRoom",
                                              Q_RETURN_ARG(int, index),
                                              Q_ARG(QString, roomId)));
            QVERIFY(index >= 0);
            QVariantMap source;
            QVERIFY(QMetaObject::invokeMethod(model, "resultAt",
                                              Q_RETURN_ARG(QVariantMap, source),
                                              Q_ARG(int, index)));
            QCOMPARE(map.value(QStringLiteral("subtitle")).toString(),
                     source.value(QStringLiteral("subtitle")).toString());
            ids << roomId;
        }

        field()->forceActiveFocus();
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_VERIFY(!switcher()->property("visible").toBool());
        QTRY_COMPARE(m_controller->property("currentRoomId").toString(),
                     ids.first());
        if (!before.isEmpty())
            m_controller->openRoom(before);
    }

    void switchExampleIsOfferedAndWorksWithAnotherAccount()
    {
        m_controller->settings()->saveSession(
            QStringLiteral("https://one.example.org"),
            QStringLiteral("@bob:example.org"), QStringLiteral("BOBDEV"),
            QStringLiteral("bob-token-fixture"));
        m_controller->settings()->saveSession(
            QStringLiteral("https://two.example.org"),
            QStringLiteral("@alice:example.org"), QStringLiteral("ALICEDEV"),
            QStringLiteral("alice-token-fixture"));
        m_controller->accounts()->setActiveUser(QStringLiteral("@bob:example.org"));
        m_controller->accounts()->updateProfile(
            QStringLiteral("@alice:example.org"), QStringLiteral("alice"),
            QString());
        QTRY_VERIFY(switcher()->property("hasOtherAccount").toBool());
        FreeGermanTranslator de;
        QVERIFY(QCoreApplication::installTranslator(&de));
        m_engine->retranslate();
        checkHintExamplesWork(3);
        QVERIFY(switcher()->property("commandHintText").toString()
                    .contains(QStringLiteral("Zu alice wechseln")));
        QCoreApplication::removeTranslator(&de);
        m_engine->retranslate();
        checkHintExamplesWork(3);
    }

    void hintExamplesWorkVerbatimInAFreelyTranslatedGerman()
    {
        FreeGermanTranslator de;
        QVERIFY(QCoreApplication::installTranslator(&de));
        m_engine->retranslate();
        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        const QString hint = switcher()->property("commandHintText").toString();
        QVERIFY2(hint.startsWith(QStringLiteral("Versuche")), qPrintable(hint));
        closeSwitcher();
        checkHintExamplesWork(2);
        QCoreApplication::removeTranslator(&de);
        m_engine->retranslate();
    }

    void anArabicMarkedActionMatchesItsBareQuery()
    {
        if (switcher()->property("opened").toBool())
            closeSwitcher();
        const auto closeOnExit = qScopeGuard([this] {
            if (switcher()->property("opened").toBool())
                closeSwitcher();
        });
        Q_UNUSED(closeOnExit);
        struct ArabicStub : QTranslator {
            QString translate(const char *context, const char *source,
                              const char *, int) const override
            {
                if (qstrcmp(context, "QuickSwitcher") == 0
                    && qstrcmp(source, "Open Settings") == 0)
                    return QStringLiteral(
                        "\u0627\u0641\u0652\u062a\u062d \u0627\u0644\u0625\u0639"
                        "\u062f\u0627\u062f\u0627\u062a\u064c");
                return {};
            }
            bool isEmpty() const override { return false; }
        } stub;
        QVERIFY(QCoreApplication::installTranslator(&stub));
        auto cleanup = qScopeGuard([&] {
            QCoreApplication::removeTranslator(&stub);
        });
        m_engine->retranslate();

        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);
        // The bare word without the sukun and tanwin marks must find the
        // marked label.
        QVERIFY(rowsFor(QStringLiteral("\u0627\u0641\u062a\u062d")) >= 1);
        QVERIFY(rowsFor(QStringLiteral(
                    "\u0627\u0641\u062a\u062d \u0627\u0644\u0625\u0639"
                    "\u062f\u0627\u062f\u0627\u062a")) >= 1);
        QVERIFY(rowsFor(QStringLiteral("settings")) >= 1);
        QVERIFY2(rowsFor(QStringLiteral("zzzz")) == 0, "no query should not match");
        field()->setProperty("text", QString());
        closeSwitcher();
    }

    void aGreekFinalSigmaQueryFindsTheAction()
    {
        if (switcher()->property("opened").toBool())
            closeSwitcher();
        const auto closeOnExit = qScopeGuard([this] {
            if (switcher()->property("opened").toBool())
                closeSwitcher();
        });
        Q_UNUSED(closeOnExit);
        struct GreekStub : QTranslator {
            QString translate(const char *context, const char *source,
                              const char *, int) const override
            {
                if (qstrcmp(context, "QuickSwitcher") == 0
                    && qstrcmp(source, "Open Settings") == 0)
                    return QStringLiteral("\u03a3\u039f\u03a6\u0399\u0391\u03a3");
                return {};
            }
            bool isEmpty() const override { return false; }
        } stub;
        QVERIFY(QCoreApplication::installTranslator(&stub));
        auto cleanup = qScopeGuard([&] {
            QCoreApplication::removeTranslator(&stub);
        });
        m_engine->retranslate();

        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);
        // Typed without the final form the label uses: the case fold has to
        // make sigma and final sigma the same letter.
        QVERIFY(rowsFor(QStringLiteral(
                    "\u03c3\u03bf\u03c6\u03b9\u03b1\u03c3")) >= 1);
        QVERIFY(rowsFor(QStringLiteral(
                    "\u03c3\u03bf\u03c6\u03b9\u03b1\u03c2")) >= 1);
        field()->setProperty("text", QString());
        closeSwitcher();
    }

    void escapeDismissesTheModal()
    {
        QMetaObject::invokeMethod(m_root, "openSwitcher");
        QTRY_VERIFY(switcher()->property("opened").toBool());
        QTest::keyClick(m_window, Qt::Key_Escape);
        QTRY_VERIFY(!switcher()->property("visible").toBool());
    }

    void navigateInviteRoutingStillOpensNeverAccepts()
    {
        QFile file(QStringLiteral(QML_DIR "/QuickSwitcher.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString content = QString::fromUtf8(file.readAll());
        QVERIFY(content.contains(QStringLiteral("app.openRoom(r.roomId)")));
        QVERIFY(!content.contains(QStringLiteral("acceptInvite")));
        QVERIFY(!content.contains(QStringLiteral("qsTr(\"Files\")")));
    }

    void commandRowsShowTheUsersActualBinding()
    {
        auto *shortcuts = m_controller->shortcuts();
        const auto restore = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("app.openSettings"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("app.openSettings"),
                                       QStringLiteral("Ctrl+Alt+O")), QString());

        QMetaObject::invokeMethod(m_root, "openCommand");
        QTRY_VERIFY(switcher()->property("commandMode").toBool());
        QTRY_VERIFY(commandCount() > 0);

        int row = -1;
        const QVariantList rows =
            switcher()->property("commandRows").value<QVariantList>();
        for (int i = 0; i < rows.size(); ++i) {
            const QVariantMap map = rows.at(i).toMap();
            if (map.value(QStringLiteral("id")).toString()
                    == QLatin1String("open-settings"))
                row = i;
        }
        QVERIFY2(row >= 0, "the open-settings command row is missing");
        QCOMPARE(rows.at(row).toMap().value(QStringLiteral("sequence")).toString(),
                 QStringLiteral("Ctrl+Alt+O"));

        auto *delegate = commandRow(row);
        QVERIFY2(delegate, "the command row delegate was not created");
        auto *keys = delegate->findChild<QQuickItem *>(
            QStringLiteral("commandRowKeys"));
        QVERIFY2(keys, "the command row shows no key cap");
        QCOMPARE(keys->property("keys").toString(), QStringLiteral("Ctrl+Alt+O"));
        QTRY_VERIFY(keys->isVisible());
        closeSwitcher();
    }
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QuickSwitcherModesQmlTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "QuickSwitcherModesQmlTest.moc"
