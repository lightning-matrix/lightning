
#include "matrix/RustSdkMatrixClient.h"
#include "app/SettingsManager.h"
#include "crypto/BackupController.h"
#include "crypto/CryptoManager.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

class E2eeBridgeTest : public QObject
{
    Q_OBJECT

    static QJsonObject device(const QString &id, bool current, bool verified,
                              bool crossSigned, bool trusted)
    {
        return QJsonObject{
            { QStringLiteral("device_id"), id },
            { QStringLiteral("display_name"), QString() },
            { QStringLiteral("last_seen_ts"), 0 },
            { QStringLiteral("last_seen_ip"), QString() },
            { QStringLiteral("is_current"), current },
            { QStringLiteral("has_crypto_identity"), true },
            { QStringLiteral("verified"), verified },
            { QStringLiteral("cross_signed"), crossSigned },
            { QStringLiteral("trusted"), trusted },
        };
    }

    static QJsonObject deviceWithFacts(const QString &id, bool current,
                                       bool verified, bool crossSigned,
                                       bool trusted,
                                       const QString &verificationState,
                                       const QString &crossSigningState,
                                       const QString &policyInclusionState)
    {
        QJsonObject d = device(id, current, verified, crossSigned, trusted);
        d.insert(QStringLiteral("verification_state"), verificationState);
        d.insert(QStringLiteral("cross_signing_state"), crossSigningState);
        d.insert(QStringLiteral("policy_inclusion_state"),
                 policyInclusionState);
        return d;
    }

