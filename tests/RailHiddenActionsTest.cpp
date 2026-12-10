// GitHub #45: with "Show the Spaces rail" off, the Settings button and the
// account menu vanished, because they live only on the rail's bottom cluster.
// RailHiddenActions sits in the room list's header and must be visible ONLY
// while the rail is hidden, so neither is ever drawn twice.
//
// Real AppController on the mock backend; the real SpacesRail and the real
// RailHiddenActions in one scene, visibility driven by the real setting.

#include <QtTest/QtTest>

#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "support/LabsAppHarness.h"

namespace {
constexpr auto kScene = R"QML(
import QtQuick
import MatrixClient
Window {
    visible: true
    width: 800
    height: 600
    SpacesRail {
        objectName: "scenRail"
        x: 0; y: 0; width: 68; height: 600
        visible: app.settings.spacesRailVisible
    }
    RailHiddenActions {
        objectName: "scenActions"
        x: 300; y: 20
    }
}
)QML";

// Both RailHiddenActions instances the room list keeps (expanded + compact).
// The layout passes chooserHost so only the one it shows answers a link prompt.
constexpr auto kTwoHostScene = R"QML(
import QtQuick
import MatrixClient
Window {
    visible: true
    width: 900
    height: 600
    RailHiddenActions {
        objectName: "linkHostHeader"
        x: 20; y: 20
    }
    RailHiddenActions {
        objectName: "linkHostCompact"
        x: 420; y: 20
        vertical: true
    }
}
)QML";

QObject *cardInPopup(QObject *popup, QObject *window, const QString &userId)
{
    QQuickItem *list = nullptr;
    if (auto *content = qvariant_cast<QQuickItem *>(
            popup->property("contentItem")))
        list = content->findChild<QQuickItem *>(
            QStringLiteral("identityCardList"));
    if (!list) {
        const auto lists = window->findChildren<QQuickItem *>(
            QStringLiteral("identityCardList"));
        for (QQuickItem *candidate : lists) {
            if (candidate->isVisible()) {
                list = candidate;
                break;
            }
        }
    }
    if (!list)
        return nullptr;
    const int count = list->property("count").toInt();
    for (int i = 0; i < count; ++i) {
        QQuickItem *item = nullptr;
        QMetaObject::invokeMethod(list, "itemAtIndex",
                                  Q_RETURN_ARG(QQuickItem *, item),
                                  Q_ARG(int, i));
        if (item && item->objectName()
                        == QStringLiteral("identityCard_") + userId)
            return item;
    }
    return nullptr;
}
}

class RailHiddenActionsTest : public QObject
{
    Q_OBJECT
    QTemporaryDir m_configHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;

