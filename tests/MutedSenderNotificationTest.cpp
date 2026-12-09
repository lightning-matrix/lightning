// S11-FU126: muting a sender stops its notifications and only its
// notifications. The QMetaObject::invokeMethod calls keep this file
// compiling before the feature exists, so the red run reports failing
// cases instead of a build error.
#include <QtTest>

#include <QDateTime>
#include <QMetaObject>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QVariantList>
#include <QVariantMap>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "matrix/MatrixClient.h"
#include "matrix/MockMatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "notifications/NotificationManager.h"
#include "storage/AppDataPaths.h"

namespace {

const QString kGeneral = QStringLiteral("!general:mock.local");
const QString kDevs = QStringLiteral("!devs:mock.local");
const QString kCarol = QStringLiteral("@carol:mock.local");
const QString kAlice = QStringLiteral("@alice:mock.local");
const QString kBob2 = QStringLiteral("@bob2:mock.local");

bool invoke(QObject *target, const char *method, const QString &userId,
            const QString &name = QString())
{
    if (name.isEmpty())
        return QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
                                         Q_ARG(QString, userId));
    return QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
                                     Q_ARG(QString, userId),
                                     Q_ARG(QString, name));
}

TimelineEvent incoming(const QString &eventId, const QString &room,
                        const QString &sender)
{
    TimelineEvent event;
    event.eventId = eventId;
    event.roomId = room;
    event.sender = sender;
    event.type = TimelineEvent::TextMessage;
    event.body = QStringLiteral("fixture body");
    event.status = TimelineEvent::Sent;
    event.timestamp = QDateTime::currentDateTimeUtc();
    return event;
}

}

class MutedSenderNotificationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("muted-sender-notification-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void aMutedSenderYieldsNoNotificationAndUnmutingRestoresIt()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        auto *client = controller.findChild<MockMatrixClient *>();
        QVERIFY(client);
        // The mock backend saves no session, and the mute is per saved
        // account, so give the logged-in account its record.
        QVERIFY(controller.settings()->saveSession(
            QStringLiteral("https://mock.local"), kAlice,
            QStringLiteral("MOCKDEV"), QStringLiteral("mock-token-fixture")));
        QCOMPARE(controller.settings()->activeAccountUserId(), kAlice);
        auto *notices = controller.notificationsForTest();
        QVERIFY(notices);
        QSignalSpy delivered(notices, &NotificationManager::messageDelivered);

        Q_EMIT client->liveEventObserved(kGeneral,
                                         incoming(QStringLiteral("$m0"),
                                                  kGeneral, kCarol));
        QTRY_COMPARE_WITH_TIMEOUT(delivered.count(), 1, 10000);

        QVERIFY2(invoke(controller.settings(), "muteSender", kCarol,
                         QStringLiteral("Carol")),
                 "SettingsManager has no muteSender: the per-sender mute "
                 "does not exist");
        Q_EMIT client->liveEventObserved(kDevs,
                                         incoming(QStringLiteral("$m1"),
                                                  kDevs, kCarol));
        QTest::qWait(2000);
        QVERIFY2(delivered.count() == 1,
                 qPrintable(QStringLiteral("a muted sender's message was "
                                           "delivered %1 times")
                                .arg(delivered.count())));

        QVERIFY2(invoke(controller.settings(), "unmuteSender", kCarol),
                 "SettingsManager has no unmuteSender: the mute cannot be "
                 "lifted");
        Q_EMIT client->liveEventObserved(kDevs,
                                         incoming(QStringLiteral("$m2"),
                                                  kDevs, kCarol));
        QTRY_COMPARE_WITH_TIMEOUT(delivered.count(), 2, 10000);
    }

    void mutingIsPerAccountAndPersistsAcrossRestart()
    {
        const QString aliceKey = QStringLiteral("accounts/")
            + matrix::app_data::safeUserSlug(kAlice)
            + QStringLiteral("/notifications/muted-senders");
        const QString bobKey = QStringLiteral("accounts/")
            + matrix::app_data::safeUserSlug(kBob2)
            + QStringLiteral("/notifications/muted-senders");
        {
            SettingsManager settings;
            settings.saveSession(QStringLiteral("https://mock.local"), kAlice,
                                QStringLiteral("ALICEDEV"),
                                QStringLiteral("alice-token-fixture"));
            settings.saveSession(QStringLiteral("https://mock.local"), kBob2,
                                QStringLiteral("BOB2DEV"),
                                QStringLiteral("bob2-token-fixture"));
            settings.setActiveAccountUserId(kAlice);

            QVERIFY2(invoke(&settings, "muteSender", kCarol,
                            QStringLiteral("Carol")),
                     "SettingsManager has no muteSender: the per-sender "
                     "mute does not exist");

            const QVariantList rows =
                settings.property("mutedSenders").toList();
            QCOMPARE(rows.size(), 1);
            QCOMPARE(rows.first().toMap()
                         .value(QStringLiteral("userId")).toString(), kCarol);
            QCOMPARE(rows.first().toMap()
                         .value(QStringLiteral("name")).toString(),
                     QStringLiteral("Carol"));

            {
                QSettings raw;
                QVERIFY(raw.contains(aliceKey));
                QVERIFY(!raw.contains(bobKey));
            }

            settings.setActiveAccountUserId(kBob2);
            QCOMPARE(settings.property("mutedSenders").toList().size(), 0);
            settings.setActiveAccountUserId(kAlice);
            QCOMPARE(settings.property("mutedSenders").toList().size(), 1);

            QVERIFY2(invoke(&settings, "unmuteSender", kCarol),
                     "SettingsManager has no unmuteSender: the mute cannot "
                     "be lifted");
            QCOMPARE(settings.property("mutedSenders").toList().size(), 0);
            {
                QSettings raw;
                QVERIFY2(!raw.contains(aliceKey),
                         "unmuting the last person left the account key "
                         "behind");
            }
        }
        {
            SettingsManager settings;
            settings.setActiveAccountUserId(kAlice);
            QVERIFY(invoke(&settings, "muteSender", kCarol,
                           QStringLiteral("Carol")));
        }
        {
            SettingsManager restarted;
            restarted.setActiveAccountUserId(kAlice);
            const QVariantList again =
                restarted.property("mutedSenders").toList();
            QCOMPARE(again.size(), 1);
            QCOMPARE(again.first().toMap()
                         .value(QStringLiteral("userId")).toString(), kCarol);
        }
    }

    void theMenusAndSettingsPageOfferTheMute()
    {
        const auto read = [](const char *name) {
            QFile file(QStringLiteral(QML_DIR "/") + QLatin1String(name));
            return file.open(QIODevice::ReadOnly)
                ? QString::fromUtf8(file.readAll()) : QString();
        };

        const QString popover = read("MemberProfilePopover.qml");
        QVERIFY2(!popover.isEmpty(), "MemberProfilePopover.qml unreadable");
        QVERIFY2(popover.contains(
                     QStringLiteral("objectName: \"profileMuteButton\"")),
                 "the profile card's overflow has no mute item");
        QVERIFY2(popover.contains(QStringLiteral("app.settings.muteSender(")),
                 "the profile card's mute item does not write the setting");
        QVERIFY2(popover.contains(
                     QStringLiteral("function onMutedSendersChanged()")),
                 "an open profile card does not follow the mute list");

        const QString panel = read("RoomInfoPanel.qml");
        QVERIFY2(!panel.isEmpty(), "RoomInfoPanel.qml unreadable");
        QVERIFY2(panel.contains(
                     QStringLiteral("objectName: \"roomMemberMenuMute\"")),
                 "the member list menu has no mute item");

        const QString screen = read("SettingsScreen.qml");
        QVERIFY2(!screen.isEmpty(), "SettingsScreen.qml unreadable");
        QVERIFY2(screen.count(
                     QStringLiteral("objectName: \"mutedPeopleCard\"")) == 1,
                 "Settings > Notifications has no muted-people card");
        QVERIFY2(screen.contains(
                     QStringLiteral("app.settings.unmuteSender(")),
                 "the muted-people list cannot unmute");
        QVERIFY2(screen.contains(
                     QStringLiteral("app.settings.mutedSenders")),
                 "the muted-people list does not read the setting");
        QVERIFY2(screen.count(
                     QStringLiteral("anchor: \"mutedPeopleCard\"")) == 1,
                 "the muted-people card is not in the settings search index");
        QVERIFY2(screen.count(
                     QStringLiteral("anchors: [\"mutedPeopleCard\"]")) == 1,
                 "the muted-people card is not in the notifications outline");
    }

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
};

QTEST_MAIN(MutedSenderNotificationTest)
#include "MutedSenderNotificationTest.moc"
