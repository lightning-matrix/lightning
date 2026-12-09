#include <QtTest/QtTest>

#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>

#include <memory>

class ReaderModeQmlTest : public QObject
{
    Q_OBJECT

private:
    static QQmlComponent *loadPane(QQmlEngine *engine)
    {
        return new QQmlComponent(
            engine,
            QUrl::fromLocalFile(QStringLiteral(QML_DIR "/ReaderModePane.qml")),
            QQmlComponent::PreferSynchronous);
    }

private Q_SLOTS:
    void keyboardClosesAndScrollsWithoutMovingTheTimeline()
    {
        QQmlEngine engine;
        std::unique_ptr<QQmlComponent> component(loadPane(&engine));
        QVERIFY2(component->errors().isEmpty(),
                 qPrintable(component->errorString()));
        QQuickWindow window;
        window.resize(800, 600);
        std::unique_ptr<QObject> object(component->create());
        QVERIFY2(object, qPrintable(component->errorString()));
        auto *pane = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(pane);
        pane->setParentItem(window.contentItem());
        pane->setWidth(window.width());
        pane->setHeight(window.height());
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));

        QVariantList rows;
        for (int i = 0; i < 40; ++i) {
            rows.append(QVariantMap{
                { QStringLiteral("eventId"),
                  QStringLiteral("$row%1:example.org").arg(i) },
                { QStringLiteral("sender"), QStringLiteral("Alice") },
                { QStringLiteral("timestampMs"), qint64(1'800'000'000'000) },
                { QStringLiteral("body"),
                  QStringLiteral("Line %1. Some longer text to make rows tall "
                                 "enough to scroll.").arg(i) },
                { QStringLiteral("formattedBody"), QString() },
                { QStringLiteral("edited"), false },
                { QStringLiteral("redacted"), false },
                { QStringLiteral("permalink"),
                  QStringLiteral("https://matrix.to/#/!r:example.org/$row%1")
                      .arg(i) },
            });
        }
        pane->setProperty("rows", rows);
        pane->setProperty("visible", true);
        QTRY_COMPARE(pane->property("rows").toList().size(), 40);

        auto *list = pane->findChild<QQuickItem *>(
            QStringLiteral("readerModeList"));
        QVERIFY(list);
        QTRY_VERIFY(list->property("height").toReal() > 0
                    && list->property("contentHeight").toReal()
                           > list->property("height").toReal());
        const qreal before = list->property("contentY").toReal();

        pane->forceActiveFocus();
        QTest::keyClick(&window, Qt::Key_PageDown);
        QTRY_VERIFY(list->property("contentY").toReal() > before);

        QSignalSpy closed(pane, SIGNAL(closed()));
        QTest::keyClick(&window, Qt::Key_Escape);
        QCOMPARE(closed.count(), 1);
    }

    void changingRoomClosesTheReader()
    {
        QQmlEngine engine;
        std::unique_ptr<QQmlComponent> component(loadPane(&engine));
        QVERIFY2(component->errors().isEmpty(),
                 qPrintable(component->errorString()));
        std::unique_ptr<QObject> object(component->create());
        QVERIFY2(object, qPrintable(component->errorString()));
        auto *pane = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(pane);
        pane->setProperty("roomId", QStringLiteral("!a:example.org"));
        pane->setProperty("visible", true);
        QSignalSpy closed(pane, SIGNAL(closed()));
        pane->setProperty("roomId", QStringLiteral("!b:example.org"));
        QCOMPARE(closed.count(), 1);
        pane->setProperty("roomId", QStringLiteral("!c:example.org"));
        QCOMPARE(closed.count(), 2);
    }

    void theReadingWidthAndLineHeightAreAdjustableAndBounded()
    {
        QQmlEngine engine;
        std::unique_ptr<QQmlComponent> component(loadPane(&engine));
        QVERIFY2(component->errors().isEmpty(),
                 qPrintable(component->errorString()));
        std::unique_ptr<QObject> object(component->create());
        QVERIFY2(object, qPrintable(component->errorString()));
        auto *pane = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(pane);

        QMetaObject::invokeMethod(pane, "setReaderWidth",
                                  Q_ARG(QVariant, QVariant(50)));
        QCOMPARE(pane->property("textWidth").toReal(), 320.0);
        QMetaObject::invokeMethod(pane, "setReaderWidth",
                                  Q_ARG(QVariant, QVariant(5000)));
        QCOMPARE(pane->property("textWidth").toReal(), 1200.0);
        QMetaObject::invokeMethod(pane, "setReaderLineHeight",
                                  Q_ARG(QVariant, QVariant(0.1)));
        QCOMPARE(pane->property("lineHeight").toReal(), 1.1);
        QMetaObject::invokeMethod(pane, "setReaderLineHeight",
                                  Q_ARG(QVariant, QVariant(9.0)));
        QCOMPARE(pane->property("lineHeight").toReal(), 2.2);

        auto *widthSlider = pane->findChild<QQuickItem *>(
            QStringLiteral("readerWidthSlider"));
        QVERIFY(widthSlider);
        QAccessibleInterface *widthIface =
            QAccessible::queryAccessibleInterface(widthSlider);
        QVERIFY(widthIface);
        QCOMPARE(widthIface->text(QAccessible::Name),
                 QStringLiteral("Reader text width"));
        auto *lineSlider = pane->findChild<QQuickItem *>(
            QStringLiteral("readerLineHeightSlider"));
        QVERIFY(lineSlider);
        QAccessibleInterface *lineIface =
            QAccessible::queryAccessibleInterface(lineSlider);
        QVERIFY(lineIface);
        QCOMPARE(lineIface->text(QAccessible::Name),
                 QStringLiteral("Reader line height"));
    }

    void noRowsSaysTheConversationIsNotLoaded()
    {
        QQmlEngine engine;
        std::unique_ptr<QQmlComponent> component(loadPane(&engine));
        QVERIFY2(component->errors().isEmpty(),
                 qPrintable(component->errorString()));
        std::unique_ptr<QObject> object(component->create());
        QVERIFY2(object, qPrintable(component->errorString()));
        auto *pane = qobject_cast<QQuickItem *>(object.get());
        QVERIFY(pane);
        QCOMPARE(pane->property("rows").toList().size(), 0);
        bool found = false;
        for (QObject *child : pane->findChildren<QObject *>()) {
            const QString text = child->property("text").toString();
            if (text.contains(QStringLiteral(
                    "There are no loaded messages to read")))
                found = true;
        }
        QVERIFY(found);
    }
};

QTEST_MAIN(ReaderModeQmlTest)
#include "ReaderModeQmlTest.moc"
