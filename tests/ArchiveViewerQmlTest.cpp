#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>

#include "app/AppController.h"
#include "backup/ArchiveModel.h"
#include "backup/ArchiveOpenController.h"
#include "support/SettledClick.h"

namespace {

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}


QQuickItem *findVisible(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name && child->isVisible())
            return child;
        if (QQuickItem *hit = findVisible(child, name))
            return hit;
    }
    return nullptr;
}

bool anyNameContains(QQuickItem *parent, const QString &needle)
{
    if (!parent)
        return false;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName().contains(needle, Qt::CaseInsensitive))
            return true;
        if (anyNameContains(child, needle))
            return true;
    }
    return false;
}

void settle(int ms = 250)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

QVariantMap row(qint64 seq, const QString &body, qint64 mediaOrdinal = -1, bool redacted = false)
{
    return {
        { QStringLiteral("event_id"), QStringLiteral("$ev%1").arg(seq) },
        { QStringLiteral("sender"), QStringLiteral("@ann:x") },
        { QStringLiteral("display_name"), QStringLiteral("Ann") },
        { QStringLiteral("timestamp"), seq },
        { QStringLiteral("body"), body },
        { QStringLiteral("media_ordinal"), mediaOrdinal },
        { QStringLiteral("redacted"), redacted },
        { QStringLiteral("undecryptable"), false },
    };
}

class FakeBackend final : public ArchiveIndexBackend
{
public:
    int pageCalls = 0;
    int searchCalls = 0;
    int mediaCalls = 0;

    QString generation() const override { return QStringLiteral("test-gen"); }
    QVariantList rooms() override
    {
        return {
            QVariantMap{{QStringLiteral("ordinal"), 0},
                        {QStringLiteral("room_id"), QStringLiteral("!a:x")},
                        {QStringLiteral("name"), QStringLiteral("Alpha")},
                        {QStringLiteral("message_count"), 5},
                        {QStringLiteral("coverage"), QVariantMap{{QStringLiteral("complete"), true}}}},
            QVariantMap{{QStringLiteral("ordinal"), 1},
                        {QStringLiteral("room_id"), QStringLiteral("!b:x")},
                        {QStringLiteral("name"), QStringLiteral("Beta")},
                        {QStringLiteral("message_count"), 2},
                        {QStringLiteral("coverage"),
                         QVariantMap{{QStringLiteral("complete"), false},
                                     {QStringLiteral("gap"), QStringLiteral("server-expired")}}}} ,
        };
    }
    QVariantMap coverage() override { return {}; }
    QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit) override
    {
        ++pageCalls;
        const QVariantList all = roomOrdinal == 0
            ? QVariantList{
                  row(0, QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>")),
                  row(1, QStringLiteral("see https://example.org/page for details")),
                  row(2, QStringLiteral("picture attached"), 0),
                  row(3, QStringLiteral("gone media"), 9),
                  row(4, QString(), -1, true),
              }
            : QVariantList{
                  row(10, QStringLiteral("beta one"), 9),
                  row(11, QStringLiteral("beta two")),
              };
        return all.mid(static_cast<int>(offset), static_cast<int>(limit));
    }
    QVariantList search(const QString &query, qint64 offset, qint64 limit) override
    {
        ++searchCalls;
        QVariantList hits;
        for (const QVariant &value : pageRoomsForSearch()) {
            if (value.toMap().value(QStringLiteral("body")).toString().contains(query, Qt::CaseInsensitive))
                hits.append(value);
        }
        return hits.mid(static_cast<int>(offset), static_cast<int>(limit));
    }
    QByteArray media(qint64 ordinal) override
    {
        ++mediaCalls;
        return ordinal == 0 ? QByteArray("\x89PNG\r\n\x1a\nbytes", 14) : QByteArray{};
    }
    bool hasMedia(qint64 ordinal) override { return ordinal == 0; }

private:
    QVariantList pageRoomsForSearch()
    {
        return { row(0, QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>")),
                 row(1, QStringLiteral("see https://example.org/page for details")),
                 row(10, QStringLiteral("beta one"), 9) };
    }
};

} // namespace

class ArchiveViewerQmlTest : public QObject
{
    Q_OBJECT
    std::unique_ptr<AppController> app;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> windowObj;
    QQuickWindow *window = nullptr;
    QQuickWindow *viewer = nullptr;
    FakeBackend *backend = nullptr;

    QVariant eval(const QString &js)
    {
        QQmlExpression ex(qmlContext(viewer->contentItem()), viewer, js);
        const QVariant v = ex.evaluate();
        if (ex.hasError())
            qWarning("%s", qPrintable(ex.error().toString()));
        return v;
    }

    QQuickItem *find(const QString &name)
    {
        return findVisual(viewer->contentItem(), name);
    }

