#include <QFile>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

class FakeExporter : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString progressText READ progressText NOTIFY changed)
    Q_PROPERTY(int roomsCompleted READ roomsCompleted NOTIFY changed)
    Q_PROPERTY(int mediaOmitted READ mediaOmitted NOTIFY changed)
    Q_PROPERTY(int mediaFailed READ mediaFailed NOTIFY changed)
    Q_PROPERTY(bool coverageComplete READ coverageComplete NOTIFY changed)

public:
    bool busy() const { return m_busy; }
    QString progressText() const { return QStringLiteral("Reading…"); }
    int roomsCompleted() const { return m_roomsCompleted; }
    int mediaOmitted() const { return m_mediaOmitted; }
    int mediaFailed() const { return m_mediaFailed; }
    bool coverageComplete() const { return m_complete; }

    Q_INVOKABLE void cancel() { ++cancels; }
    Q_INVOKABLE void clearResult() {}

    void setBusy(bool busy)
    {
        m_busy = busy;
        Q_EMIT changed();
    }
    void setSummary(int rooms, int omitted, int failed, bool complete)
    {
        m_roomsCompleted = rooms;
        m_mediaOmitted = omitted;
        m_mediaFailed = failed;
        m_complete = complete;
        Q_EMIT changed();
    }

    int cancels = 0;
Q_SIGNALS:
    void changed();
    void finished(bool ok, const QString &message);

private:
    bool m_busy = false;
    int m_roomsCompleted = 0;
    int m_mediaOmitted = 0;
    int m_mediaFailed = 0;
    bool m_complete = false;
};

class FakeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *archiveExport READ archiveExport CONSTANT)
    Q_PROPERTY(QObject *allRooms READ allRooms CONSTANT)

public:
    explicit FakeApp(FakeExporter *exporter) : m_exporter(exporter) {}
    QObject *archiveExport() const { return m_exporter; }
    QObject *allRooms() const { return nullptr; }
    Q_INVOKABLE QString defaultFileDialogFolder() const { return {}; }
    Q_INVOKABLE QString startArchiveExport(const QUrl &, const QString &passphrase,
                                           bool includeMedia, int mediaBudgetMb,
                                           bool overwriteConsent, bool allRoomsValue,
                                           const QVariantList &, int rangeMode, int)
    {
        starts.append({ passphrase, includeMedia, mediaBudgetMb, overwriteConsent,
                        allRoomsValue, rangeMode });
        return {};
    }

    struct Start {
        QString passphrase;
        bool includeMedia = false;
        int mediaBudgetMb = 0;
        bool overwriteConsent = false;
        bool allRooms = true;
        int rangeMode = 1;
    };
    QList<Start> starts;

private:
    FakeExporter *m_exporter;
};

const char *kDialogWindow = R"(
import QtQuick
import QtQuick.Window
import MatrixClient
Window {
    width: 560
    height: 720
    visible: true
    ArchiveExportDialog { id: archiveDialog }
}
)";

QObject *loadDialog(QQmlApplicationEngine &engine)
{
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadData(QByteArray(kDialogWindow),
                    QUrl(QStringLiteral("file:///archive-dialog-window.qml")));
    if (created.isEmpty())
        created.wait(8000);
    QObject *window = engine.rootObjects().value(0);
    QObject *dialog = window ? window->findChild<QObject *>(
                                     QStringLiteral("archiveExportDialog"))
                               : nullptr;
    if (dialog) {
        QMetaObject::invokeMethod(dialog, "openExport");
        QTest::qWaitFor([dialog] { return dialog->property("visible").toBool(); }, 8000);
    }
    return dialog;
}

}

class ArchiveExportQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void distinctLabelsMediaDefaultOffAndPassphraseGate()
    {
        FakeExporter exporter;
        FakeApp app(&exporter);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QObject *root = loadDialog(engine);
        QVERIFY2(root, "dialog failed to load");

        QObject *intro = root->findChild<QObject *>(QStringLiteral("archiveExportIntro"));
        QVERIFY(intro);
        const QString introText = intro->property("text").toString();
        QVERIFY2(introText.contains(QStringLiteral("recovery bundle")),
                 qPrintable(introText));
        QVERIFY2(introText.contains(QStringLiteral("room keys")), qPrintable(introText));

        QObject *redactionWarning =
            root->findChild<QObject *>(QStringLiteral("archiveExportRedactionWarning"));
        QVERIFY(redactionWarning);
        const QString warningText = redactionWarning->property("text").toString();
        QVERIFY2(warningText.contains(QStringLiteral("cannot reach")), qPrintable(warningText));
        QVERIFY2(warningText.contains(QStringLiteral("already been exported")),
                 qPrintable(warningText));

        QObject *media = root->findChild<QObject *>(QStringLiteral("archiveExportMediaCheck"));
        QVERIFY(media);
        QVERIFY(!media->property("checked").toBool());

        QObject *start = root->findChild<QObject *>(QStringLiteral("archiveExportStartButton"));
        QObject *pass = root->findChild<QObject *>(QStringLiteral("archiveExportPassphraseField"));
        QObject *confirm = root->findChild<QObject *>(QStringLiteral("archiveExportConfirmField"));
        QVERIFY(start && pass && confirm);
        QVERIFY(!start->property("enabled").toBool());

        QVERIFY(root->setProperty("target", QUrl(QStringLiteral("file:///tmp/a.age"))));
        QVERIFY(pass->setProperty("text", QStringLiteral("archive-pass-1")));
        QVERIFY(confirm->setProperty("text", QStringLiteral("different-pass")));
        QObject *problem =
            root->findChild<QObject *>(QStringLiteral("archiveExportPassphraseProblem"));
        QVERIFY(problem);
        QTRY_VERIFY(problem->property("visible").toBool());
        QVERIFY(!start->property("enabled").toBool());

        QVERIFY(confirm->setProperty("text", QStringLiteral("archive-pass-1")));
        QTRY_VERIFY(start->property("enabled").toBool());
    }

    void emptyScopeDisablesStart()
    {
        FakeExporter exporter;
        FakeApp app(&exporter);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QObject *root = loadDialog(engine);
        QVERIFY(root);
        QVERIFY(root->setProperty("target", QUrl(QStringLiteral("file:///tmp/a.age"))));
        QObject *pass = root->findChild<QObject *>(QStringLiteral("archiveExportPassphraseField"));
        QObject *confirm = root->findChild<QObject *>(QStringLiteral("archiveExportConfirmField"));
        QVERIFY(pass && confirm);
        QVERIFY(pass->setProperty("text", QStringLiteral("archive-pass-1")));
        QVERIFY(confirm->setProperty("text", QStringLiteral("archive-pass-1")));

        QVERIFY(root->setProperty("allRooms", false));
        QVERIFY(root->setProperty("selectedRooms", QVariantList()));
        QObject *error =
            root->findChild<QObject *>(QStringLiteral("archiveExportEmptyScopeError"));
        QObject *start = root->findChild<QObject *>(QStringLiteral("archiveExportStartButton"));
        QVERIFY(error && start);
        QTRY_VERIFY(error->property("visible").toBool());
        QVERIFY(!start->property("enabled").toBool());
    }

    void startCallsAppAndWipesPassphraseFields()
    {
        FakeExporter exporter;
        FakeApp app(&exporter);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QObject *root = loadDialog(engine);
        QVERIFY(root);
        QVERIFY(root->setProperty("target", QUrl(QStringLiteral("file:///tmp/a.age"))));
        QObject *pass = root->findChild<QObject *>(QStringLiteral("archiveExportPassphraseField"));
        QObject *confirm = root->findChild<QObject *>(QStringLiteral("archiveExportConfirmField"));
        QVERIFY(pass && confirm);
        QVERIFY(pass->setProperty("text", QStringLiteral("archive-pass-1")));
        QVERIFY(confirm->setProperty("text", QStringLiteral("archive-pass-1")));
        QVERIFY(QMetaObject::invokeMethod(root, "startExport"));
        QCOMPARE(app.starts.size(), 1);
        QCOMPARE(app.starts.first().passphrase, QStringLiteral("archive-pass-1"));
        QVERIFY(!app.starts.first().includeMedia);
        QVERIFY(app.starts.first().allRooms);
        QCOMPARE(pass->property("text").toString(), QString());
        QCOMPARE(confirm->property("text").toString(), QString());
    }

    void busyLocksInputsAndShowsProgress()
    {
        FakeExporter exporter;
        FakeApp app(&exporter);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QObject *root = loadDialog(engine);
        QVERIFY(root);
        exporter.setBusy(true);

        QObject *media = root->findChild<QObject *>(QStringLiteral("archiveExportMediaCheck"));
        QObject *pass = root->findChild<QObject *>(QStringLiteral("archiveExportPassphraseField"));
        QObject *progress = root->findChild<QObject *>(QStringLiteral("archiveExportProgressRow"));
        QVERIFY(media && pass && progress);
        QTRY_VERIFY(!media->property("enabled").toBool());
        QVERIFY(!pass->property("enabled").toBool());
        QTRY_VERIFY(progress->property("visible").toBool());
    }

    void failureAndSuccessSummariesAreShown()
    {
        FakeExporter exporter;
        FakeApp app(&exporter);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        QObject *root = loadDialog(engine);
        QVERIFY(root);
        QObject *failure = root->findChild<QObject *>(QStringLiteral("archiveExportFailure"));
        QObject *success = root->findChild<QObject *>(QStringLiteral("archiveExportSuccess"));
        QVERIFY(failure && success);

        Q_EMIT exporter.finished(false, QStringLiteral("nothing was saved"));
        QTRY_VERIFY(failure->property("visible").toBool());
        QCOMPARE(failure->property("text").toString(),
                 QStringLiteral("nothing was saved"));

        exporter.setSummary(3, 2, 1, false);
        Q_EMIT exporter.finished(true, QStringLiteral("Archive saved: 9 messages"));
        QTRY_VERIFY(success->property("visible").toBool());
        QObject *summary =
            root->findChild<QObject *>(QStringLiteral("archiveExportCoverageSummary"));
        QVERIFY(summary);
        const QString text = summary->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("2 media omitted")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("1 media failed")), qPrintable(text));
    }

    void dialogNeverBindsAVaultCredential()
    {
        QFile dialog(QStringLiteral(SOURCE_DIR "/qml/ArchiveExportDialog.qml"));
        QVERIFY(dialog.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(dialog.readAll());
        QVERIFY2(!source.contains(QStringLiteral("vault"), Qt::CaseInsensitive),
                 "the archive dialog must not reference vault credentials");
        QVERIFY2(!source.contains(QStringLiteral("app.password")),
                 "the archive passphrase must stay local to the dialog");
    }
};

QTEST_MAIN(ArchiveExportQmlTest)
#include "ArchiveExportQmlTest.moc"
