#include "app/MeetingNotesController.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>

#include <algorithm>

namespace {
const QString kRoom = QStringLiteral("!room:example.org");
const QString kOther = QStringLiteral("!other:example.org");

QJsonObject readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
}

class MeetingNotesControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void itemsPersistWithTextAuthorAndTime()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("acct/meeting-notes.json"));
        MeetingNotesController c;
        c.setAuthorSource([] { return QStringLiteral("Alice"); });
        c.setClock([] { return qint64(1000); });
        c.openFor(path);
        const QString agendaId = c.add(kRoom, QStringLiteral("agenda"),
                                       QStringLiteral("Decide the launch date"));
        const QString followId = c.add(kRoom, QStringLiteral("followup"),
                                       QStringLiteral("Send the summary"));
        QVERIFY(!agendaId.isEmpty());
        QVERIFY(!followId.isEmpty());
        QCOMPARE(c.entries().size(), 2);
        QCOMPARE(c.entries().at(0).author, QStringLiteral("Alice"));
        QCOMPARE(c.entries().at(0).atMs, qint64(1000));

        MeetingNotesController again;
        again.openFor(path);
        QCOMPARE(again.entries().size(), 2);
        QCOMPARE(again.entries().at(0).kind, QStringLiteral("agenda"));
        QCOMPARE(again.entries().at(0).text,
                 QStringLiteral("Decide the launch date"));
        QCOMPARE(again.entries().at(0).author, QStringLiteral("Alice"));
        QCOMPARE(again.entries().at(1).kind, QStringLiteral("followup"));
        QCOMPARE(again.entries().at(1).done, false);
        // A loaded id never collides with a fresh one.
        QVERIFY(again.add(kRoom, QStringLiteral("agenda"),
                          QStringLiteral("third")) != agendaId);
        QCOMPARE(again.entries().size(), 3);
    }

    void itemsAreScopedToTheCurrentRoom()
    {
        QTemporaryDir dir;
        MeetingNotesController c;
        c.openFor(dir.filePath(QStringLiteral("meeting-notes.json")));
        c.add(kRoom, QStringLiteral("agenda"), QStringLiteral("one"));
        c.add(kOther, QStringLiteral("agenda"), QStringLiteral("two"));
        c.setCurrentRoomId(kRoom);
        QCOMPARE(c.items().size(), 1);
        QCOMPARE(c.items().at(0).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("one"));
        c.setCurrentRoomId(kOther);
        QCOMPARE(c.items().size(), 1);
        QCOMPARE(c.items().at(0).toMap().value(QStringLiteral("text")).toString(),
                 QStringLiteral("two"));
    }

    void editDoneRemoveAndClearDone()
    {
        QTemporaryDir dir;
        MeetingNotesController c;
        c.openFor(dir.filePath(QStringLiteral("meeting-notes.json")));
        const QString id = c.add(kRoom, QStringLiteral("followup"),
                                 QStringLiteral("Send the summary"));
        QSignalSpy changed(&c, &MeetingNotesController::changed);

        c.setText(kRoom, id, QStringLiteral("Send the summary tomorrow"));
        QCOMPARE(c.entries().constFirst().text,
                 QStringLiteral("Send the summary tomorrow"));
        QCOMPARE(changed.size(), 1);

        c.setDone(kRoom, id, true);
        QCOMPARE(c.entries().constFirst().done, true);
        c.setDone(kRoom, id, true);
        QCOMPARE(changed.size(), 2);

        c.add(kRoom, QStringLiteral("followup"), QStringLiteral("second"));
        c.clearDone(kRoom);
        QCOMPARE(c.entries().size(), 1);
        QCOMPARE(c.entries().constFirst().text, QStringLiteral("second"));
        QCOMPARE(changed.size(), 4);

        c.remove(kRoom, QStringLiteral("nope"));
        QCOMPARE(c.entries().size(), 1);
        c.remove(kRoom, c.entries().constFirst().id);
        QCOMPARE(c.entries().size(), 0);
        QCOMPARE(changed.size(), 5);
        // The last removal deletes the file, like the other stores.
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("meeting-notes.json"))));
    }

    void refuseBadInputAndClosedController()
    {
        QTemporaryDir dir;
        MeetingNotesController closed;
        QCOMPARE(closed.add(kRoom, QStringLiteral("agenda"),
                            QStringLiteral("no file yet")), QString());

        MeetingNotesController c;
        c.openFor(dir.filePath(QStringLiteral("meeting-notes.json")));
        const QString longText(MeetingNotesController::kMaxTextLength + 1,
                               QLatin1Char('x'));
        QCOMPARE(c.add(kRoom, QStringLiteral("agenda"), QStringLiteral("  ")),
                 QString());
        QCOMPARE(c.add(kRoom, QStringLiteral("agenda"), longText), QString());
        QCOMPARE(c.add(kRoom, QStringLiteral("todo"), QStringLiteral("x")),
                 QString());
        QCOMPARE(c.add(kRoom + QStringLiteral("\x1f" "thread"),
                       QStringLiteral("agenda"), QStringLiteral("x")),
                 QString());
        QCOMPARE(c.add(QStringLiteral("room"), QStringLiteral("agenda"),
                       QStringLiteral("x")), QString());
        QVERIFY(!c.add(kRoom, QStringLiteral("agenda"),
                       QStringLiteral("  spaced  ")).isEmpty());
        QVERIFY(!c.add(kRoom, QStringLiteral("agenda"),
                       QStringLiteral("blank")).isEmpty());
        QVERIFY(!c.add(kOther, QStringLiteral("agenda"),
                       QStringLiteral("another room")).isEmpty());
        // Trimmed before the length check, so the boundary is on clean text.
        QCOMPARE(c.entries().size(), 3);
        QCOMPARE(c.entries().constFirst().text, QStringLiteral("spaced"));

        const QString id = c.entries().constFirst().id;
        c.setText(kRoom, QStringLiteral("nope"), QStringLiteral("x"));
        c.setText(kRoom, id, longText);
        QCOMPARE(c.entries().constFirst().text, QStringLiteral("spaced"));
        QCOMPARE(c.entries().size(), 3);

        c.close();
        QCOMPARE(c.add(kRoom, QStringLiteral("agenda"), QStringLiteral("x")),
                 QString());
        QCOMPARE(c.entries().size(), 0);
    }

    void theListIsBounded()
    {
        QTemporaryDir dir;
        MeetingNotesController c;
        c.openFor(dir.filePath(QStringLiteral("meeting-notes.json")));
        for (int i = 0; i < MeetingNotesController::kMaxEntries + 5; ++i)
            c.add(kRoom, QStringLiteral("agenda"),
                  QStringLiteral("note %1").arg(i));
        QCOMPARE(c.entries().size(), MeetingNotesController::kMaxEntries);
    }

    void exportRendersAuthorsAndPlainSections()
    {
        QTemporaryDir dir;
        MeetingNotesController c;
        c.setAuthorSource([] { return QStringLiteral("Alice"); });
        c.setRoomNameSource([](const QString &room) {
            return room == kRoom ? QStringLiteral("Launch room") : QString();
        });
        c.setClock([] { return qint64(1000); });
        c.openFor(dir.filePath(QStringLiteral("meeting-notes.json")));
        c.add(kRoom, QStringLiteral("agenda"), QStringLiteral("Welcome"));
        const QString follow = c.add(kRoom, QStringLiteral("followup"),
                                     QStringLiteral("Send the summary"));
        c.setDone(kRoom, follow, true);
        c.add(kOther, QStringLiteral("agenda"), QStringLiteral("other room"));

        const QString text = c.exportText(kRoom);
        QVERIFY(text.contains(QStringLiteral("Launch room")));
        QVERIFY(!text.contains(QStringLiteral("!room:example.org")));
        QVERIFY(text.contains(QStringLiteral("- Welcome (Alice)")));
        QVERIFY(text.contains(QStringLiteral("[x] Send the summary (Alice)")));
        QVERIFY(!text.contains(QStringLiteral("other room")));
        // An empty section is named, never silently absent.
        const QString otherText = c.exportText(kOther);
        QVERIFY(otherText.contains(QStringLiteral("(none)")));

        const QUrl file = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("export.txt")));
        QSignalSpy finished(&c, &MeetingNotesController::exportFinished);
        c.exportTo(file, kRoom);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.at(0).at(0).toBool(), true);
        QFile exported(dir.filePath(QStringLiteral("export.txt")));
        QVERIFY(exported.open(QIODevice::ReadOnly));
        const QString written = QString::fromUtf8(exported.readAll());
        QCOMPARE(written, text);

        c.exportTo(QUrl(), kRoom);
        QCOMPARE(finished.size(), 2);
        QCOMPARE(finished.at(1).at(0).toBool(), false);
    }
};

QTEST_GUILESS_MAIN(MeetingNotesControllerTest)
#include "MeetingNotesControllerTest.moc"