    void setup()
    {
        app = std::make_unique<AppController>(AppController::MockBackend);
        app->archiveOpen()->setOpenHookForTest(
            [](const QString &, const QString &, const std::shared_ptr<std::atomic_bool> &) {
                return true;
            });
        QSignalSpy opened(app->archiveOpen(), &ArchiveOpenController::archiveOpened);
        app->archiveOpen()->openArchive(QStringLiteral("/fixture.age"), QStringLiteral("pw"));
        QVERIFY(opened.wait(10000));

        auto fake = std::make_unique<FakeBackend>();
        backend = fake.get();
        app->archiveModel()->setBackend(std::move(fake));

        engine = std::make_unique<QQmlEngine>();
        engine->rootContext()->setContextProperty("app", app.get());
        QQmlComponent comp(engine.get());
        comp.setData("import QtQuick\nimport QtQuick.Controls\n"
                     "import MatrixClient\n"
                     "ApplicationWindow { width: 900; height: 640; visible: true;"
                     " property alias viewer: v;"
                     " ArchiveViewer { id: v; visible: true } }",
                     QUrl());
        windowObj.reset(comp.create());
        QVERIFY2(windowObj, qPrintable(comp.errorString()));
        window = qobject_cast<QQuickWindow *>(windowObj.get());
        viewer = windowObj->property("viewer").value<QQuickWindow *>();
        QVERIFY(viewer);
        settle();
    }

    void teardown()
    {
        windowObj.reset();
        engine.reset();
        app.reset();
        backend = nullptr;
    }

private Q_SLOTS:
    void hostileBodyIsPlainTextAndNoLiveControlsExist()
    {
        setup();
        QQuickItem *body = find(QStringLiteral("archiveBody"));
        QVERIFY(body);
        QCOMPARE(body->property("text").toString(),
                 QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>"));
        QCOMPARE(body->property("textFormat").toInt(), 0);
        QVERIFY(!anyNameContains(viewer->contentItem(), QStringLiteral("composer")));
        QVERIFY(!anyNameContains(viewer->contentItem(), QStringLiteral("send")));
        QVERIFY(!anyNameContains(viewer->contentItem(), QStringLiteral("react")));
        QQuickItem *banner = find(QStringLiteral("archiveCoverageBanner"));
        QVERIFY(banner);
        QVERIFY(banner->property("text").toString().contains(QStringLiteral("complete")));
        QQuickItem *offline = find(QStringLiteral("archiveOfflineBanner"));
        QVERIFY(offline);
        QCOMPARE(offline->property("visible").toBool(), true);
        teardown();
    }

    void findFiltersAndLinkNeedsConfirmation()
    {
        setup();
        QQuickItem *field = find(QStringLiteral("archiveFindField"));
        QVERIFY(field);
        field->forceActiveFocus();
        settle(50);
        QVERIFY(field->hasActiveFocus());
        for (const auto key : {Qt::Key_H, Qt::Key_O, Qt::Key_S, Qt::Key_T, Qt::Key_I, Qt::Key_L, Qt::Key_E})
            QTest::keyClick(viewer, key);
        settle();
        QCOMPARE(field->property("text").toString(), QStringLiteral("hostile"));
        QCOMPARE(app->archiveModel()->rowCount(), 1);

        QTest::keyClick(viewer, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(viewer, Qt::Key_Backspace);
        settle();
        QCOMPARE(app->archiveModel()->rowCount(), 5);

        QQuickItem *linkButton = findVisible(viewer->contentItem(), QStringLiteral("archiveLinkButton"));
        QVERIFY(linkButton);
        const int mediaBefore = backend->mediaCalls;
        testsupport::clickWhenSettled(viewer, linkButton);
        settle();
        QCOMPARE(eval(QStringLiteral("linkConfirm.opened")).toBool(), true);
        QCOMPARE(eval(QStringLiteral("root.pendingLink")).toString(),
                 QStringLiteral("https://example.org/page"));
        QCOMPARE(backend->mediaCalls, mediaBefore);
        QVERIFY(eval(QStringLiteral("linkConfirm.reject(); true")).toBool());
        settle();
        teardown();
    }

    void partialCoverageMissingMediaAndEmptyStates()
    {
        setup();
        app->archiveModel()->selectRoom(1);
        settle();
        QQuickItem *banner = find(QStringLiteral("archiveCoverageBanner"));
        QVERIFY(banner);
        const QString text = banner->property("text").toString();
        QVERIFY(text.contains(QStringLiteral("partial")));
        QVERIFY(text.contains(QStringLiteral("server-expired")));
        QQuickItem *missing = find(QStringLiteral("archiveMediaMissing"));
        QVERIFY(missing);
        QCOMPARE(missing->property("visible").toBool(), true);

        app->archiveModel()->search(QStringLiteral("nomatchzz"));
        settle();
        QCOMPARE(app->archiveModel()->rowCount(), 0);
        QQuickItem *empty = find(QStringLiteral("archiveEmptyState"));
        QVERIFY(empty);
        QCOMPARE(empty->property("visible").toBool(), true);
        QVERIFY(empty->property("text").toString().contains(QStringLiteral("No archived messages match")));
        teardown();
    }

    void closeDestroysArchiveHandle()
    {
        setup();
        QVERIFY(app->archiveOpen()->opened());
        viewer->close();
        settle();
        QVERIFY(!app->archiveOpen()->opened());
        QVERIFY(app->archiveOpen()->generation().isEmpty());
        teardown();
    }
};

QTEST_MAIN(ArchiveViewerQmlTest)
#include "ArchiveViewerQmlTest.moc"