    QQuickItem *item(const char *name) const
    {
        return m_root->findChild<QQuickItem *>(QString::fromLatin1(name));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("rail-hidden-actions-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(10000));
        QVERIFY(m_controller->loggedIn());

        m_engine = new QQmlEngine;
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene),
                          QUrl(QStringLiteral("railhiddenscene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        auto *win = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_engine;
        delete m_controller;
    }

    void railShownMeansTheHeaderActionsAreAbsent()
    {
        m_controller->settings()->setSpacesRailVisible(true);
        QTRY_VERIFY(item("railSettingsButton")->isVisible());
        QVERIFY(item("railAccountTile")->isVisible());
        QVERIFY(!item("scenActions")->isVisible());
        QVERIFY(!item("headerSettingsButton")->isVisible());
        QVERIFY(!item("headerAccountTile")->isVisible());
    }

    void railHiddenMeansTheHeaderCarriesSettingsAndTheAccountMenu()
    {
        m_controller->settings()->setSpacesRailVisible(false);
        QTRY_VERIFY(item("scenActions")->isVisible());
        QVERIFY(!item("railSettingsButton")->isVisible());
        auto *cog = item("headerSettingsButton");
        auto *tile = item("headerAccountTile");
        QVERIFY(cog && tile);
        QVERIFY(cog->isVisible());
        QVERIFY(tile->isVisible());
        QVERIFY(cog->width() > 0 && tile->width() > 0);

        QMetaObject::invokeMethod(cog, "clicked");
        QTRY_COMPARE(m_controller->currentScreen(), AppController::SettingsScreen);
        QMetaObject::invokeMethod(cog, "clicked");
        QTRY_COMPARE(m_controller->currentScreen(), AppController::MainScreen);

        auto *popup = tile->findChild<QObject *>(
            QStringLiteral("accountSwitcherPopover"));
        QVERIFY(popup);
        auto *railPopup = item("scenRail")->findChild<QObject *>(
            QStringLiteral("accountSwitcherPopover"));
        QVERIFY(railPopup && railPopup != popup);
        QVERIFY(!popup->property("opened").toBool());
        QVERIFY(!railPopup->property("opened").toBool());
        auto *win = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(win);
        QTest::mouseClick(win, Qt::LeftButton, Qt::NoModifier,
                          tile->mapToScene(QPointF(tile->width() / 2,
                                                  tile->height() / 2)).toPoint());
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!railPopup->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(popup, "close"));
        QTRY_VERIFY(!popup->property("opened").toBool());
    }

    void theHeaderAccountTileIsReachableFromTheKeyboard()
    {
        m_controller->settings()->setSpacesRailVisible(false);
        QTRY_VERIFY(item("scenActions")->isVisible());
        auto *tile = item("headerAccountTile");
        QVERIFY(tile);
        QVERIFY2(tile->property("activeFocusOnTab").toBool(),
                 "the header account tile is not a Tab stop");
        auto *win = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(win);
        win->requestActivate();
        tile->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(tile->hasActiveFocus());
        auto *popup = tile->findChild<QObject *>(
            QStringLiteral("accountSwitcherPopover"));
        QVERIFY(popup);
        QVERIFY(!popup->property("opened").toBool());
        QTest::keyClick(win, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(popup, "close"));
        QTRY_VERIFY(!popup->property("opened").toBool());
    }

    void theRoomListHeaderHostsIt()
    {
        QFile f(QStringLiteral(QML_DIR "/RoomsPanel.qml"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(f.readAll())
                    .contains(QStringLiteral("RailHiddenActions {")));
    }

    void onlyTheLayoutHostAnswersALinkAccountChoice()
    {
        QFile panel(QStringLiteral(QML_DIR "/RoomsPanel.qml"));
        QVERIFY(panel.open(QIODevice::ReadOnly));
        const QString panelSource = QString::fromUtf8(panel.readAll());
        QVERIFY(panelSource.contains(
            QStringLiteral("chooserHost: !root.compact")));
        QVERIFY(panelSource.contains(
            QStringLiteral("chooserHost: root.compact")));

        QSettings config;
        config.setValue(QStringLiteral("labs/concurrentAccounts"), false);
        config.sync();
        AppController app(AppController::MockBackend, false,
                          labstest::inMemoryKeyring());
        labstest::saveAccountsAndSignInAlice(app);
        app.settings()->setSpacesRailVisible(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QQmlComponent component(&engine);
        component.setData(QByteArray(kTwoHostScene),
                          QUrl(QStringLiteral("railhidden-two-hosts.qml")));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *win = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(win);
        QVERIFY(QTest::qWaitForWindowExposed(win));

        auto *header = root->findChild<QQuickItem *>(
            QStringLiteral("linkHostHeader"));
        auto *compact = root->findChild<QQuickItem *>(
            QStringLiteral("linkHostCompact"));
        QVERIFY(header && compact);
        compact->setProperty("chooserHost", false);

        const QString link = QStringLiteral(
            "https://matrix.to/#/!general:mock.local/$ev?via=mock.local");
        QSignalSpy links(&app, &AppController::matrixLinkRequested);
        app.queueExternalMatrixLink(link);
        QCOMPARE(app.takeExternalMatrixLink(), QString());
        QVERIFY(app.property("matrixLinkAccountChoicePending").toBool());

        const auto openCount = [&root] {
            int n = 0;
            const auto all = root->findChildren<QObject *>();
            for (QObject *each : all) {
                if (each->objectName() == QStringLiteral("accountSwitcherPopover")
                        && each->property("opened").toBool())
                    ++n;
            }
            return n;
        };
        QTRY_COMPARE(openCount(), 1);
        QCOMPARE(links.count(), 0);

        QObject *chooser = nullptr;
        for (QObject *each : root->findChildren<QObject *>()) {
            if (each->objectName() == QStringLiteral("accountSwitcherPopover")
                    && each->property("opened").toBool())
                chooser = each;
        }
        QVERIFY(chooser);
        QObject *duplicate = nullptr;
        for (QObject *each : root->findChildren<QObject *>()) {
            if (each->objectName() == QStringLiteral("accountSwitcherPopover")
                    && each != chooser)
                duplicate = each;
        }
        QVERIFY(duplicate);

        // A close from the layout host that is not visible must not cancel
        // the choice the shown host is asking for.
        QVERIFY(QMetaObject::invokeMethod(duplicate, "open"));
        QTRY_VERIFY(duplicate->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(duplicate, "close"));
        QTRY_VERIFY(!duplicate->property("opened").toBool());
        QVERIFY(app.property("matrixLinkAccountChoicePending").toBool());
        QCOMPARE(links.count(), 0);

        QMetaObject::invokeMethod(chooser, "refreshLabsRows");
        QObject *card = nullptr;
        QTRY_VERIFY((card = cardInPopup(chooser, root.get(),
                                        labstest::kBob)) != nullptr);
        QVERIFY(QMetaObject::invokeMethod(card, "activated"));
        QTRY_COMPARE_WITH_TIMEOUT(links.count(), 1, 20000);
        QCOMPARE(links.first().at(0).toString(), link);
        QCOMPARE(app.auth()->currentUserId(), labstest::kBob);
        QVERIFY(!app.property("matrixLinkAccountChoicePending").toBool());
    }
};

QTEST_MAIN(RailHiddenActionsTest)
#include "RailHiddenActionsTest.moc"
