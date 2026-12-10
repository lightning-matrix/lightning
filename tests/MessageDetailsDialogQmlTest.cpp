#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>

#include "app/AppController.h"

namespace {
struct Rect {
    QString text;
    QRectF r;
    qreal paintedWidth;
};

void collectText(QQuickItem *item, QList<Rect> &out)
{
    if (!item->isVisible())
        return;
    if (item->property("wrapMode").isValid() && item->property("text").isValid()) {
        const QString text = item->property("text").toString();
        if (!text.isEmpty())
            out.append({ text, QRectF(item->mapToScene(QPointF(0, 0)),
                                      QSizeF(item->width(), item->height())),
                         item->property("paintedWidth").toReal() });
    }
    for (QQuickItem *child : item->childItems())
        collectText(child, out);
}

void settle(int ms = 150)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}
}

class MessageDetailsDialogQmlTest : public QObject
{
    Q_OBJECT

    std::unique_ptr<AppController> app;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> windowObj;
    QQuickWindow *window = nullptr;
    QObject *dialog = nullptr;

    void setup()
    {
        app = std::make_unique<AppController>(AppController::MockBackend);
        engine = std::make_unique<QQmlEngine>();
        engine->rootContext()->setContextProperty("app", app.get());
        QQmlComponent comp(engine.get());
        comp.setData("import QtQuick\nimport QtQuick.Controls\n"
                     "import MatrixClient\n"
                     "ApplicationWindow { width: 420; height: 640;"
                     " visible: true; property alias dialog: d;"
                     " function setTextScale(s) { AppTheme.textScale = s }"
                     " MessageDetailsDialog { id: d } }",
                     QUrl());
        windowObj.reset(comp.create());
        QVERIFY2(windowObj, qPrintable(comp.errorString()));
        window = qobject_cast<QQuickWindow *>(windowObj.get());
        QVERIFY(window);
        dialog = windowObj->property("dialog").value<QObject *>();
        QVERIFY(dialog);
    }

    void open()
    {
        // Sender ID is wider than the 40% label cap at this width, so it must wrap.
        const QVariantList labels{
            QStringLiteral("Sender"),
            QStringLiteral("Sender ID that is far longer than the label column can hold"),
            QStringLiteral("UnbreakableSenderIdentifierLabelThatNeedsWrapping"),
            QStringLiteral("Timestamp"), QStringLiteral("Room ID"),
            QStringLiteral("Event ID"), QStringLiteral("Type"),
            QStringLiteral("Delivery"), QStringLiteral("Encryption"),
            QStringLiteral("Decryption"), QStringLiteral("Edited"),
            QStringLiteral("Redacted"), QStringLiteral("Reply target")
        };
        const QVariantList values{
            QStringLiteral("Alice"),
            QStringLiteral("@alice.with.a.very.long.localpart:matrix.example.org"),
            QStringLiteral("Bob"),
            QStringLiteral("2026-12-04T10:15:30.000Z"),
            QStringLiteral("!roomwithaverylongidentifier0123456789:matrix.example.org"),
            QStringLiteral("$eventwithaverylongidentifier0123456789abcdef"),
            QStringLiteral("m.room.message (text)"),
            QStringLiteral("Delivered"), QStringLiteral("Encrypted"),
            QStringLiteral("Decrypted"), QStringLiteral("No"),
            QStringLiteral("No"), QStringLiteral("$reply:matrix.example.org")
        };
        dialog->setProperty("labels", labels);
        dialog->setProperty("values", values);
        QMetaObject::invokeMethod(dialog, "open");
        settle();
    }

    void assertNoOverlapsAndAllReachable()
    {
        auto *content = dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        QList<Rect> texts;
        collectText(content, texts);
        QCOMPARE(texts.size(), 26);

        for (int i = 0; i < texts.size(); ++i) {
            QVERIFY2(texts[i].paintedWidth <= texts[i].r.width() + 0.5,
                     qPrintable(QStringLiteral("text exceeds its width: %1")
                                    .arg(texts[i].text)));
            for (int j = i + 1; j < texts.size(); ++j) {
                const QRectF overlap = texts[i].r.intersected(texts[j].r);
                QVERIFY2(overlap.width() <= 0.5 || overlap.height() <= 0.5,
                         qPrintable(QStringLiteral("'%1' overlaps '%2'")
                                        .arg(texts[i].text, texts[j].text)));
            }
        }

        // The body scrolls: every row must fit the viewport horizontally and be reachable by scrolling.
        const QRectF viewport(content->mapToScene(QPointF(0, 0)),
                              QSizeF(content->width(), content->height()));
        const qreal scrollY = content->property("contentY").toReal();
        const qreal maxScrollY = content->property("contentHeight").toReal() - content->height();
        for (const Rect &t : texts) {
            QVERIFY2(t.r.left() >= viewport.left() - 0.5 && t.r.right() <= viewport.right() + 0.5,
                     qPrintable(QStringLiteral("text outside the dialog width: %1").arg(t.text)));
            const qreal rowTop = t.r.top() - viewport.top() + scrollY;
            content->setProperty("contentY", qBound(0.0, rowTop, qMax(0.0, maxScrollY)));
            const qreal shownTop = rowTop - content->property("contentY").toReal() + viewport.top();
            QVERIFY2(shownTop >= viewport.top() - 0.5 && shownTop + t.r.height() <= viewport.bottom() + 0.5,
                     qPrintable(QStringLiteral("text cannot be scrolled into the dialog: %1").arg(t.text)));
        }
    }

private Q_SLOTS:
    void labelsAndValuesNeverOverlapAt100Percent()
    {
        setup();
        open();
        QVERIFY2(dialog->property("visible").toBool(), "the dialog never opened");
        assertNoOverlapsAndAllReachable();
    }

    void labelsAndValuesNeverOverlapAt200Percent()
    {
        setup();
        QMetaObject::invokeMethod(windowObj.get(), "setTextScale", Q_ARG(QVariant, 2.0));
        open();
        QVERIFY2(dialog->property("visible").toBool(), "the dialog never opened");
        assertNoOverlapsAndAllReachable();
    }
};

QTEST_MAIN(MessageDetailsDialogQmlTest)
#include "MessageDetailsDialogQmlTest.moc"
