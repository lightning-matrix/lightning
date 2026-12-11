#include "app/RoomKnowledgeController.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {
const QString kRoom = QStringLiteral("!room:example.org");
const QString kOtherRoom = QStringLiteral("!other:example.org");
const QString kSource = QStringLiteral("$source:example.org");
constexpr qint64 kDecided = 1'700'000'000'000;

class KnowledgeFakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    QStringList sentRooms;
    QStringList sentBodies;
    QHash<QString, QList<TimelineEvent>> timelines;
    bool loggedIn = true;

    void sendTextMessage(const QString &roomId, const QString &body) override
    {
        sentRooms.append(roomId);
        sentBodies.append(body);
    }
    bool isLoggedIn() const override { return loggedIn; }
    QString currentUserId() const override
    { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void login(const QString &, const QString &, const QString &) override {}
    void logout() override {}
    bool restoreSession() override { return false; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    { return timelines.value(roomId); }
    RoomInfo roomInfo(const QString &roomId) const override
    { RoomInfo r; r.id = roomId; r.name = QStringLiteral("Room"); return r; }
    QString displayNameFor(const QString &, const QString &) const override
    { return QStringLiteral("Bob"); }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};

TimelineEvent sourceEvent(bool redacted, bool edited)
{
    TimelineEvent e;
    e.eventId = kSource;
    e.roomId = kRoom;
    e.sender = QStringLiteral("@bob:example.org");
    e.body = QStringLiteral("We choose PostgreSQL.");
    e.timestamp = QDateTime::fromMSecsSinceEpoch(kDecided);
    e.redacted = redacted;
    e.edited = edited;
    return e;
}
}

class RoomKnowledgeControllerTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dir;

    QString path() const
    {
        return m_dir.filePath(QStringLiteral("room-knowledge.json"));
    }

