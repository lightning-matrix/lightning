#include <QtTest/QtTest>

#include <atomic>

#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QTemporaryDir>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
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

void collectVisual(QQuickItem *parent, const QString &name,
                   QList<QQuickItem *> *out)
{
    if (!parent)
        return;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            out->append(child);
        collectVisual(child, name, out);
    }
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

const char *const kHostileDisplayName =
    "<a href=\"https://example.invalid\"><img src=\"https://example.invalid/x\">name</a>";
const char *const kHostileGap = "server-expired <b>gap</b>";
const char *const kHostileRoomName =
    "<b>Beta</b> &amp; <img src=x onerror=alert(1)>";

QVariantMap row(qint64 seq, const QString &body, qint64 mediaOrdinal = -1,
                bool redacted = false, const QString &displayName = QStringLiteral("Ann"))
{
    return {
        { QStringLiteral("event_id"), QStringLiteral("$ev%1").arg(seq) },
        { QStringLiteral("sender"), QStringLiteral("@ann:x") },
        { QStringLiteral("display_name"), displayName },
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
                        {QStringLiteral("message_count"), 7},
                        {QStringLiteral("coverage"), QVariantMap{{QStringLiteral("complete"), true}}}},
            QVariantMap{{QStringLiteral("ordinal"), 1},
                        {QStringLiteral("room_id"), QStringLiteral("!b:x")},
                        {QStringLiteral("name"), QString::fromLatin1(kHostileRoomName)},
                        {QStringLiteral("message_count"), 2},
                        {QStringLiteral("coverage"),
                         QVariantMap{{QStringLiteral("complete"), false},
                                     {QStringLiteral("gap"), QString::fromLatin1(kHostileGap)}}}} ,
        };
    }
    QVariantMap coverage() override { return {}; }
    QVariantList page(qint64 roomOrdinal, qint64 offset, qint64 limit) override
    {
        ++pageCalls;
        const QVariantList all = roomOrdinal == 0
            ? QVariantList{
                  row(0, QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>"),
                      -1, false, QString::fromLatin1(kHostileDisplayName)),
                  row(1, QStringLiteral("see https://example.org/page for details")),
                  row(2, QStringLiteral("picture attached"), 0),
                  row(3, QStringLiteral("vector attached"), 1),
                  row(4, QStringLiteral("broken picture"), 2),
                  row(5, QStringLiteral("gone media"), 9),
                  row(6, QString(), -1, true),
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
        if (ordinal == 0)
            return QByteArray::fromBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==");
        if (ordinal == 1)
            return QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1\" height=\"1\"></svg>");
        if (ordinal == 2)
            return QByteArrayLiteral("\x89PNG\r\n\x1a\n") + QByteArrayLiteral("garbage-garbage-garbage");
        return {};
    }
    bool hasMedia(qint64 ordinal) override
    {
        return ordinal == 0 || ordinal == 1 || ordinal == 2;
    }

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
    QMutex m_openMutex;
    QString m_lastOpenPath;
    std::atomic<int> m_openHookCalls{0};

    QQuickItem *find(const QString &name)
    {
        return findVisual(viewer->contentItem(), name);
    }

    QQuickItem *findAny(const QString &name)
    {
        if (QQuickItem *hit = findVisual(viewer->contentItem(), name))
            return hit;
        return viewer->findChild<QQuickItem *>(name);
    }

    QList<QQuickItem *> findAllVisible(const QString &name)
    {
        QList<QQuickItem *> all;
        collectVisual(viewer->contentItem(), name, &all);
        QList<QQuickItem *> visible;
        for (QQuickItem *item : all) {
            if (item->isVisible())
                visible.append(item);
        }
        return visible;
    }

    QString lastOpenPath()
    {
        QMutexLocker lock(&m_openMutex);
        return m_lastOpenPath;
    }

    void setup()
    {
        app = std::make_unique<AppController>(AppController::MockBackend);
        app->archiveOpen()->setOpenHookForTest(
            [this](const QString &path, const QString &,
                   const std::shared_ptr<std::atomic_bool> &) {
                {
                    QMutexLocker lock(&m_openMutex);
                    m_lastOpenPath = path;
                }
                ++m_openHookCalls;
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
                     " ArchiveViewer { id: v; visible: true; width: 900; height: 1400 } }",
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
        QCOMPARE(backend->mediaCalls, 0);
        QQuickItem *body = find(QStringLiteral("archiveBody"));
        QVERIFY(body);
        QCOMPARE(body->property("text").toString(),
                 QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>"));
        QCOMPARE(body->property("textFormat").toInt(), 0);
        QQuickItem *author = find(QStringLiteral("archiveAuthor"));
        QVERIFY(author);
        QCOMPARE(author->property("text").toString(),
                 QString::fromLatin1(kHostileDisplayName));
        QCOMPARE(author->property("textFormat").toInt(), 0);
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
        QCOMPARE(backend->mediaCalls, 0);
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
        QCOMPARE(app->archiveModel()->rowCount(), 7);

        QQuickItem *linkButton = findVisible(viewer->contentItem(), QStringLiteral("archiveLinkButton"));
        QVERIFY(linkButton);
        const int mediaBefore = backend->mediaCalls;
        testsupport::clickWhenSettled(viewer, linkButton);
        settle();
        QObject *linkConfirm = viewer->findChild<QObject *>(QStringLiteral("archiveLinkConfirm"));
        QVERIFY(linkConfirm);
        QCOMPARE(linkConfirm->property("opened").toBool(), true);
        QCOMPARE(viewer->property("pendingLink").toString(),
                 QStringLiteral("https://example.org/page"));
        QCOMPARE(backend->mediaCalls, mediaBefore);
        QVERIFY(QMetaObject::invokeMethod(linkConfirm, "reject")
                || QMetaObject::invokeMethod(linkConfirm, "close"));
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
        QCOMPARE(text,
                 QStringLiteral("Coverage is partial for this room: ")
                     + QString::fromLatin1(kHostileGap));
        QCOMPARE(banner->property("textFormat").toInt(), 0);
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

    void includedPngShowsOnlyAfterMediaButtonClick()
    {
        setup();
        QCOMPARE(backend->mediaCalls, 0);
        QVERIFY(!findVisible(viewer->contentItem(),
                             QStringLiteral("archiveMediaImage")));
        const QList<QQuickItem *> buttons =
            findAllVisible(QStringLiteral("archiveMediaButton"));
        QVERIFY(buttons.size() >= 3);
        testsupport::clickWhenSettled(viewer, buttons.at(0));
        QTRY_VERIFY(findVisible(viewer->contentItem(),
                                QStringLiteral("archiveMediaImage")));
        QQuickItem *image = findVisible(viewer->contentItem(),
                                        QStringLiteral("archiveMediaImage"));
        QVERIFY(image);
        QVERIFY(image->property("source")
                    .toString()
                    .startsWith(QStringLiteral("data:image/png;base64,")));
        QVERIFY(backend->mediaCalls >= 1);
        QVERIFY(!findVisible(viewer->contentItem(),
                             QStringLiteral("archiveMediaUnsupported")));
        teardown();
    }

    void includedNonImageShowsUnsupportedAndNoImage()
    {
        setup();
        QCOMPARE(backend->mediaCalls, 0);
        const QList<QQuickItem *> buttons =
            findAllVisible(QStringLiteral("archiveMediaButton"));
        QVERIFY(buttons.size() >= 3);
        testsupport::clickWhenSettled(viewer, buttons.at(1));
        QTRY_VERIFY(findVisible(viewer->contentItem(),
                                QStringLiteral("archiveMediaUnsupported")));
        QVERIFY(!findVisible(viewer->contentItem(),
                             QStringLiteral("archiveMediaImage")));
        teardown();
    }

    void corruptIncludedImageShowsUnsupported()
    {
        setup();
        QCOMPARE(backend->mediaCalls, 0);
        const QList<QQuickItem *> buttons =
            findAllVisible(QStringLiteral("archiveMediaButton"));
        QVERIFY(buttons.size() >= 3);
        testsupport::clickWhenSettled(viewer, buttons.at(2));
        QTRY_VERIFY(findVisible(viewer->contentItem(),
                                QStringLiteral("archiveMediaUnsupported")));
        QVERIFY(!findVisible(viewer->contentItem(),
                             QStringLiteral("archiveMediaImage")));
        teardown();
    }

    void roomSelectorChangesRoomAndCoverage()
    {
        setup();
        QQuickItem *selector = find(QStringLiteral("archiveRoomSelector"));
        QVERIFY(selector);
        QCOMPARE(app->archiveModel()->currentRoom(), qint64(0));
        selector->forceActiveFocus();
        settle(50);
        QVERIFY(selector->hasActiveFocus());
        selector->setProperty("currentIndex", 0);
        QTest::keyClick(viewer, Qt::Key_Return);
        settle();
        QTest::keyClick(viewer, Qt::Key_Down);
        QTest::keyClick(viewer, Qt::Key_Return);
        QTRY_VERIFY(app->archiveModel()->currentRoom() == 1);
        QCOMPARE(selector->property("currentIndex").toInt(), 1);
        settle();
        QQuickItem *banner = find(QStringLiteral("archiveCoverageBanner"));
        QVERIFY(banner);
        QVERIFY(banner->property("text")
                    .toString()
                    .contains(QStringLiteral("partial")));
        QQuickItem *selectorContent =
            selector->property("contentItem").value<QQuickItem *>();
        QVERIFY(selectorContent);
        QCOMPARE(selectorContent->property("text").toString(),
                 QString::fromLatin1(kHostileRoomName));
        QCOMPARE(selectorContent->property("textFormat").toInt(), 0);
        teardown();
    }

    void openDialogAcceptsTypedPathAndClearsPassphrase()
    {
        setup();
        QObject *dialog =
            viewer->findChild<QObject *>(QStringLiteral("archiveOpenDialog"));
        QVERIFY(dialog);
        QQuickItem *openButton =
            findVisible(viewer->contentItem(),
                        QStringLiteral("archiveOpenButton"));
        QVERIFY(openButton);
        testsupport::clickWhenSettled(viewer, openButton);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QQuickItem *pathField = findAny(QStringLiteral("archivePathField"));
        QQuickItem *passField =
            findAny(QStringLiteral("archivePassphraseField"));
        QQuickItem *confirm =
            findAny(QStringLiteral("archiveOpenConfirmButton"));
        QVERIFY(pathField && passField && confirm);
        pathField->setProperty("text",
                               QStringLiteral("/fixture/typed.age"));
        passField->setProperty("text", QStringLiteral("typed-secret"));
        QVERIFY(confirm->property("enabled").toBool());
        const int callsBefore = m_openHookCalls.load();
        testsupport::clickWhenSettled(viewer, confirm);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(passField->property("text").toString(), QString());
        QTRY_COMPARE(m_openHookCalls.load(), callsBefore + 1);
        QTRY_VERIFY(lastOpenPath() == QStringLiteral("/fixture/typed.age"));
        QTRY_VERIFY(app->archiveOpen()->opened());
        teardown();
    }

    void openDialogRejectsEmptyPathAndToleratesBarePercent()
    {
        setup();
        QObject *dialog =
            viewer->findChild<QObject *>(QStringLiteral("archiveOpenDialog"));
        QVERIFY(dialog);
        QQuickItem *openButton =
            findVisible(viewer->contentItem(),
                        QStringLiteral("archiveOpenButton"));
        QVERIFY(openButton);
        testsupport::clickWhenSettled(viewer, openButton);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QQuickItem *pathField = findAny(QStringLiteral("archivePathField"));
        QQuickItem *passField =
            findAny(QStringLiteral("archivePassphraseField"));
        QQuickItem *confirm =
            findAny(QStringLiteral("archiveOpenConfirmButton"));
        QVERIFY(pathField && passField && confirm);
        QVERIFY(!confirm->property("enabled").toBool());
        const int callsBefore = m_openHookCalls.load();
        testsupport::clickWhenSettled(viewer, confirm);
        settle();
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog, "submit"));
        settle();
        QVERIFY(dialog->property("opened").toBool());
        QCOMPARE(m_openHookCalls.load(), callsBefore);
        pathField->setProperty(
            "text", QStringLiteral("file:///tmp/100%/archive.age"));
        passField->setProperty("text", QStringLiteral("pw123"));
        QVERIFY(confirm->property("enabled").toBool());
        testsupport::clickWhenSettled(viewer, confirm);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(passField->property("text").toString(), QString());
        QTRY_VERIFY(lastOpenPath()
                    == QStringLiteral("/tmp/100%/archive.age"));
        teardown();
    }

    void saveAsButtonOnlyWhenArchiveOpen()
    {
        setup();
        QQuickItem *button = find(QStringLiteral("archiveSaveAsButton"));
        QVERIFY(button);
        QCOMPARE(button->property("visible").toBool(), true);
        QVERIFY(viewer->findChild<QObject *>(
            QStringLiteral("archiveSaveConfirm")));
        QVERIFY(viewer->findChild<QObject *>(
            QStringLiteral("archiveSaveDialog")));
        app->archiveOpen()->closeArchive();
        settle();
        QCOMPARE(button->property("visible").toBool(), false);
        teardown();
    }

    void closeButtonClosesAndReopenWorks()
    {
        setup();
        QVERIFY(app->archiveOpen()->opened());
        QQuickItem *closeButton =
            findVisible(viewer->contentItem(),
                        QStringLiteral("archiveCloseButton"));
        QVERIFY(closeButton);
        testsupport::clickWhenSettled(viewer, closeButton);
        settle();
        QVERIFY(!app->archiveOpen()->opened());
        QCOMPARE(viewer->property("visible").toBool(), false);
        viewer->show();
        viewer->raise();
        settle();
        QCOMPARE(viewer->property("visible").toBool(), true);
        QObject *dialog =
            viewer->findChild<QObject *>(QStringLiteral("archiveOpenDialog"));
        QVERIFY(dialog);
        QQuickItem *openButton =
            findVisible(viewer->contentItem(),
                        QStringLiteral("archiveOpenButton"));
        QVERIFY(openButton);
        testsupport::clickWhenSettled(viewer, openButton);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QQuickItem *pathField = findAny(QStringLiteral("archivePathField"));
        QQuickItem *passField =
            findAny(QStringLiteral("archivePassphraseField"));
        QQuickItem *confirm =
            findAny(QStringLiteral("archiveOpenConfirmButton"));
        QVERIFY(pathField && passField && confirm);
        pathField->setProperty("text",
                               QStringLiteral("/fixture/second.age"));
        passField->setProperty("text", QStringLiteral("second-secret"));
        testsupport::clickWhenSettled(viewer, confirm);
        QTRY_VERIFY(app->archiveOpen()->opened());
        QTRY_VERIFY(lastOpenPath()
                    == QStringLiteral("/fixture/second.age"));
        settle();
        QQuickItem *field = find(QStringLiteral("archiveFindField"));
        QVERIFY(field);
        QTRY_VERIFY(viewer->activeFocusItem() == field
                    || viewer->property("active").toBool());
        teardown();
    }

    void archiveExportRefusesAndSucceeds()
    {
        setup();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto invokeExport = [&](const QUrl &url, bool allow,
                                      QString *error) {
            return QMetaObject::invokeMethod(
                app.get(), "exportArchiveRoomText",
                Q_RETURN_ARG(QString, *error), Q_ARG(QUrl, url),
                Q_ARG(bool, allow));
        };
        const auto readFile = [&](const QString &path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
                return QString();
            return QString::fromUtf8(file.readAll());
        };
        QString error;
        const QString alphaPath = dir.path() + QStringLiteral("/alpha.txt");
        QVERIFY(invokeExport(QUrl::fromLocalFile(alphaPath), false, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFile::exists(alphaPath));
        QVERIFY(invokeExport(QUrl(), true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(invokeExport(QUrl(QStringLiteral("https://example.org/x.txt")),
                             true, &error));
        QVERIFY(!error.isEmpty());

        app->archiveModel()->search(QStringLiteral("hostile"));
        settle();
        QCOMPARE(app->archiveModel()->rowCount(), 1);
        QVERIFY(invokeExport(QUrl::fromLocalFile(alphaPath), true, &error));
        QCOMPARE(error, QString());
        QVERIFY(QFile::exists(alphaPath));
        const QString alphaText = readFile(alphaPath);
        QVERIFY(alphaText.contains(QStringLiteral("Alpha")));
        QVERIFY(alphaText.contains(
            QStringLiteral("<b>hostile</b> &amp; <img src=x onerror=alert(1)>")));
        QVERIFY(alphaText.contains(QStringLiteral("[message deleted]")));
        QVERIFY(alphaText.contains(
            QStringLiteral("reaches the start of the room's history")));
        QCOMPARE(app->archiveModel()->searchQuery(),
                 QStringLiteral("hostile"));
        QCOMPARE(app->archiveModel()->rowCount(), 1);

        app->archiveModel()->selectRoom(1);
        settle();
        const QString betaPath = dir.path() + QStringLiteral("/beta.txt");
        QVERIFY(invokeExport(QUrl::fromLocalFile(betaPath), true, &error));
        QCOMPARE(error, QString());
        const QString betaText = readFile(betaPath);
        QVERIFY(betaText.contains(QString::fromLatin1(kHostileRoomName)));
        QVERIFY(betaText.contains(QStringLiteral("beta one")));
        QVERIFY(!betaText.contains(
            QStringLiteral("reaches the start of the room's history")));

        app->archiveOpen()->closeArchive();
        const QString closedPath = dir.path() + QStringLiteral("/closed.txt");
        QVERIFY(invokeExport(QUrl::fromLocalFile(closedPath), true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFile::exists(closedPath));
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
