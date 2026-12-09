#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "models/AttachmentQueueModel.h"
#include "support/SettledClick.h"

namespace {
QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}
void settle(int ms = 200)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}
}

class AttachmentRenameDialogQmlTest : public QObject
{
    Q_OBJECT
    std::unique_ptr<AppController> app;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> windowObj;
    QQuickWindow *window = nullptr;
    QObject *dialog = nullptr;
    QTemporaryDir dir;

    QQuickItem *content()
    {
        return dialog->property("contentItem").value<QQuickItem *>();
    }
    QVariant eval(const QString &js)
    {
        // The ids live in the dialog component's context, which its
        // contentItem was made in.
        QQmlExpression ex(qmlContext(content()), dialog, js);
        const QVariant v = ex.evaluate();
        if (ex.hasError())
            qWarning("%s", qPrintable(ex.error().toString()));
        return v;
    }
    AttachmentQueueModel *queue() const
    {
        return app->composer()->attachments();
    }
    QString fileNameRole() const
    {
        return queue()->data(queue()->index(0, 0),
                             AttachmentQueueModel::FileNameRole).toString();
    }
    // The dialog's openFor(model, index, currentName), invoked by name so the
    // fixture can be built against any revision of the dialog.
    void openDialog(int row, const QString &currentName)
    {
        QMetaObject::invokeMethod(
            dialog, "openFor", Q_ARG(QVariant, QVariant::fromValue(queue())),
            Q_ARG(QVariant, QVariant(row)),
            Q_ARG(QVariant, QVariant(currentName)));
        settle();
    }
    void setup()
    {
        app = std::make_unique<AppController>(AppController::MockBackend);
        engine = std::make_unique<QQmlEngine>();
        engine->rootContext()->setContextProperty("app", app.get());
        QQmlComponent comp(engine.get());
        comp.setData("import QtQuick\nimport QtQuick.Controls\n"
                     "import MatrixClient\n"
                     "ApplicationWindow { width: 640; height: 480;"
                     " visible: true; property alias dialog: d;"
                     " AttachmentRenameDialog { id: d } }",
                     QUrl());
        windowObj.reset(comp.create());
        QVERIFY2(windowObj, qPrintable(comp.errorString()));
        window = qobject_cast<QQuickWindow *>(windowObj.get());
        dialog = windowObj->property("dialog").value<QObject *>();
        QFile f(dir.filePath(QStringLiteral("IMG_0001.jpg")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray("bytes"));
        f.close();
        app->composer()->setRoomId(QStringLiteral("!rename:mock.local"));
        app->composer()->addAttachment(QUrl::fromLocalFile(f.fileName()));
        QCOMPARE(queue()->rowCount(), 1);
        openDialog(0, QStringLiteral("IMG_0001.jpg"));
    }
    void teardown()
    {
        windowObj.reset();
        engine.reset();
        app.reset();
    }

private Q_SLOTS:
    void theFieldHoldsTheBaseNameAndSavingRenamesTheRow()
    {
        setup();
        QVERIFY2(dialog->property("opened").toBool(), "the dialog never opened");
        QCOMPARE(eval(QStringLiteral("nameField.text")).toString(),
                 QStringLiteral("IMG_0001"));
        QCOMPARE(eval(QStringLiteral("extension")).toString(),
                 QStringLiteral("jpg"));

        QVERIFY(eval(QStringLiteral("nameField.text = 'sunset'; true")).toBool());
        QMetaObject::invokeMethod(dialog, "save");
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QCOMPARE(fileNameRole(), QStringLiteral("sunset.jpg"));
        // The source file keeps its name.
        QVERIFY(QFileInfo::exists(dir.filePath(QStringLiteral("IMG_0001.jpg"))));
        teardown();
    }

    void aRefusalKeepsTheDialogOpenWithTheError()
    {
        setup();
        QVERIFY(eval(QStringLiteral("nameField.text = 'a/b'; true")).toBool());
        QMetaObject::invokeMethod(dialog, "save");
        settle();
        QVERIFY2(dialog->property("opened").toBool(),
                 "a refused rename closed the dialog");
        QVERIFY(eval(QStringLiteral("renameError.visible")).toBool());
        QVERIFY(!eval(QStringLiteral("renameError.text")).toString().isEmpty());
        QCOMPARE(fileNameRole(), QStringLiteral("IMG_0001.jpg"));
        teardown();
    }

    void resetRestoresTheSourceName()
    {
        setup();
        QCOMPARE(eval(QStringLiteral("originalBase")).toString(),
                 QStringLiteral("IMG_0001"));
        // Rename away from the source name first.
        QVERIFY(eval(QStringLiteral("nameField.text = 'sunset'; true")).toBool());
        QMetaObject::invokeMethod(dialog, "save");
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QCOMPARE(fileNameRole(), QStringLiteral("sunset.jpg"));

        openDialog(0, QStringLiteral("sunset.jpg"));
        QQuickItem *reset = findVisual(
            content(), QStringLiteral("attachmentRenameResetButton"));
        QVERIFY(reset);
        QVERIFY(reset->isEnabled());
        testsupport::clickWhenSettled(window, reset);
        settle();
        QCOMPARE(eval(QStringLiteral("nameField.text")).toString(),
                 QStringLiteral("IMG_0001"));
        QMetaObject::invokeMethod(dialog, "save");
        settle();
        QCOMPARE(fileNameRole(), QStringLiteral("IMG_0001.jpg"));
        teardown();
    }

    void enterSavesAndEscapeClosesWithoutRenaming()
    {
        setup();
        auto *field =
            findVisual(content(), QStringLiteral("attachmentRenameField"));
        QVERIFY(field);
        field->forceActiveFocus();
        settle(50);
        QVERIFY(field->hasActiveFocus());
        field->setProperty("text", QStringLiteral("sunset"));
        QTest::keyClick(window, Qt::Key_Return);
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QCOMPARE(fileNameRole(), QStringLiteral("sunset.jpg"));

        openDialog(0, QStringLiteral("sunset.jpg"));
        QTest::keyClick(window, Qt::Key_Escape);
        settle();
        QVERIFY(!dialog->property("opened").toBool());
        QCOMPARE(fileNameRole(), QStringLiteral("sunset.jpg"));
        teardown();
    }
};

QTEST_MAIN(AttachmentRenameDialogQmlTest)
#include "AttachmentRenameDialogQmlTest.moc"
