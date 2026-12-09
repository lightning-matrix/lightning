#include "matrix/MockMatrixClient.h"
#include "models/OfflinePackController.h"
#include "storage/AppDataPaths.h"

#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {

constexpr int kTimeoutMs = 3000;
const QString kRoom = QStringLiteral("!r:mock.local");
const QString kOther = QStringLiteral("!other:mock.local");

class PackClient final : public MockMatrixClient
{
public:
    bool supportsLocalSearch() const override { return true; }
    quint64 requestRoomSearchCoverage(const QString &roomId) override
    {
        ++m_next;
        m_coverageOps.insert(roomId, m_next);
        return m_next;
    }
    quint64 deepenSearchIndex(const QString &roomId) override
    {
        deepened.append(roomId);
        ++m_next;
        return m_next;
    }
    void cancelRoomSearchIndex(quint64) override {}
    void forgetIndexedRoom(const QString &roomId) override
    {
        forgotten.append(roomId);
    }

    void emitCoverage(const QString &roomId, const QVariantMap &coverage)
    {
        Q_EMIT roomSearchCoverageReceived(m_coverageOps.value(roomId), roomId,
                                          coverage);
    }
    void emitDeepened(const QString &roomId, bool ok)
    {
        Q_EMIT searchIndexDeepened(0, ok, roomId, 1, true, 10, 10,
                                   ok ? QString() : QStringLiteral("network"));
    }

    QStringList deepened;
    QStringList forgotten;

private:
    quint64 m_next = 500;
    QHash<QString, quint64> m_coverageOps;
};

bool login(MockMatrixClient &client)
{
    QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
    client.login(QStringLiteral("https://mock.local"),
                 QStringLiteral("alice"), QStringLiteral("x"));
    return spy.wait(kTimeoutMs);
}

QString packFile()
{
    const QString root =
        matrix::app_data::accountRoot(QStringLiteral("@alice:mock.local"));
    return root.isEmpty() ? QString()
                          : root + QStringLiteral("/offline-packs.json");
}

QVariantMap packRow(const QVariantList &rows, const QString &roomId)
{
    for (const QVariant &value : rows) {
        if (value.toMap().value(QStringLiteral("roomId")).toString() == roomId)
            return value.toMap();
    }
    return {};
}
}

class OfflinePackControllerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_dataHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("offline-pack-controller-test"));
    }

    void init()
    {
        const QString path = packFile();
        if (!path.isEmpty())
            QFile::remove(path);
    }

    void aPackKeepsItsCoverageAndSurvivesARestart()
    {
        PackClient client;
        QVERIFY(login(client));
        OfflinePackController controller;
        controller.setClient(&client);
        QVERIFY(controller.available());
        QVERIFY(controller.packs().isEmpty());

        controller.addPack(kRoom, QStringLiteral("The Lounge"));
        QCOMPARE(controller.packs().size(), 1);
        QCOMPARE(client.deepened, QStringList{ kRoom });
        QVERIFY(controller.isPacked(kRoom));

        const QString path = packFile();
        QVERIFY2(!path.isEmpty(), "the account root is unavailable");
        QVERIFY(QFile::exists(path));
        const QFileDevice::Permissions mode =
            QFileInfo(path).permissions();
        QVERIFY2(!mode.testFlag(QFileDevice::ReadGroup)
                     && !mode.testFlag(QFileDevice::ReadOther),
                 "the pack list is not private to the user");

        client.emitCoverage(kRoom, QVariantMap{
            { QStringLiteral("state"), QStringLiteral("covered") },
            { QStringLiteral("messages"), 12 },
            { QStringLiteral("undecryptable"), 1 },
            { QStringLiteral("reached_start"), true },
            { QStringLiteral("oldest_ms"), qint64(111) },
        });
        QVariantMap row = packRow(controller.packs(), kRoom);
        QCOMPARE(row.value(QStringLiteral("state")).toString(),
                 QStringLiteral("covered"));
        QCOMPARE(row.value(QStringLiteral("messages")).toInt(), 12);
        QCOMPARE(row.value(QStringLiteral("undecryptable")).toInt(), 1);
        QCOMPARE(row.value(QStringLiteral("reachedStart")).toBool(), true);

        OfflinePackController restarted;
        restarted.setClient(&client);
        QCOMPARE(restarted.packs().size(), 1);
        row = packRow(restarted.packs(), kRoom);
        QCOMPARE(row.value(QStringLiteral("roomName")).toString(),
                 QStringLiteral("The Lounge"));
    }

    void removingAPackKeepsTheRoomsSearchIndex()
    {
        PackClient client;
        QVERIFY(login(client));
        OfflinePackController controller;
        controller.setClient(&client);
        controller.addPack(kRoom, QStringLiteral("One"));
        controller.addPack(kOther, QStringLiteral("Two"));
        QCOMPARE(controller.packs().size(), 2);

        controller.removePack(kRoom);
        QVERIFY2(client.forgotten.isEmpty(),
                 "removing a pack forgot the room's search index");
        QCOMPARE(controller.packs().size(), 1);
        QVERIFY(!controller.isPacked(kRoom));
        QVERIFY(controller.isPacked(kOther));
        const QString path = packFile();
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonArray kept = QJsonDocument::fromJson(file.readAll())
            .object().value(QStringLiteral("packs")).toArray();
        QCOMPARE(kept.size(), 1);
        QCOMPARE(kept.at(0).toObject().value(QStringLiteral("roomId"))
                     .toString(),
                 kOther);

        controller.removePack(kOther);
        QVERIFY(client.forgotten.isEmpty());
        QVERIFY(controller.packs().isEmpty());
        QVERIFY2(!QFile::exists(path),
                 "an empty pack list was left behind");

        OfflinePackController reloaded;
        reloaded.setClient(&client);
        QVERIFY(reloaded.packs().isEmpty());
    }

    void aFailedScanIsReportedAndThePackStays()
    {
        PackClient client;
        QVERIFY(login(client));
        OfflinePackController controller;
        controller.setClient(&client);
        controller.addPack(kRoom, QString());

        client.emitDeepened(kRoom, false);
        const QVariantMap row = packRow(controller.packs(), kRoom);
        QCOMPARE(row.value(QStringLiteral("failure")).toString(),
                 QStringLiteral("network"));
        QVERIFY(!row.value(QStringLiteral("scanning")).toBool());
        QVERIFY(controller.isPacked(kRoom));
    }

    void addingTheSameRoomTwiceScansItOnce()
    {
        PackClient client;
        QVERIFY(login(client));
        OfflinePackController controller;
        controller.setClient(&client);
        controller.addPack(kRoom, QStringLiteral("One"));
        controller.addPack(kRoom, QStringLiteral("Renamed"));
        QCOMPARE(controller.packs().size(), 1);
        QCOMPARE(client.deepened.size(), 1);
        QCOMPARE(packRow(controller.packs(), kRoom)
                     .value(QStringLiteral("roomName")).toString(),
                 QStringLiteral("Renamed"));
    }
};

QTEST_GUILESS_MAIN(OfflinePackControllerTest)
#include "OfflinePackControllerTest.moc"