private Q_SLOTS:
    void init()
    {
        QVERIFY(m_dir.isValid());
        QFile::remove(path());
    }

    void aDecisionKeepsProvenanceOwnerDateAndHistory()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        QSignalSpy failed(&c, &RoomKnowledgeController::actionFailed);
        const QString id = c.captureDecision(kRoom, kSource,
                                             QStringLiteral("Use PostgreSQL"),
                                             QStringLiteral("Alice"), kDecided);
        QVERIFY(!id.isEmpty());
        QCOMPARE(failed.count(), 0);
        QVERIFY(client.sentBodies.isEmpty());

        const QVariantMap decision = c.decision(id);
        QCOMPARE(decision.value(QStringLiteral("roomId")).toString(), kRoom);
        QCOMPARE(decision.value(QStringLiteral("sourceEventId")).toString(),
                 kSource);
        QCOMPARE(decision.value(QStringLiteral("owner")).toString(),
                 QStringLiteral("Alice"));
        QCOMPARE(decision.value(QStringLiteral("decidedDate")).toString(),
                 QStringLiteral("2023-11-14"));
        QVERIFY(decision.value(QStringLiteral("sourceUrl")).toString()
                    .startsWith(QStringLiteral("https://matrix.to/#/")));
        QVERIFY(decision.value(QStringLiteral("sourceUrl")).toString()
                    .contains(QStringLiteral("!room:example.org")));
        QVERIFY(decision.value(QStringLiteral("sourceUrl")).toString()
                    .contains(QStringLiteral("?via=example.org")));
        QVERIFY(!decision.value(QStringLiteral("published")).toBool());
        QCOMPARE(decision.value(QStringLiteral("revisionCount")).toInt(), 1);

        QVERIFY(c.reviseDecision(id, QStringLiteral("Use PostgreSQL 16"),
                                 QStringLiteral("Alice"), kDecided + 1000,
                                 kSource));
        QCOMPARE(c.decision(id).value(QStringLiteral("revisionCount")).toInt(),
                 2);
        const QVariantList history = c.decisionRevisions(id);
        QCOMPARE(history.size(), 2);
        QCOMPARE(history.at(0).toMap().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Use PostgreSQL"));
        QCOMPARE(history.at(1).toMap().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Use PostgreSQL 16"));
        QVERIFY(!c.reviseDecision(id, QStringLiteral("Use PostgreSQL 16"),
                                  QStringLiteral("Alice"), kDecided + 1000,
                                  kSource));
        QCOMPARE(c.decision(id).value(QStringLiteral("revisionCount")).toInt(),
                 2);
        QVERIFY(client.sentBodies.isEmpty());
    }

    void aPrivateDecisionIsPublishedOnlyOnAnExplicitAction()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        const QString id = c.captureDecision(kRoom, kSource,
                                             QStringLiteral("Use PostgreSQL"),
                                             QStringLiteral("Alice"), kDecided);
        QVERIFY(!id.isEmpty());
        const QString message = c.decisionMessageText(id);
        QVERIFY(message.contains(QStringLiteral("Decision: Use PostgreSQL")));
        QVERIFY(message.contains(QStringLiteral("Owner: Alice")));
        QVERIFY(message.contains(QStringLiteral("Date: 2023-11-14")));
        QVERIFY(message.contains(QStringLiteral("Source: https://matrix.to/#/")));
        QVERIFY(client.sentBodies.isEmpty());

        QVERIFY(c.publishDecision(id));
        QCOMPARE(client.sentRooms, QStringList{ kRoom });
        QCOMPARE(client.sentBodies.size(), 1);
        QCOMPARE(client.sentBodies.first(), message);
        QVERIFY(c.decision(id).value(QStringLiteral("published")).toBool());
        QVERIFY(!c.publishDecision(id));
        QCOMPARE(client.sentBodies.size(), 1);
    }

    void aDecisionNeedsAVerifiableSourceAndOwner()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        QSignalSpy failed(&c, &RoomKnowledgeController::actionFailed);
        QVERIFY(c.captureDecision(QStringLiteral("room"), kSource,
                                  QStringLiteral("Title"),
                                  QStringLiteral("Alice"), kDecided).isEmpty());
        QVERIFY(c.captureDecision(kRoom, QStringLiteral("event"),
                                  QStringLiteral("Title"),
                                  QStringLiteral("Alice"), kDecided).isEmpty());
        QVERIFY(c.captureDecision(kRoom, kSource, QStringLiteral("Title"),
                                  QStringLiteral("Alice"), 0).isEmpty());
        QVERIFY(c.captureDecision(kRoom, kSource, QString(), QStringLiteral("Alice"),
                                  kDecided).isEmpty());
        QVERIFY(c.captureDecision(kRoom, kSource, QStringLiteral("Title"),
                                  QString(), kDecided).isEmpty());
        QVERIFY(c.captureDecision(kRoom, kSource, QStringLiteral("Title"),
                                  QStringLiteral("Alice"), kDecided,
                                  QStringLiteral("nope")).isEmpty());
        QCOMPARE(failed.count(), 6);
        QVERIFY(c.decisionsFor(kRoom).isEmpty());
    }

    void aDecisionSurvivesReopenAndIsRoomScoped()
    {
        KnowledgeFakeClient client;
        {
            RoomKnowledgeController c;
            c.setClient(&client);
            c.openFor(path());
            QVERIFY(!c.captureDecision(kRoom, kSource,
                                       QStringLiteral("Use PostgreSQL"),
                                       QStringLiteral("Alice"), kDecided)
                         .isEmpty());
        }
        RoomKnowledgeController reopened;
        reopened.setClient(&client);
        reopened.openFor(path());
        QCOMPARE(reopened.decisionsFor(kRoom).size(), 1);
        QVERIFY(reopened.decisionsFor(kOtherRoom).isEmpty());
        const QString id = reopened.decisionsFor(kRoom).constFirst()
                               .toMap().value(QStringLiteral("id")).toString();
        QVERIFY(reopened.removeDecision(id));
        QVERIFY(reopened.decisionsFor(kRoom).isEmpty());

        RoomKnowledgeController again;
        again.setClient(&client);
        again.openFor(path());
        QVERIFY(again.decisionsFor(kRoom).isEmpty());
    }

    void aRedactedSourceIsReportedUnavailable()
    {
        KnowledgeFakeClient client;
        client.timelines.insert(kRoom, { sourceEvent(false, true) });
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        QVariantMap state = c.sourceState(kRoom, kSource);
        QVERIFY(state.value(QStringLiteral("known")).toBool());
        QVERIFY(state.value(QStringLiteral("available")).toBool());
        QVERIFY(state.value(QStringLiteral("edited")).toBool());
        QVERIFY(!state.value(QStringLiteral("redacted")).toBool());

        client.timelines.insert(kRoom, { sourceEvent(true, false) });
        state = c.sourceState(kRoom, kSource);
        QVERIFY(state.value(QStringLiteral("known")).toBool());
        QVERIFY(!state.value(QStringLiteral("available")).toBool());
        QVERIFY(state.value(QStringLiteral("redacted")).toBool());

        state = c.sourceState(kRoom, QStringLiteral("$missing:example.org"));
        QVERIFY(!state.value(QStringLiteral("known")).toBool());
    }

    void aPageKeepsEntryProvenanceAndRevisionHistory()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        const QString pageId = c.createPage(kRoom,
                                            QStringLiteral("Getting started"));
        QVERIFY(!pageId.isEmpty());
        QVERIFY(c.addPageEntry(pageId, kSource,
                               QStringLiteral("See the setup thread")));
        QVariantMap page = c.page(pageId);
        QCOMPARE(page.value(QStringLiteral("visibility")).toString(),
                 QStringLiteral("local"));
        QCOMPARE(page.value(QStringLiteral("revisionCount")).toInt(), 1);
        QVariantList entries = page.value(QStringLiteral("entries")).toList();
        QCOMPARE(entries.size(), 1);
        const QVariantMap entry = entries.first().toMap();
        QVERIFY(entry.value(QStringLiteral("sourceUrl")).toString()
                    .startsWith(QStringLiteral("https://matrix.to/#/")));
        QCOMPARE(entry.value(QStringLiteral("revisionCount")).toInt(), 1);
        const QString entryId = entry.value(QStringLiteral("id")).toString();

        QVERIFY(c.revisePageEntry(pageId, entryId,
                                  QStringLiteral("Start with the setup thread")));
        page = c.page(pageId);
        entries = page.value(QStringLiteral("entries")).toList();
        QCOMPARE(entries.first().toMap()
                     .value(QStringLiteral("revisionCount")).toInt(), 2);
        const QVariantList entryHistory = c.pageEntryRevisions(pageId, entryId);
        QCOMPARE(entryHistory.size(), 2);
        QCOMPARE(entryHistory.at(0).toMap()
                     .value(QStringLiteral("note")).toString(),
                 QStringLiteral("See the setup thread"));
        QCOMPARE(entryHistory.at(1).toMap()
                     .value(QStringLiteral("note")).toString(),
                 QStringLiteral("Start with the setup thread"));

        const QString text = c.pageText(pageId);
        QVERIFY(text.contains(QStringLiteral("# Getting started")));
        QVERIFY(text.contains(QStringLiteral("Local only; not published.")));
        QVERIFY(text.contains(QStringLiteral("Start with the setup thread")));
        QVERIFY(text.contains(QStringLiteral("https://matrix.to/#/")));
        QVERIFY(client.sentBodies.isEmpty());

        QVERIFY(c.removePageEntry(pageId, entryId));
        QVERIFY(c.page(pageId).value(QStringLiteral("entries")).toList().isEmpty());
        QVERIFY(c.removePage(pageId));
        QVERIFY(c.page(pageId).isEmpty());
    }

    void aPageDeclaresLocalOrSharedBeforeAnySync()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        const QString pageId = c.createPage(kRoom,
                                            QStringLiteral("Resources"));
        QVERIFY(!pageId.isEmpty());
        QVERIFY(c.setPageVisibility(pageId, QStringLiteral("shared")));
        const QVariantMap page = c.page(pageId);
        QCOMPARE(page.value(QStringLiteral("visibility")).toString(),
                 QStringLiteral("shared"));
        QCOMPARE(page.value(QStringLiteral("revisionCount")).toInt(), 2);
        QVERIFY(!c.setPageVisibility(pageId, QStringLiteral("shared")));
        QVERIFY(c.pageText(pageId)
                    .contains(QStringLiteral(
                        "Declared for sharing; not published.")));
        QVERIFY(client.sentBodies.isEmpty());
    }

    void aPageSurvivesReopenAndIsRoomScoped()
    {
        KnowledgeFakeClient client;
        {
            RoomKnowledgeController c;
            c.setClient(&client);
            c.openFor(path());
            QVERIFY(!c.createPage(kRoom, QStringLiteral("Resources"))
                         .isEmpty());
        }
        RoomKnowledgeController reopened;
        reopened.setClient(&client);
        reopened.openFor(path());
        QCOMPARE(reopened.pagesFor(kRoom).size(), 1);
        QVERIFY(reopened.pagesFor(kOtherRoom).isEmpty());
        const QVariantMap page = reopened.pagesFor(kRoom).constFirst().toMap();
        QCOMPARE(page.value(QStringLiteral("title")).toString(),
                 QStringLiteral("Resources"));
    }

    void theFileHoldsAnnotationsAndIdsNotMessageText()
    {
        KnowledgeFakeClient client;
        RoomKnowledgeController c;
        c.setClient(&client);
        c.openFor(path());
        QVERIFY(!c.captureDecision(kRoom, kSource,
                                   QStringLiteral("Use PostgreSQL"),
                                   QStringLiteral("Alice"), kDecided)
                     .isEmpty());
        QFile file(path());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        const QJsonObject root = QJsonDocument::fromJson(bytes).object();
        QCOMPARE(root.keys(), (QStringList{ QStringLiteral("decisions"),
                                            QStringLiteral("pages"),
                                            QStringLiteral("version") }));
        const QJsonObject decision = root.value(QStringLiteral("decisions"))
                                         .toArray().first().toObject();
        QCOMPARE(decision.value(QStringLiteral("source")).toString(), kSource);
        QVERIFY(!bytes.contains("We choose PostgreSQL."));
    }
};

QTEST_GUILESS_MAIN(RoomKnowledgeControllerTest)
#include "RoomKnowledgeControllerTest.moc"