    static QVariantMap trustRow(const QString &id, bool current,
                                bool hasIdentity, bool verified,
                                bool crossSigned, bool trusted)
    {
        return QVariantMap{
            { QStringLiteral("deviceId"), id },
            { QStringLiteral("isCurrent"), current },
            { QStringLiteral("hasCryptoIdentity"), hasIdentity },
            { QStringLiteral("verified"), verified },
            { QStringLiteral("crossSigned"), crossSigned },
            { QStringLiteral("trusted"), trusted },
        };
    }

private Q_SLOTS:
    void theSessionsTrustFlagSurvivesTheBridge()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy lists(&client, &RustSdkMatrixClient::deviceListUpdated);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("device_list") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("devices"), QJsonArray{
                device(QStringLiteral("CURRENT"), true, true, false, false),
                device(QStringLiteral("SASONLY"), false, true, false, true),
                device(QStringLiteral("SIGNEDONLY"), false, false, true, false),
            } },
        });
        QCOMPARE(lists.count(), 1);
        const QVariantList devices = lists.first().at(1).toList();
        QCOMPARE(devices.size(), 3);
        QHash<QString, bool> trusted;
        for (const QVariant &v : devices) {
            const QVariantMap d = v.toMap();
            QVERIFY2(d.contains(QStringLiteral("trusted")),
                     "the Sessions page reads `trusted`; the bridge dropped it");
            trusted.insert(d.value(QStringLiteral("deviceId")).toString(),
                           d.value(QStringLiteral("trusted")).toBool());
        }
        QCOMPARE(trusted.value(QStringLiteral("CURRENT")), false);
        QCOMPARE(trusted.value(QStringLiteral("SASONLY")), true);
        QCOMPARE(trusted.value(QStringLiteral("SIGNEDONLY")), false);
    }

    void aFetchedUndecryptableRowIsReplacedOnceAfterItsKeyArrives()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        int decrypted = 0;
        QString decryptedId;
        QObject::connect(&client, &RustSdkMatrixClient::eventDecrypted,
                         [&](const QString &, const TimelineEvent &event) {
                             ++decrypted;
                             decryptedId = event.eventId;
                         });
        const QString room = QStringLiteral("!gap:example.org");
        const QString eventId = QStringLiteral("$gap");
        const QJsonObject row{
            { QStringLiteral("event_id"), eventId },
            { QStringLiteral("sender"), QStringLiteral("@them:example.org") },
            { QStringLiteral("body"), QString() },
            { QStringLiteral("msgtype"), QStringLiteral("encrypted") },
            { QStringLiteral("timestamp_ms"), 1000 },
            { QStringLiteral("is_encrypted"), true },
            { QStringLiteral("is_decrypted"), false },
            { QStringLiteral("undecryptable"), true },
            { QStringLiteral("error_kind"), QStringLiteral("no_key") },
            { QStringLiteral("decrypted"), false },
            { QStringLiteral("backlog"), true },
            { QStringLiteral("fetched"), true },
        };
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("timeline_event") },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), row },
        });
        QCOMPARE(decrypted, 0);

        QJsonObject plain = row;
        plain.insert(QStringLiteral("body"), QStringLiteral("the recovered line"));
        plain.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        plain.insert(QStringLiteral("is_decrypted"), true);
        plain.insert(QStringLiteral("undecryptable"), false);
        plain.insert(QStringLiteral("decrypted"), true);
        const QJsonObject event{
            { QStringLiteral("type"), QStringLiteral("event_decrypted") },
            { QStringLiteral("lifecycle"), 1 },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), plain },
        };
        client.handleRustEventForTest(event);
        client.handleRustEventForTest(event);
        QCOMPARE(decrypted, 1);
        QCOMPARE(decryptedId, eventId);
    }

    void aFetchedUtdReplacementDoesNotHideAnUnrelatedHighlightGap()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QString gapRoom;
        int gapCount = 0;
        QObject::connect(&client, &RustSdkMatrixClient::roomHighlightsUnnotified,
                         [&](const QString &room, int count) {
                             gapRoom = room;
                             gapCount += count;
                         });
        const QString room = QStringLiteral("!gap:example.org");
        const auto list = [&](int highlights) {
            const QJsonObject info{
                { QStringLiteral("id"), room },
                { QStringLiteral("name"), QStringLiteral("r") },
                { QStringLiteral("membership"), QStringLiteral("joined") },
                { QStringLiteral("unread_count"), highlights },
                { QStringLiteral("highlight_count"), highlights },
                { QStringLiteral("encrypted"), false },
                { QStringLiteral("encryption_known"), true },
            };
            client.handleRustEventForTest(QJsonObject{
                { QStringLiteral("type"), QStringLiteral("room_snapshot") },
                { QStringLiteral("rooms"), QJsonArray{ info } },
            });
        };
        list(0);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("initial_sync_done") },
        });
        QVERIFY(client.initialSyncDone());

        list(1);
        const QString eventId = QStringLiteral("$fetched");
        const QJsonObject utd{
            { QStringLiteral("event_id"), eventId },
            { QStringLiteral("sender"), QStringLiteral("@them:example.org") },
            { QStringLiteral("body"), QString() },
            { QStringLiteral("msgtype"), QStringLiteral("encrypted") },
            { QStringLiteral("timestamp_ms"), 1000 },
            { QStringLiteral("is_encrypted"), true },
            { QStringLiteral("is_decrypted"), false },
            { QStringLiteral("undecryptable"), true },
            { QStringLiteral("error_kind"), QStringLiteral("no_key") },
            { QStringLiteral("decrypted"), false },
            { QStringLiteral("backlog"), true },
            { QStringLiteral("fetched"), true },
        };
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("timeline_event") },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), utd },
        });
        QJsonObject plain = utd;
        plain.insert(QStringLiteral("body"), QStringLiteral("recovered"));
        plain.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        plain.insert(QStringLiteral("is_decrypted"), true);
        plain.insert(QStringLiteral("undecryptable"), false);
        plain.insert(QStringLiteral("decrypted"), true);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("event_decrypted") },
            { QStringLiteral("lifecycle"), 1 },
            { QStringLiteral("room_id"), room },
            { QStringLiteral("event"), plain },
        });

        QTRY_COMPARE_WITH_TIMEOUT(gapCount, 1, 5000);
        QCOMPARE(gapRoom, room);
    }

    void theSessionsRowsKeepSeparateVerificationAndPolicyFacts()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy lists(&client, &RustSdkMatrixClient::deviceListUpdated);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("device_list") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("devices"), QJsonArray{
                deviceWithFacts(QStringLiteral("CURRENT"), true, true, false,
                                false, QStringLiteral("unverified"),
                                QStringLiteral("not_cross_signed"),
                                QStringLiteral("excluded")),
                deviceWithFacts(QStringLiteral("SASONLY"), false, true, false,
                                true, QStringLiteral("verified"),
                                QStringLiteral("not_cross_signed"),
                                QStringLiteral("excluded")),
                deviceWithFacts(QStringLiteral("SASONLYRELAXED"), false, true,
                                false, true, QStringLiteral("verified"),
                                QStringLiteral("not_cross_signed"),
                                QStringLiteral("not_required")),
                deviceWithFacts(QStringLiteral("SIGNEDONLY"), false, false,
                                true, false, QStringLiteral("unverified"),
                                QStringLiteral("cross_signed"),
                                QStringLiteral("excluded")),
                deviceWithFacts(QStringLiteral("NOIDENTITY"), false, false,
                                false, false, QStringLiteral("unknown"),
                                QStringLiteral("unknown"),
                                QStringLiteral("unknown")),
            } },
        });
        QCOMPARE(lists.count(), 1);
        const QVariantList devices = lists.first().at(1).toList();
        QCOMPARE(devices.size(), 5);
        QHash<QString, QVariantMap> rows;
        for (const QVariant &v : devices) {
            const QVariantMap d = v.toMap();
            rows.insert(d.value(QStringLiteral("deviceId")).toString(), d);
        }
        const auto fact = [&rows](const char *id, const char *key) {
            return rows.value(QString::fromLatin1(id))
                .value(QString::fromLatin1(key)).toString();
        };
        QCOMPARE(fact("CURRENT", "verificationState"),
                 QStringLiteral("unverified"));
        QCOMPARE(fact("CURRENT", "crossSigningState"),
                 QStringLiteral("not_cross_signed"));
        QCOMPARE(fact("CURRENT", "policyInclusionState"),
                 QStringLiteral("excluded"));
        QCOMPARE(fact("SASONLY", "verificationState"),
                 QStringLiteral("verified"));
        QCOMPARE(fact("SASONLY", "crossSigningState"),
                 QStringLiteral("not_cross_signed"));
        QCOMPARE(fact("SASONLY", "policyInclusionState"),
                 QStringLiteral("excluded"));
        QCOMPARE(fact("SASONLYRELAXED", "verificationState"),
                 QStringLiteral("verified"));
        QCOMPARE(fact("SASONLYRELAXED", "crossSigningState"),
                 QStringLiteral("not_cross_signed"));
        QCOMPARE(fact("SASONLYRELAXED", "policyInclusionState"),
                 QStringLiteral("not_required"));
        QCOMPARE(fact("SIGNEDONLY", "verificationState"),
                 QStringLiteral("unverified"));
        QCOMPARE(fact("SIGNEDONLY", "crossSigningState"),
                 QStringLiteral("cross_signed"));
        QCOMPARE(fact("SIGNEDONLY", "policyInclusionState"),
                 QStringLiteral("excluded"));
        QCOMPARE(fact("NOIDENTITY", "verificationState"),
                 QStringLiteral("unknown"));
        QCOMPARE(fact("NOIDENTITY", "crossSigningState"),
                 QStringLiteral("unknown"));
        QCOMPARE(fact("NOIDENTITY", "policyInclusionState"),
                 QStringLiteral("unknown"));
    }

    void onlyOwnerCrossSignedDevicesAreHandoffEligible()
    {
        CryptoManager crypto;
        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
            trustRow(QStringLiteral("CROSSVERIFIED"), false, true, true, true,
                     true),
            trustRow(QStringLiteral("SASONLY"), false, true, true, false, true),
            trustRow(QStringLiteral("LOCALTRUST"), false, true, false, false,
                     true),
            trustRow(QStringLiteral("NOIDENTITY"), false, false, false, true,
                     false),
            trustRow(QStringLiteral("CURRENT"), true, true, true, true, true),
            trustRow(QString(), false, true, true, true, true),
        });
        QVERIFY2(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")),
                 "owner cross-signing must be enough without the SAS flag");
        QVERIFY(crypto.isOwnDeviceHandoffEligible(
            QStringLiteral("CROSSVERIFIED")));
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CURRENT")));
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("SASONLY")),
                 "a verified/trusted row without owner cross-signing is not "
                 "handoff authorization");
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(
            QStringLiteral("LOCALTRUST")));
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(
            QStringLiteral("NOIDENTITY")));
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QString()));
    }

    void aFailedTrustRefreshRevokesEveryEligibleDevice()
    {
        CryptoManager crypto;
        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
            trustRow(QStringLiteral("OTHER"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("OTHER")));

        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(false, QVariantList{});
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")),
                 "a failed list must not leave an affirmative eligibility");
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("OTHER")));

        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("OTHER")),
                 "a device missing from the new list is revoked");
    }

    void aRetiredAccountGenerationCannotBeRevivedByALateList()
    {
        CryptoManager crypto;
        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));

        crypto.retireOwnDeviceTrust();
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")),
                 "an answer from the retired generation must be ignored");

        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
    }

    void aLateAnswerCannotSettleAReplacementRequest()
    {
        CryptoManager crypto;
        QVERIFY2(crypto.noteOwnDeviceTrustListRequest(),
                 "request A must be issued");
        crypto.clearOwnDeviceTrust();
        QVERIFY2(!crypto.noteOwnDeviceTrustListRequest(),
                 "request B must wait until the retired A answer drains");
        QVERIFY2(crypto.applyOwnDeviceTrustList(true, QVariantList{
                     trustRow(QStringLiteral("CROSS"), false, true, false, true,
                              false),
                 }),
                 "draining A must release the queued B");
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")),
                 "a late affirmative A must not grant eligibility");
        QVERIFY(!crypto.applyOwnDeviceTrustList(false, QVariantList{}));
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        QVERIFY2(crypto.noteOwnDeviceTrustListRequest(),
                 "B's failure must settle the current request");
    }

    void anUnrequestedListGrantsNothing()
    {
        CryptoManager crypto;
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")),
                 "a list that was never requested is not current trust state");

        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("CROSS"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        crypto.applyOwnDeviceTrustList(true, QVariantList{
            trustRow(QStringLiteral("OTHER"), false, true, false, true, false),
        });
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("OTHER")));
    }

    void theBridgeFeedsOnlyCrossSignedRowsIntoHandoffTrust()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy lists(&client, &RustSdkMatrixClient::deviceListUpdated);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("device_list") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("devices"), QJsonArray{
                device(QStringLiteral("CROSS"), false, false, true, false),
                device(QStringLiteral("SASONLY"), false, true, false, true),
            } },
        });
        QCOMPARE(lists.count(), 1);
        CryptoManager crypto;
        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(lists.first().at(0).toBool(),
                                       lists.first().at(1).toList());
        QVERIFY(crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
        QVERIFY2(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("SASONLY")),
                 "the display trusted flag is not handoff authorization");

        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("device_list") },
            { QStringLiteral("ok"), false },
            { QStringLiteral("devices"), QJsonArray{} },
        });
        QCOMPARE(lists.count(), 2);
        crypto.noteOwnDeviceTrustListRequest();
        crypto.applyOwnDeviceTrustList(lists.last().at(0).toBool(),
                                       lists.last().at(1).toList());
        QVERIFY(!crypto.isOwnDeviceHandoffEligible(QStringLiteral("CROSS")));
    }

    void userClientTrustFactsSurviveTheBridge()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy listed(&client, &RustSdkMatrixClient::userClientsListed);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("user_clients") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("user_id"), QStringLiteral("@alice:example.org") },
            { QStringLiteral("account_user_id"), QStringLiteral("@me:example.org") },
            { QStringLiteral("is_own_user"), false },
            { QStringLiteral("identity_query"), QStringLiteral("ready") },
            { QStringLiteral("identity"), QJsonObject{
                  { QStringLiteral("known"), true },
                  { QStringLiteral("verified"), true },
                  { QStringLiteral("previously_verified"), false },
                  { QStringLiteral("verification_violation"), true },
              } },
            { QStringLiteral("devices"), QJsonArray{
                  QJsonObject{
                      { QStringLiteral("device_id"), QStringLiteral("CURRENT") },
                      { QStringLiteral("name"), QStringLiteral("This one") },
                      { QStringLiteral("known"), true },
                      { QStringLiteral("is_current"), true },
                      { QStringLiteral("verified"), true },
                      { QStringLiteral("locally_trusted"), true },
                      { QStringLiteral("cross_signed"), false },
                      { QStringLiteral("verified_with_cross_signing"), false },
                  },
                  QJsonObject{
                      { QStringLiteral("device_id"), QStringLiteral("LOCALONLY") },
                      { QStringLiteral("name"), QStringLiteral("Phone") },
                      { QStringLiteral("known"), true },
                      { QStringLiteral("is_current"), false },
                      { QStringLiteral("verified"), true },
                      { QStringLiteral("locally_trusted"), true },
                      { QStringLiteral("cross_signed"), false },
                      { QStringLiteral("verified_with_cross_signing"), false },
                  },
                  QJsonObject{
                      { QStringLiteral("device_id"), QStringLiteral("SIGNEDONLY") },
                      { QStringLiteral("name"), QStringLiteral("Laptop") },
                      { QStringLiteral("known"), true },
                      { QStringLiteral("is_current"), false },
                      { QStringLiteral("verified"), false },
                      { QStringLiteral("locally_trusted"), false },
                      { QStringLiteral("cross_signed"), true },
                      { QStringLiteral("verified_with_cross_signing"), false },
                  },
                  QJsonObject{
                      { QStringLiteral("device_id"), QStringLiteral("PARTIAL") },
                      { QStringLiteral("name"), QStringLiteral("Old event") },
                  },
              } },
        });
        QCOMPARE(listed.count(), 1);
        const QVariantMap result = listed.first().at(1).toMap();
        QCOMPARE(result.value(QStringLiteral("userId")).toString(),
                 QStringLiteral("@alice:example.org"));
        QCOMPARE(result.value(QStringLiteral("accountUserId")).toString(),
                 QStringLiteral("@me:example.org"));
        QCOMPARE(result.value(QStringLiteral("isOwnUser")).toBool(), false);
        QCOMPARE(result.value(QStringLiteral("identityQuery")).toString(),
                 QStringLiteral("ready"));
        const QVariantMap identity = result.value(QStringLiteral("identity")).toMap();
        QCOMPARE(identity.value(QStringLiteral("known")).toBool(), true);
        QCOMPARE(identity.value(QStringLiteral("verified")).toBool(), true);
        QCOMPARE(identity.value(QStringLiteral("verificationViolation")).toBool(),
                 true);

        QHash<QString, QVariantMap> byId;
        for (const QVariant &v : result.value(QStringLiteral("devices")).toList())
            byId.insert(v.toMap().value(QStringLiteral("deviceId")).toString(),
                        v.toMap());
        QCOMPARE(byId.size(), 4);

        const QVariantMap current = byId.value(QStringLiteral("CURRENT"));
        QCOMPARE(current.value(QStringLiteral("isCurrent")).toBool(), true);
        QCOMPARE(current.value(QStringLiteral("verified")).toBool(), true);
        QCOMPARE(current.value(QStringLiteral("locallyTrusted")).toBool(), true);
        QCOMPARE(current.value(QStringLiteral("crossSigned")).toBool(), false);
        QCOMPARE(current.value(QStringLiteral("verifiedWithCrossSigning")).toBool(),
                 false);

        const QVariantMap localOnly = byId.value(QStringLiteral("LOCALONLY"));
        const QVariantMap signedOnly = byId.value(QStringLiteral("SIGNEDONLY"));
        QCOMPARE(localOnly.value(QStringLiteral("isCurrent")).toBool(), false);
        QCOMPARE(signedOnly.value(QStringLiteral("isCurrent")).toBool(), false);
        // Same cross-signing verdict, different local trust.
        QCOMPARE(localOnly.value(QStringLiteral("verifiedWithCrossSigning")).toBool(),
                 false);
        QCOMPARE(signedOnly.value(QStringLiteral("verifiedWithCrossSigning")).toBool(),
                 false);
        QCOMPARE(localOnly.value(QStringLiteral("locallyTrusted")).toBool(), true);
        QCOMPARE(signedOnly.value(QStringLiteral("locallyTrusted")).toBool(), false);
        // The overall verdict and owner signing stay separate facts.
        QCOMPARE(localOnly.value(QStringLiteral("verified")).toBool(), true);
        QCOMPARE(signedOnly.value(QStringLiteral("verified")).toBool(), false);
        QCOMPARE(localOnly.value(QStringLiteral("crossSigned")).toBool(), false);
        QCOMPARE(signedOnly.value(QStringLiteral("crossSigned")).toBool(), true);

        const QVariantMap partial = byId.value(QStringLiteral("PARTIAL"));
        QVERIFY2(!partial.contains(QStringLiteral("locallyTrusted"))
                     && !partial.contains(QStringLiteral("verified"))
                     && !partial.contains(QStringLiteral("crossSigned"))
                     && !partial.contains(QStringLiteral("isCurrent")),
                 "missing trust data must stay absent, not become false");

        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("user_clients") },
            { QStringLiteral("ok"), true },
            { QStringLiteral("user_id"), QStringLiteral("@ghost:example.org") },
            { QStringLiteral("identity_query"), QStringLiteral("ready") },
            { QStringLiteral("identity"), QJsonObject{
                  { QStringLiteral("known"), false },
              } },
            { QStringLiteral("devices"), QJsonArray{} },
        });
        QCOMPARE(listed.count(), 2);
        const QVariantMap unknown =
            listed.last().at(1).toMap().value(QStringLiteral("identity")).toMap();
        QCOMPARE(unknown.value(QStringLiteral("known")).toBool(), false);
        QVERIFY2(!unknown.contains(QStringLiteral("verified"))
                     && !unknown.contains(QStringLiteral("previouslyVerified"))
                     && !unknown.contains(QStringLiteral("verificationViolation")),
                 "an absent identity must not be reported as unverified");
    }

    void aWrongRecoveryKeyIsReportedInOurWordsNotTheSdks()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy results(&client, &RustSdkMatrixClient::keyBackupResult);
        client.handleRustEventForTest(QJsonObject{
            { QStringLiteral("type"), QStringLiteral("key_backup_status") },
            { QStringLiteral("state"), QStringLiteral("failed") },
            { QStringLiteral("category"), QStringLiteral("recovery_key_wrong") },
            { QStringLiteral("message"),
              QStringLiteral("Matrix Rust SDK key backup recover failed: The MAC "
                             "check for the secret storage key failed") },
        });
        QCOMPARE(results.count(), 1);
        QCOMPARE(results.first().at(0).toString(), QStringLiteral("failed"));
        const QString shown = results.first().at(1).toString();
        QCOMPARE(shown, BackupController::recoveryFailureText(
                            QStringLiteral("recovery_key_wrong")));
        QVERIFY2(!shown.contains(QStringLiteral("MAC"))
                     && !shown.contains(QStringLiteral("SDK")),
                 qPrintable(shown));
    }

    void aFailureAfterVerificationSaysTheSessionIsVerified()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QSignalSpy results(&client, &RustSdkMatrixClient::keyBackupResult);
        const auto failed = [&](const char *category, bool verified, bool became) {
            client.handleRustEventForTest(QJsonObject{
                { QStringLiteral("type"), QStringLiteral("key_backup_status") },
                { QStringLiteral("state"), QStringLiteral("failed") },
                { QStringLiteral("category"), QLatin1String(category) },
                { QStringLiteral("session_verified"), verified },
                { QStringLiteral("became_verified"), became },
            });
            return results.last().at(1).toString();
        };
        const QString became = failed("network", true, true);
        QVERIFY2(became.contains(QStringLiteral("now verified")), qPrintable(became));
        QVERIFY2(!became.contains(QStringLiteral("Verify this session")),
                 qPrintable(became));
        const QString already = failed("network", true, false);
        QVERIFY2(already.contains(QStringLiteral("is verified"))
                     && !already.contains(QStringLiteral("now")),
                 qPrintable(already));
        QVERIFY(!failed("network", false, false).contains(QStringLiteral("verified")));
        QCOMPARE(failed("recovery_key_wrong", true, false),
                 BackupController::recoveryFailureText(
                     QStringLiteral("recovery_key_wrong")));
        QCOMPARE(failed("recovery_key_malformed", true, false),
                 BackupController::recoveryFailureText(
                     QStringLiteral("recovery_key_malformed")));
    }

    void aDeferredReopenRunsOnlyForATimelineStillOpenAndStillOwed()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        client.m_recoveryReopens.setWindowMsForTest(40);
        const QString room = QStringLiteral("!r:example.org");
        int reopened = 0;
        int asked = 0;
        const auto admit = [&] {
            return client.admitRecoveryReopen(
                room, "test",
                [&client, &asked, room] {
                    ++asked;
                    return client.roomTimelineStillOpen(room);
                },
                [&reopened] { ++reopened; });
        };
        const auto exhaust = [&] {
            for (int i = 0; i < matrix::RecoveryReopenBudget::kMaxReopens; ++i)
                QVERIFY(admit());
            QVERIFY(!admit());
        };

        client.m_timelineTrackers[room].request(room);
        exhaust();
        QTRY_COMPARE_WITH_TIMEOUT(reopened, 1, 2000);
        QTest::qWait(120);
        QCOMPARE(reopened, 1);
        QCOMPARE(asked, 1);

        client.m_recoveryReopens.clear();
        client.closeRoomView(room);
        exhaust();
        client.m_timelineTrackers.remove(room);
        client.m_timelineTrackers[QStringLiteral("!other:example.org")].request(
            QStringLiteral("!other:example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(asked, 2, 2000);
        QTest::qWait(120);
        QCOMPARE(reopened, 1);

        client.m_timelineTrackers[room].request(room);
        client.m_recoveryReopens.clear();
        exhaust();
        client.m_recoveryReopens.clear();
        QTest::qWait(200);
        QCOMPARE(reopened, 1);
        QCOMPARE(asked, 2);
    }
};

QTEST_MAIN(E2eeBridgeTest)
#include "E2eeBridgeTest.moc"
