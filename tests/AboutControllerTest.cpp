
#include "app/AboutController.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageSearchController.h"

#include <QTranslator>
#include <QClipboard>
#include <QFile>
#include <QGuiApplication>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace {

/// A mock whose media clear answers when the test says so.
class ResetClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 mediaOp = 0;
    quint64 clearStoredMedia() override { return mediaOp = 4242; }
};

/// A mock whose event-cache and media clears both answer when the test says so.
class ManualClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 eventOp = 0;
    quint64 mediaOp = 0;
    quint64 clearStoredMedia() override { return mediaOp = 4242; }
    quint64 clearEventCache() override { return eventOp = 5151; }
    bool reportsCacheCompaction() const override { return true; }
};

void clearBoth(ManualClient &client, AboutController &about)
{
    about.resetLocalCache();
    Q_EMIT client.eventCacheCleared(client.eventOp, true);
    Q_EMIT client.storedMediaCleared(client.mediaOp, true, 3, 10LL << 20,
                                          QStringLiteral("cleaned"));
}

class RefusingClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 clearStoredMedia() override { return 0; }
    quint64 clearEventCache() override { return 0; }
    bool clearSearchIndex() override { return false; }
};

/// Answers user-clients requests only when the test emits the result.
class QuietUserClientsClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 requestUserClients(const QString &userId) override
    {
        asked.append(userId);
        return 777;
    }
    QStringList asked;
};

QString readSource(const QString &relative)
{
    QFile file(QStringLiteral(REPO_ROOT "/") + relative);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(file.readAll());
}

}

class AboutControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void theVersionSummaryNamesVersionCommitPlatformAndPackage()
    {
        AboutController about;
        about.setPackageKind(QStringLiteral("AppImage"));
        const QString summary = about.versionSummary();
        const QStringList lines = summary.split(QLatin1Char('\n'));
        QCOMPARE(lines.size(), 4);
        QVERIFY(lines.at(0).startsWith(QStringLiteral("Lightning ")));
        QVERIFY(lines.at(0).contains(QStringLiteral(APP_VERSION)));
        QVERIFY(lines.at(1).startsWith(QStringLiteral("Commit: ")));
        QVERIFY(lines.at(2).startsWith(QStringLiteral("Platform: ")));
        QCOMPARE(lines.at(3), QStringLiteral("Package: AppImage"));
    }

    void copyVersionPutsTheSummaryOnTheClipboard()
    {
        AboutController about;
        QGuiApplication::clipboard()->setText(QStringLiteral("stale"));
        about.copyVersion();
        QCOMPARE(QGuiApplication::clipboard()->text(), about.versionSummary());
    }

    void reportIssueGoesToTheGitHubIssuesPage()
    {
        AboutController about;
        QCOMPARE(about.reportIssueUrl(),
                 QStringLiteral("https://github.com/lightning-matrix/lightning/issues"));
    }

    void featureTipsFollowTheLanguage()
    {
        class Upper : public QTranslator
        {
            bool isEmpty() const override { return false; }
            QString translate(const char *context, const char *source,
                              const char *, int) const override
            {
                return qstrcmp(context, "AboutController") == 0
                    ? QString::fromUtf8(source).toUpper()
                    : QString();
            }
        } upper;

        AboutController about;
        const auto title = [&about] {
            return about.featureTips().first().toMap()
                .value(QStringLiteral("title")).toString();
        };
        const QString before = title();
        QSignalSpy spy(&about, &AboutController::featureTipsChanged);
        QCoreApplication::installTranslator(&upper);
        Q_EMIT about.versionSummaryChanged();
        const QString after = title();
        QCoreApplication::removeTranslator(&upper);
        QCOMPARE(after, before.toUpper());
        QCOMPARE(spy.count(), 1);
    }

    void featureTipsAreSparseScopedAndResettable()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString store = dir.filePath(QStringLiteral("tips.ini"));
        MockMatrixClient client;

        AboutController about;
        QVERIFY(QMetaObject::invokeMethod(&about, "setFeatureStorePathForTesting",
                                          Q_ARG(QString, store)));
        about.setClient(&client);
        QVERIFY(QMetaObject::invokeMethod(&about, "setFeatureAccountKeyForTesting",
                                          Q_ARG(QString, QStringLiteral("alice"))));
        const QVariantList all = about.property("featureTips").toList();
        QVERIFY(all.size() >= 4);
        QVERIFY(!about.property("dismissedTips").toStringList().contains(
                    QStringLiteral("support")));

        QVariantMap first;
        QVERIFY(QMetaObject::invokeMethod(&about, "tipForTask",
                                          Q_RETURN_ARG(QVariantMap, first),
                                          Q_ARG(QString, QStringLiteral("support"))));
        QCOMPARE(first.value("id").toString(), QStringLiteral("support"));
        QVERIFY(!first.value("title").toString().isEmpty());

        QVariantMap repeated;
        QVERIFY(QMetaObject::invokeMethod(&about, "tipForTask",
                                          Q_RETURN_ARG(QVariantMap, repeated),
                                          Q_ARG(QString, QStringLiteral("support"))));
        QVERIFY(repeated.isEmpty());

        QVERIFY(QMetaObject::invokeMethod(&about, "dismissTip",
                                          Q_ARG(QString, QStringLiteral("support"))));
        QVERIFY(about.property("dismissedTips").toStringList().contains(
                    QStringLiteral("support")));

        AboutController sameAccount;
        QVERIFY(QMetaObject::invokeMethod(&sameAccount, "setFeatureStorePathForTesting",
                                          Q_ARG(QString, store)));
        sameAccount.setClient(&client);
        QVERIFY(QMetaObject::invokeMethod(&sameAccount, "setFeatureAccountKeyForTesting",
                                          Q_ARG(QString, QStringLiteral("alice"))));
        QVariantMap stored;
        QVERIFY(QMetaObject::invokeMethod(&sameAccount, "tipForTask",
                                          Q_RETURN_ARG(QVariantMap, stored),
                                          Q_ARG(QString, QStringLiteral("support"))));
        QVERIFY(stored.isEmpty());
        QVERIFY(sameAccount.property("dismissedTips").toStringList().contains(
                    QStringLiteral("support")));

        AboutController otherAccount;
        QVERIFY(QMetaObject::invokeMethod(&otherAccount, "setFeatureStorePathForTesting",
                                          Q_ARG(QString, store)));
        otherAccount.setClient(&client);
        QVERIFY(QMetaObject::invokeMethod(&otherAccount, "setFeatureAccountKeyForTesting",
                                          Q_ARG(QString, QStringLiteral("bob"))));
        QVariantMap bobTip;
        QVERIFY(QMetaObject::invokeMethod(&otherAccount, "tipForTask",
                                          Q_RETURN_ARG(QVariantMap, bobTip),
                                          Q_ARG(QString, QStringLiteral("support"))));
        QCOMPARE(bobTip.value("id").toString(), QStringLiteral("support"));

        QVERIFY(QMetaObject::invokeMethod(&sameAccount, "resetTips"));
        QVariantMap reset;
        QVERIFY(QMetaObject::invokeMethod(&sameAccount, "tipForTask",
                                          Q_RETURN_ARG(QVariantMap, reset),
                                          Q_ARG(QString, QStringLiteral("support"))));
        QCOMPARE(reset.value("id").toString(), QStringLiteral("support"));
    }

    void theHomeserverCardLoadsAndIgnoresAStaleAnswer()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        QCOMPARE(about.homeserverState(), QStringLiteral("idle"));

        about.refreshHomeserver();
        QCOMPARE(about.homeserverState(), QStringLiteral("loading"));
        QCOMPARE(client.homeserverInfoRequests, 1);

        Q_EMIT client.homeserverInfoReceived(
            1, QVariantMap{{QStringLiteral("ok"), true}});
        QCOMPARE(about.homeserverState(), QStringLiteral("loading"));

        QTRY_COMPARE(about.homeserverState(), QStringLiteral("ready"));
        const QVariantMap hs = about.homeserver();
        QCOMPARE(hs.value(QStringLiteral("address")).toString(),
                 QStringLiteral("https://matrix.mock.local"));
        QCOMPARE(hs.value(QStringLiteral("softwareName")).toString(),
                 QStringLiteral("Synapse"));
        QCOMPARE(hs.value(QStringLiteral("features")).toList().size(), 2);
    }

    void aFailedRefreshKeepsTheOldAnswer()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.setUserClientsRefreshMs(0);
        const QString user = QStringLiteral("@friend:mock.local");
        about.requestUserClients(user);
        QTRY_COMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                     QStringLiteral("ready"));
        about.requestUserClients(user);
        QCOMPARE(client.userClientRequests.size(), 2);
        // Fail whichever op it was, before the mock answers it.
        for (quint64 op = 0; op < 64; ++op)
            Q_EMIT client.userClientsListed(
                op, QVariantMap{{QStringLiteral("ok"), false}});
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("ready"));
        QCOMPARE(about.userClients(user).value(QStringLiteral("devices")).toList().size(), 2);
    }

    void userClientsAreAskedOnceAnsweredAndForgotten()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        const QString user = QStringLiteral("@friend:mock.local");
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("idle"));
        about.requestUserClients(user);
        about.requestUserClients(user);
        QCOMPARE(client.userClientRequests.size(), 1);
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("loading"));
        QTRY_COMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                     QStringLiteral("ready"));
        const QVariantList devices =
            about.userClients(user).value(QStringLiteral("devices")).toList();
        QCOMPARE(devices.size(), 2);
        QCOMPARE(devices.at(0).toMap().value(QStringLiteral("name")).toString(),
                 QStringLiteral("Element Web: Firefox on Linux"));
        const QString stranger = QStringLiteral("@nobody:mock.local");
        about.requestUserClients(stranger);
        QTRY_COMPARE(about.userClients(stranger).value(QStringLiteral("state")).toString(),
                     QStringLiteral("ready"));
        QVERIFY(about.userClients(stranger).value(QStringLiteral("devices")).toList().isEmpty());
        const int rev = about.userClientsRevision();
        about.clearUserClients();
        QVERIFY(about.userClientsRevision() > rev);
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("idle"));
    }

    void anAnsweredUserIsAskedAgainOnlyAfterTheRefreshInterval()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.setUserClientsRefreshMs(80);
        const QString user = QStringLiteral("@friend:mock.local");
        about.requestUserClients(user);
        QTRY_COMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                     QStringLiteral("ready"));
        about.requestUserClients(user);
        QCOMPARE(client.userClientRequests.size(), 1);
        QTest::qWait(120);
        const int rev = about.userClientsRevision();
        about.requestUserClients(user);
        QCOMPARE(client.userClientRequests.size(), 2);
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("ready"));
        QTRY_VERIFY(about.userClientsRevision() > rev);
        QCOMPARE(about.userClients(user).value(QStringLiteral("devices")).toList().size(), 2);
        about.requestUserClients(user);
        QCOMPARE(client.userClientRequests.size(), 2);
    }

    void userClientIdentityFactsAreKeptForTheProfile()
    {
        QuietUserClientsClient client;
        AboutController about;
        about.setClient(&client);
        const QString user = QStringLiteral("@friend:mock.local");
        about.requestUserClients(user);
        QCOMPARE(client.asked.size(), 1);
        QCOMPARE(client.asked.at(0), user);
        QCOMPARE(about.userClients(user).value(QStringLiteral("state")).toString(),
                 QStringLiteral("loading"));

        Q_EMIT client.userClientsListed(
            777, QVariantMap{
                     { QStringLiteral("ok"), true },
                     { QStringLiteral("userId"), user },
                     { QStringLiteral("accountUserId"), QStringLiteral("@me:mock.local") },
                     { QStringLiteral("isOwnUser"), false },
                     { QStringLiteral("identityQuery"), QStringLiteral("ready") },
                     { QStringLiteral("identity"), QVariantMap{
                           { QStringLiteral("known"), true },
                           { QStringLiteral("verified"), true },
                           { QStringLiteral("previouslyVerified"), false },
                           { QStringLiteral("verificationViolation"), false },
                       } },
                     { QStringLiteral("devices"), QVariantList{
                           QVariantMap{
                               { QStringLiteral("deviceId"), QStringLiteral("LOCALONLY") },
                               { QStringLiteral("name"), QStringLiteral("Phone") },
                               { QStringLiteral("verified"), true },
                               { QStringLiteral("locallyTrusted"), true },
                               { QStringLiteral("crossSigned"), false },
                               { QStringLiteral("verifiedWithCrossSigning"), false },
                               { QStringLiteral("isCurrent"), false },
                           },
                           QVariantMap{
                               { QStringLiteral("deviceId"), QStringLiteral("SIGNEDONLY") },
                               { QStringLiteral("name"), QStringLiteral("Laptop") },
                               { QStringLiteral("verified"), false },
                               { QStringLiteral("locallyTrusted"), false },
                               { QStringLiteral("crossSigned"), true },
                               { QStringLiteral("verifiedWithCrossSigning"), false },
                               { QStringLiteral("isCurrent"), false },
                           },
                       } },
                 });

        const QVariantMap row = about.userClients(user);
        QCOMPARE(row.value(QStringLiteral("state")).toString(),
                 QStringLiteral("ready"));
        QCOMPARE(row.value(QStringLiteral("accountUserId")).toString(),
                 QStringLiteral("@me:mock.local"));
        QCOMPARE(row.value(QStringLiteral("isOwnUser")).toBool(), false);
        QVERIFY2(row.contains(QStringLiteral("identity")),
                 "the profile trust section reads this");
        const QVariantMap identity =
            row.value(QStringLiteral("identity")).toMap();
        QCOMPARE(identity.value(QStringLiteral("known")).toBool(), true);
        QCOMPARE(identity.value(QStringLiteral("verified")).toBool(), true);
        QCOMPARE(identity.value(QStringLiteral("verificationViolation")).toBool(),
                 false);

        const QVariantList devices =
            row.value(QStringLiteral("devices")).toList();
        QCOMPARE(devices.size(), 2);
        QHash<QString, QVariantMap> byId;
        for (const QVariant &v : devices)
            byId.insert(v.toMap().value(QStringLiteral("deviceId")).toString(),
                        v.toMap());
        const QVariantMap localOnly = byId.value(QStringLiteral("LOCALONLY"));
        const QVariantMap signedOnly = byId.value(QStringLiteral("SIGNEDONLY"));
        QCOMPARE(localOnly.value(QStringLiteral("verifiedWithCrossSigning")).toBool(),
                 false);
        QCOMPARE(signedOnly.value(QStringLiteral("verifiedWithCrossSigning")).toBool(),
                 false);
        QCOMPARE(localOnly.value(QStringLiteral("locallyTrusted")).toBool(), true);
        QCOMPARE(signedOnly.value(QStringLiteral("locallyTrusted")).toBool(), false);
        QCOMPARE(localOnly.value(QStringLiteral("verified")).toBool(), true);
        QCOMPARE(signedOnly.value(QStringLiteral("verified")).toBool(), false);
        QCOMPARE(localOnly.value(QStringLiteral("crossSigned")).toBool(), false);
        QCOMPARE(signedOnly.value(QStringLiteral("crossSigned")).toBool(), true);
    }

    void aFailedHomeserverAnswerSaysWhy()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.refreshHomeserver();
        // Take the op the mock handed out, after its canned answer fires.
        QTRY_COMPARE(about.homeserverState(), QStringLiteral("ready"));
        about.refreshHomeserver();
        Q_EMIT client.homeserverInfoReceived(
            client.m_aboutOp - 1,
            QVariantMap{{QStringLiteral("ok"), false},
                        {QStringLiteral("category"), QStringLiteral("network")}});
        QCOMPARE(about.homeserverState(), QStringLiteral("failed"));
        QVERIFY(about.homeserver().value(QStringLiteral("error")).toString()
                    .contains(QStringLiteral("could not be reached")));
    }

    void noClientMeansUnsupportedNotLoadingForever()
    {
        AboutController about;
        about.refreshHomeserver();
        QCOMPARE(about.homeserverState(), QStringLiteral("unsupported"));
        about.loadAccountData();
        QCOMPARE(about.accountDataState(), QStringLiteral("unsupported"));
    }

    void resetClearsTheEventCacheAndTheSearchIndex()
    {
        MockMatrixClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QCOMPARE(about.resetState(), QStringLiteral("running"));
        QCOMPARE(client.eventCacheClears, 1);
        QVERIFY(client.indexCleared);
        QTRY_COMPARE(about.resetState(), QStringLiteral("done"));
        QVERIFY(about.resetSummary().contains(QStringLiteral("not touched")));
    }

    void clearingTheEventCacheTellsTheOpenTimelineToReload()
    {
        MockMatrixClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        QSignalSpy cleared(&about, &AboutController::eventCacheWasCleared);

        about.resetLocalCache();
        QTRY_COMPARE(about.resetState(), QStringLiteral("done"));
        QCOMPARE(cleared.count(), 1);
    }

    void aResetThatClearedNothingDoesNotAskForAReload()
    {
        AboutController about;
        QSignalSpy cleared(&about, &AboutController::eventCacheWasCleared);
        about.resetLocalCache();
        QCOMPARE(about.resetState(), QStringLiteral("failed"));
        QCOMPARE(cleared.count(), 0);
    }

    void aWatchdogOnAnotherStepStillReloadsTheTimelines()
    {
        ManualClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        about.setWaitsForTest(50, 60000);
        QSignalSpy cleared(&about, &AboutController::eventCacheWasCleared);

        about.resetLocalCache();
        Q_EMIT client.eventCacheCleared(client.eventOp, true);
        QCOMPARE(cleared.count(), 0);
        QTRY_COMPARE(about.resetState(), QStringLiteral("failed"));
        QCOMPARE(cleared.count(), 1);
    }

    void resetWaitsForTheMediaCacheToo()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QTest::qWait(30);
        QCOMPARE(about.resetState(), QStringLiteral("running"));
        Q_EMIT client.storedMediaCleared(client.mediaOp, true, 3, 1024,
                                          QStringLiteral("cleaned"));
        QCOMPARE(about.resetState(), QStringLiteral("done"));
    }

    void aSlowCompactionNeverMakesASuccessfulClearReadAsUnfinished()
    {
        ManualClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        about.setWaitsForTest(30, 5000);

        clearBoth(client, about);
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        QTest::qWait(150);
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        QVERIFY2(!about.resetSummary().contains(QStringLiteral("did not finish")),
                 qPrintable(about.resetSummary()));
        QVERIFY2(about.resetSummary().contains(
                     QStringLiteral("Still being compacted: event cache, media cache")),
                 qPrintable(about.resetSummary()));

        QSignalSpy changed(&about, &AboutController::resetChanged);
        Q_EMIT client.cacheCompacted(client.eventOp, QStringLiteral("event_cache"),
                                     QStringLiteral("compacted"), 300LL << 20, 12LL << 20);
        Q_EMIT client.cacheCompacted(client.mediaOp, QStringLiteral("media_store"),
                                     QStringLiteral("compacted"), 50LL << 20, 40LL << 20);
        QVERIFY(changed.count() >= 1);
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        const QLocale locale;
        const QString summary = about.resetSummary();
        QVERIFY2(summary.contains(locale.formattedDataSize(360LL << 20)), qPrintable(summary));
        QVERIFY2(summary.contains(locale.formattedDataSize(52LL << 20)), qPrintable(summary));
        QVERIFY(!summary.contains(QStringLiteral("Still being compacted")));
        QVERIFY(!summary.contains(QStringLiteral("Could not be compacted")));
    }

    void onlyAFailedCompactionIsWordedAsAFailure()
    {
        const QLocale locale;
        {
            ManualClient client;
            MessageSearchController search;
            search.setClient(&client);
            AboutController about;
            about.setClient(&client);
            about.setSearch(&search);
            clearBoth(client, about);
            Q_EMIT client.cacheCompacted(client.eventOp, QStringLiteral("event_cache"),
                                         QStringLiteral("compacted"), 300LL << 20, 12LL << 20);
            Q_EMIT client.cacheCompacted(client.mediaOp, QStringLiteral("media_store"),
                                         QStringLiteral("not_applicable"), 0, 0);
            const QString s = about.resetSummary();
            QVERIFY2(!s.contains(QStringLiteral("Could not be compacted")), qPrintable(s));
            QVERIFY2(!s.contains(QStringLiteral("Still being")), qPrintable(s));
            QVERIFY2(s.contains(locale.formattedDataSize(310LL << 20)), qPrintable(s));
            QVERIFY2(s.contains(locale.formattedDataSize(12LL << 20)), qPrintable(s));
        }
        {
            ManualClient client;
            MessageSearchController search;
            search.setClient(&client);
            AboutController about;
            about.setClient(&client);
            about.setSearch(&search);
            clearBoth(client, about);
            Q_EMIT client.cacheCompacted(client.eventOp, QStringLiteral("event_cache"),
                                         QStringLiteral("compacted"), 300LL << 20, 12LL << 20);
            Q_EMIT client.cacheCompacted(client.mediaOp, QStringLiteral("media_store"),
                                         QStringLiteral("timed_out"), 50LL << 20, 0);
            const QString s = about.resetSummary();
            QVERIFY2(s.contains(QStringLiteral("Still being compacted: media cache")),
                     qPrintable(s));
            QVERIFY(!s.contains(QStringLiteral("Could not be compacted")));
            QVERIFY2(s.contains(locale.formattedDataSize(310LL << 20)), qPrintable(s));
            QVERIFY2(s.contains(locale.formattedDataSize(12LL << 20)), qPrintable(s));
            QVERIFY(!s.contains(locale.formattedDataSize(360LL << 20)));
        }
        {
            ManualClient client;
            MessageSearchController search;
            search.setClient(&client);
            AboutController about;
            about.setClient(&client);
            about.setSearch(&search);
            clearBoth(client, about);
            Q_EMIT client.cacheCompacted(client.eventOp, QStringLiteral("event_cache"),
                                         QStringLiteral("unchanged"), 5LL << 20, 5LL << 20);
            Q_EMIT client.cacheCompacted(client.mediaOp, QStringLiteral("media_store"),
                                         QStringLiteral("failed"), 50LL << 20, 50LL << 20);
            const QString s = about.resetSummary();
            QVERIFY2(s.contains(QStringLiteral("Could not be compacted: media cache")),
                     qPrintable(s));
            QVERIFY(!s.contains(QStringLiteral("Could not be compacted: event cache")));
        }
    }

    void aCompactionThatNeverReportsIsWordedAsSilentWhenTheWaitRunsOut()
    {
        ManualClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        about.setWaitsForTest(5000, 40);
        clearBoth(client, about);
        Q_EMIT client.cacheCompacted(client.eventOp, QStringLiteral("event_cache"),
                                     QStringLiteral("compacted"), 300LL << 20, 12LL << 20);
        QVERIFY(about.resetSummary().contains(
            QStringLiteral("Still being compacted: media cache")));
        QTRY_VERIFY_WITH_TIMEOUT(
            about.resetSummary().contains(
                QStringLiteral("Compaction did not report back: media cache")), 3000);
        const QString s = about.resetSummary();
        QVERIFY2(!s.contains(QStringLiteral("Still being compacted")), qPrintable(s));
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        const QLocale locale;
        QVERIFY2(s.contains(locale.formattedDataSize(310LL << 20)), qPrintable(s));
        QVERIFY2(s.contains(locale.formattedDataSize(12LL << 20)), qPrintable(s));
    }

    void aStrayCompactionReportIsIgnored()
    {
        ManualClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        clearBoth(client, about);
        const QString before = about.resetSummary();
        Q_EMIT client.cacheCompacted(client.eventOp + 1, QStringLiteral("event_cache"),
                                     QStringLiteral("compacted"), 300LL << 20, 1LL << 20);
        Q_EMIT client.cacheCompacted(client.mediaOp, QStringLiteral("elsewhere"),
                                     QStringLiteral("compacted"), 300LL << 20, 1LL << 20);
        QCOMPARE(about.resetSummary(), before);
    }

    void theCompactionWaitOutlastsTheRustBudgetAndIsSeparateFromTheResetWait()
    {
        QVERIFY(AboutController::kCompactionWaitMs > 90 * 1000);
        QVERIFY(AboutController::kResetWaitMs < AboutController::kCompactionWaitMs);
        QFile rust(QStringLiteral(REPO_ROOT "/rust/src/aboutinfo.rs"));
        QVERIFY(rust.open(QIODevice::ReadOnly | QIODevice::Text));
        QVERIFY2(QString::fromUtf8(rust.readAll()).contains(QStringLiteral(
                     "COMPACT_BUDGET: Duration = Duration::from_secs(90)")),
                 "the Rust budget changed: re-pin kCompactionWaitMs above it");
    }

    // Nothing measured (the mock, or in-memory caches): no invented figure.
    void aResetWithNothingMeasuredAddsNoDiskSentence()
    {
        MockMatrixClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        about.resetLocalCache();
        QTRY_COMPARE(about.resetState(), QStringLiteral("done"));
        QVERIFY(!about.resetSummary().contains(QStringLiteral("Disk use")));
    }

    void aNoOpMediaClearIsNotReportedAsASuccessfulClear()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QTest::qWait(30);
        Q_EMIT client.storedMediaCleared(client.mediaOp, true, 0, 0,
                                         QStringLiteral("nothing_to_clean"));
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        const QString summary = about.resetSummary();
        QVERIFY2(summary.contains(
                     QStringLiteral("the media cache had nothing to remove")),
                 qPrintable(summary));
        QVERIFY2(!summary.contains(
                     QStringLiteral("Cleared the event cache, the media cache")),
                 qPrintable(summary));
    }

    void anUnverifiedMediaClearIsNotReportedAsCleared()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QTest::qWait(30);
        Q_EMIT client.storedMediaCleared(client.mediaOp, true, 0, 0,
                                         QStringLiteral("clean_unverified"));
        QCOMPARE(about.resetState(), QStringLiteral("done"));
        const QString summary = about.resetSummary();
        QVERIFY2(summary.contains(QStringLiteral("could not be verified")),
                 qPrintable(summary));
        QVERIFY2(!summary.contains(
                     QStringLiteral("Cleared the event cache, the media cache")),
                 qPrintable(summary));
    }

    void aPolicyRestoreFailureIsAnErrorNotASuccess()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QTest::qWait(30);
        Q_EMIT client.storedMediaCleared(client.mediaOp, false, 0, 0,
                                         QStringLiteral("policy_restore_failed"));
        QCOMPARE(about.resetState(), QStringLiteral("failed"));
        const QString summary = about.resetSummary();
        QVERIFY2(summary.contains(QStringLiteral("Could not clear: media cache")),
                 qPrintable(summary));
        QVERIFY2(!summary.contains(QStringLiteral("Kept media removed")),
                 qPrintable(summary));
    }

    void aPartialFailureNamesWhatFailedAndStillSaysKeysAreSafe()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QTest::qWait(30);
        Q_EMIT client.storedMediaCleared(client.mediaOp, false, 0, 0,
                                          QStringLiteral("clean_failed"));
        QCOMPARE(about.resetState(), QStringLiteral("failed"));
        QVERIFY(about.resetSummary().contains(
            QStringLiteral("Could not clear: media cache")));
        const QString summary = about.resetSummary();
        const int cleared = summary.indexOf(QStringLiteral("Cleared: "));
        const int failedAt = summary.indexOf(QStringLiteral("Could not clear"));
        QVERIFY(cleared >= 0 && failedAt > cleared);
        const QString clearedPart = summary.mid(cleared, failedAt - cleared);
        QVERIFY(clearedPart.contains(QStringLiteral("event cache")));
        QVERIFY(clearedPart.contains(QStringLiteral("search index")));
        QVERIFY(!clearedPart.contains(QStringLiteral("media cache")));
        QVERIFY(about.resetSummary().contains(QStringLiteral("not touched")));
    }

    void anAnswerForSomeOtherOperationDoesNotFinishTheReset()
    {
        ResetClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);
        about.resetLocalCache();
        QTest::qWait(30);
        Q_EMIT client.storedMediaCleared(client.mediaOp + 1, true, 0, 0,
                                          QStringLiteral("cleaned"));
        QCOMPARE(about.resetState(), QStringLiteral("running"));
    }

    void aRefusedStepIsAFailureNotASilentSuccess()
    {
        RefusingClient client;
        MessageSearchController search;
        search.setClient(&client);
        AboutController about;
        about.setClient(&client);
        about.setSearch(&search);

        about.resetLocalCache();
        QCOMPARE(about.resetState(), QStringLiteral("failed"));
        const QString summary = about.resetSummary();
        QVERIFY(summary.startsWith(QStringLiteral("Nothing was cleared")));
        for (const char *what : {"media cache", "event cache", "search index"})
            QVERIFY2(summary.contains(QLatin1String(what)), what);
        QVERIFY(!summary.startsWith(QStringLiteral("Cleared the")));
    }

    void withNoSearchControllerTheIndexStepFailsHonestly()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.resetLocalCache();
        QTRY_COMPARE(about.resetState(), QStringLiteral("failed"));
        QVERIFY(about.resetSummary().contains(
            QStringLiteral("Could not clear: search index")));
    }

    void resetWithoutAnAccountClearsNothingAndSaysSo()
    {
        AboutController about;
        about.resetLocalCache();
        QCOMPARE(about.resetState(), QStringLiteral("failed"));
        QVERIFY(about.resetSummary().contains(QStringLiteral("Nothing was cleared")));
    }

    void theAccountDataBrowserListsGlobalAndPerRoom()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);

        about.loadAccountData();
        QCOMPARE(about.accountDataState(), QStringLiteral("loading"));
        QTRY_COMPARE(about.accountDataState(), QStringLiteral("ready"));
        QCOMPARE(about.accountDataEntries().size(), 2);
        const QVariantMap secret = about.accountDataEntries().at(0).toMap();
        QCOMPARE(secret.value(QStringLiteral("type")).toString(),
                 QStringLiteral("m.cross_signing.master"));
        QVERIFY(secret.value(QStringLiteral("redacted")).toBool());
        QVERIFY(secret.value(QStringLiteral("json")).toString().isEmpty());

        about.loadAccountData(QStringLiteral("!room:mock.local"));
        QCOMPARE(about.accountDataRoomId(), QStringLiteral("!room:mock.local"));
        QCOMPARE(about.accountDataEntries().size(), 0);
        QTRY_COMPARE(about.accountDataState(), QStringLiteral("ready"));
        QCOMPARE(about.accountDataEntries().size(), 1);
        QCOMPARE(client.accountDataRequests,
                 (QStringList{QString(), QStringLiteral("!room:mock.local")}));
    }

    void aLateListingForAnEarlierRequestIsDropped()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.loadAccountData();
        about.loadAccountData(QStringLiteral("!b:mock.local"));
        QTRY_COMPARE(about.accountDataState(), QStringLiteral("ready"));
        QCOMPARE(about.accountDataRoomId(), QStringLiteral("!b:mock.local"));
        QCOMPARE(about.accountDataEntries().size(), 1);
    }

    void signingOutDropsEverythingTheBrowserHeld()
    {
        MockMatrixClient client;
        AboutController about;
        about.setClient(&client);
        about.loadAccountData();
        QTRY_COMPARE(about.accountDataState(), QStringLiteral("ready"));
        about.refreshHomeserver();
        QTRY_COMPARE(about.homeserverState(), QStringLiteral("ready"));

        Q_EMIT client.loggedOut();
        QCOMPARE(about.accountDataState(), QStringLiteral("idle"));
        QVERIFY(about.accountDataEntries().isEmpty());
        QCOMPARE(about.homeserverState(), QStringLiteral("idle"));
        QVERIFY(about.homeserver().isEmpty());
    }

    void theResetConfirmationSaysWhatIsAndIsNotCleared()
    {
        const QString qml = readSource(QStringLiteral("qml/AboutToolsSection.qml"));
        QVERIFY(!qml.isEmpty());
        for (const char *needle : {"event cache", "media cache", "search index",
                                   "does not touch your encryption keys",
                                   "your sign-in"})
            QVERIFY2(qml.contains(QLatin1String(needle)), needle);
    }

    void resetNeverReachesForTheCryptoStoreOrCredentials()
    {
        const QString cpp = readSource(QStringLiteral("src/app/AboutController.cpp"));
        QVERIFY(!cpp.isEmpty());
        for (const char *banned : {"resetCrypto", "CryptoStore", "logout(",
                                   "removeAccount", "deleteStore", "Credential"})
            QVERIFY2(!cpp.contains(QLatin1String(banned)), banned);
    }

    void theDeveloperPanelsAreReadOnly()
    {
        const QString qml =
            readSource(QStringLiteral("qml/DeveloperToolsSection.qml"));
        QVERIFY(!qml.isEmpty());
        QVERIFY(!qml.contains(QLatin1String("setAccountData")));
        QVERIFY(!qml.contains(QLatin1String("TextArea")));
        QVERIFY(qml.contains(QLatin1String("readOnly: true")));
        const QString rust = readSource(QStringLiteral("rust/src/aboutinfo.rs"));
        for (const char *prefix : {"m.secret_storage.", "m.cross_signing.",
                                   "m.megolm_backup."})
            QVERIFY2(rust.contains(QLatin1String(prefix)), prefix);
    }
};

QTEST_MAIN(AboutControllerTest)
#include "AboutControllerTest.moc"
