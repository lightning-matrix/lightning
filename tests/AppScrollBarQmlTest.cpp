#include <QtTest/QtTest>

#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>

#include <memory>

class AppScrollBarQmlTest : public QObject
{
    Q_OBJECT

    struct Harness
    {
        QQmlEngine engine;
        std::unique_ptr<QObject> root;
        QObject *theme = nullptr;
        QQuickItem *bar = nullptr;
        QQuickItem *thinBar = nullptr;
        QQuickItem *fittingBar = nullptr;
    };

    static std::unique_ptr<Harness> make()
    {
        auto h = std::make_unique<Harness>();
        QQmlComponent component(&h->engine);
        component.setData(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient
Item {
    property Item bar: overflowBar
    property Item thinBar: thinOverflowBar
    property Item fittingBar: fitBar
    width: 400; height: 200
    Flickable {
        width: 200; height: 200
        contentWidth: 200; contentHeight: 2000
        ScrollBar.vertical: AppScrollBar { id: overflowBar }
    }
    Flickable {
        x: 200; width: 100; height: 200
        contentWidth: 100; contentHeight: 2000
        ScrollBar.vertical: AppScrollBar { id: thinOverflowBar; thin: true }
    }
    Flickable {
        x: 300; width: 100; height: 200
        contentWidth: 100; contentHeight: 100
        ScrollBar.vertical: AppScrollBar { id: fitBar }
    }
}
)", QUrl(QStringLiteral("qrc:/inline.qml")));
        if (!component.errors().isEmpty()) {
            qWarning().noquote() << component.errorString();
            return nullptr;
        }
        h->root.reset(component.create());
        if (!h->root)
            return nullptr;
        h->theme = h->engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        h->bar = h->root->property("bar").value<QQuickItem *>();
        h->thinBar = h->root->property("thinBar").value<QQuickItem *>();
        h->fittingBar = h->root->property("fittingBar").value<QQuickItem *>();
        return h;
    }

    static qreal handleOpacity(QQuickItem *bar)
    {
        auto *handle = bar->property("contentItem").value<QQuickItem *>();
        return handle ? handle->opacity() : -1.0;
    }

private Q_SLOTS:
    void idleBarsFadeOutAndStayThinByDefault()
    {
        auto h = make();
        QVERIFY(h && h->theme && h->bar && h->thinBar && h->fittingBar);
        QVERIFY(h->theme->setProperty("reducedMotion", true));

        QVERIFY(h->bar->property("size").toReal() < 1.0);
        QCOMPARE(handleOpacity(h->bar), 0.0);
        QCOMPARE(h->bar->implicitWidth(),
                 h->theme->property("scrollbarWidthThin").toReal());
    }

    void theSettingKeepsAnOverflowingBarVisibleAtFullWidth()
    {
        auto h = make();
        QVERIFY(h && h->theme && h->bar && h->thinBar && h->fittingBar);
        QVERIFY(h->theme->setProperty("reducedMotion", true));
        QVERIFY(h->theme->setProperty("alwaysShowScrollbars", true));

        QTRY_COMPARE(handleOpacity(h->bar), 1.0);
        QCOMPARE(h->bar->implicitWidth(),
                 h->theme->property("scrollbarWidth").toReal());

        QTRY_COMPARE(handleOpacity(h->thinBar), 1.0);
        QCOMPARE(h->thinBar->implicitWidth(),
                 h->theme->property("scrollbarWidthThin").toReal());

        QVERIFY(h->theme->setProperty("alwaysShowScrollbars", false));
        QTRY_COMPARE(handleOpacity(h->bar), 0.0);
        QCOMPARE(h->bar->implicitWidth(),
                 h->theme->property("scrollbarWidthThin").toReal());
    }

    void theSettingShowsNothingWhereTheContentFits()
    {
        auto h = make();
        QVERIFY(h && h->theme && h->bar && h->thinBar && h->fittingBar);
        QVERIFY(h->theme->setProperty("reducedMotion", true));
        QVERIFY(h->theme->setProperty("alwaysShowScrollbars", true));

        QTRY_COMPARE(handleOpacity(h->bar), 1.0);
        QCOMPARE(h->fittingBar->property("size").toReal(), 1.0);
        QCOMPARE(handleOpacity(h->fittingBar), 0.0);
    }
};

QTEST_MAIN(AppScrollBarQmlTest)
#include "AppScrollBarQmlTest.moc"
