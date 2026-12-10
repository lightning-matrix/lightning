
#include "matrix/RustSdkMatrixClient.h"
#include "app/SettingsManager.h"
#include "calls/CallHandoff.h"
#include "crypto/BackupController.h"
#include "crypto/CryptoManager.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

using namespace lightning::calls;

namespace {

QString hex32(qulonglong value)
{
    return QStringLiteral("%1").arg(value, 32, 16, QChar('0'));
}

HandoffEnvelope handoffEnvelope(const HandoffCommand &command, bool fromTarget)
{
    HandoffEnvelope message;
    message.version = kHandoffWireVersion;
    message.op = command.op;
    message.handoffId = command.key.handoffId;
    message.roomId = command.key.roomId;
    message.slotId = command.key.slotId;
    message.sourceDevice = command.key.sourceDevice;
    message.targetDevice = command.key.targetDevice;
    message.sourceMember = command.key.sourceMember;
    message.targetMember = command.key.targetMember;
    message.sourceEpoch = command.sourceEpoch;
    message.previousIntent = command.intent;
    message.reason = command.reason;
    message.accountGeneration = command.key.accountGeneration;
    message.callGeneration = command.key.callGeneration;
    message.decodedBytes = 512;
    if (fromTarget) {
        message.authenticatedSender = command.key.targetDevice;
        message.authenticatedRecipient = command.key.sourceDevice;
    } else {
        message.authenticatedSender = command.key.sourceDevice;
        message.authenticatedRecipient = command.key.targetDevice;
    }
    return message;
}

int handoffCommandCount(const QVector<HandoffCommand> &commands,
                        HandoffCommandType type)
{
    int count = 0;
    for (const HandoffCommand &command : commands) {
        if (command.type == type)
            ++count;
    }
    return count;
}

// Scripted transport between the two pure handoff machines: it decides
// whether an outgoing message is delivered, refused, or left indeterminate.
struct HandoffPair {
    enum class ReadyDelivery { Deliver, Refuse, Timeout };

    qint64 now = 5000;
    int idCounter = 0;
    int epochCounter = 0;
    QSet<QString> trusted{ QStringLiteral("SOURCE"),
                          QStringLiteral("TARGET") };
    HandoffTombstones tombstones{ [this] { return now; } };
    HandoffMember sourceMember{ QStringLiteral("stable4143"),
                                QStringLiteral("source-instance"), 0 };
    HandoffMember targetMember{ QStringLiteral("stable4143"),
                                QStringLiteral("target-instance"), 0 };
    CallHandoffSource source;
    CallHandoffTarget target;
    QVector<HandoffCommand> sourceCommands;
    QVector<HandoffCommand> targetCommands;
    ReadyDelivery readyDelivery = ReadyDelivery::Deliver;
    bool duplicateReady = false;

    HandoffPair()
        : source(sourceConfig())
        , target(targetConfig())
    {
    }

    HandoffSourceConfig sourceConfig()
    {
        HandoffSourceConfig config;
        config.accountGeneration = 7;
        config.callGeneration = 11;
        config.roomId = QStringLiteral("!handoff:test");
        config.slotId = QStringLiteral("m.call#room");
        config.localDevice = QStringLiteral("SOURCE");
        config.localMember = sourceMember;
        config.localIntent = HandoffIntent{ true, true, false };
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &tombstones;
        config.newSourceEpoch = [this] {
            return hex32(static_cast<qulonglong>(++epochCounter));
        };
        return config;
    }

    HandoffTargetConfig targetConfig()
    {
        HandoffTargetConfig config;
        config.accountGeneration = 7;
        config.callGeneration = 11;
        config.roomId = QStringLiteral("!handoff:test");
        config.slotId = QStringLiteral("m.call#room");
        config.localDevice = QStringLiteral("TARGET");
        config.allowedIntent = HandoffIntent{ true, true, false };
        config.clock = [this] { return now; };
        config.isTrusted = [this](const QString &device) {
            return trusted.contains(device);
        };
        config.tombstones = &tombstones;
        config.newHandoffId = [this] {
            return hex32(static_cast<qulonglong>(++idCounter));
        };
        return config;
    }

    bool begin()
    {
        target.beginMove(QStringLiteral("SOURCE"), sourceMember);
        pump();
        if (target.state() != CallHandoffTarget::State::JoiningMuted)
            return false;
        target.membershipJoined(targetMember);
        pump();
        return target.state() == CallHandoffTarget::State::WaitingForReady
            && source.state() == CallHandoffSource::State::Quiescing;
    }

    void routeSourceCommand(const HandoffCommand &command)
    {
        sourceCommands.append(command);
        switch (command.type) {
        case HandoffCommandType::SendReady:
            if (readyDelivery != ReadyDelivery::Deliver)
                break;
            target.receive(handoffEnvelope(command, false));
            if (duplicateReady)
                target.receive(handoffEnvelope(command, false));
            break;
        case HandoffCommandType::SendReject:
        case HandoffCommandType::SendCancel:
            target.receive(handoffEnvelope(command, false));
            break;
        default:
            break;
        }
    }

    void routeTargetCommand(const HandoffCommand &command)
    {
        targetCommands.append(command);
        switch (command.type) {
        case HandoffCommandType::SendRequest:
        case HandoffCommandType::SendComplete:
        case HandoffCommandType::SendCancel:
            source.receive(handoffEnvelope(command, true));
            break;
        default:
            break;
        }
    }

    void pump()
    {
        for (int i = 0; i < 32; ++i) {
            const QVector<HandoffCommand> fromSource = source.takeCommands();
            for (const HandoffCommand &command : fromSource)
                routeSourceCommand(command);
            const QVector<HandoffCommand> fromTarget = target.takeCommands();
            for (const HandoffCommand &command : fromTarget)
                routeTargetCommand(command);
            if (fromSource.isEmpty() && fromTarget.isEmpty())
                break;
        }
    }

    void deliverLateReady()
    {
        for (const HandoffCommand &command : sourceCommands) {
            if (command.type == HandoffCommandType::SendReady) {
                target.receive(handoffEnvelope(command, false));
                return;
            }
        }
    }
};

} // namespace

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

    static QString handoffId()
    {
        return QStringLiteral("00112233445566778899aabbccddeeff");
    }

    static QString handoffEpoch()
    {
        return QStringLiteral("ffeeddccbbaa99887766554433221100");
    }

    static QString handoffRoom()
    {
        return QStringLiteral("!call:example.org");
    }

    static QJsonObject handoffMember(const QString &protocol,
                                     const QString &id,
                                     qint64 joinedAtMs = 0)
    {
        QJsonObject member{
            { QStringLiteral("protocol"), protocol },
            { QStringLiteral("id"), id },
        };
        if (joinedAtMs > 0) {
            member.insert(QStringLiteral("joined_at_ms"),
                          static_cast<double>(joinedAtMs));
        }
        return member;
    }

    static QJsonObject handoffControlEvent(const QString &op)
    {
        return QJsonObject{
            { QStringLiteral("type"), QStringLiteral("call_handoff") },
            { QStringLiteral("lifecycle"), 3 },
            { QStringLiteral("op"), op },
            { QStringLiteral("handoff_id"), handoffId() },
            { QStringLiteral("room_id"), handoffRoom() },
            { QStringLiteral("slot_id"), QStringLiteral("m.call#room") },
            { QStringLiteral("source_member"),
              handoffMember(QStringLiteral("stable4143"),
                            QStringLiteral("source-instance")) },
            { QStringLiteral("target_member"),
              handoffMember(QStringLiteral("stable4143"),
                            QStringLiteral("target-instance")) },
            { QStringLiteral("source_epoch"), QJsonValue::Null },
            { QStringLiteral("previous_intent"), QJsonValue::Null },
            { QStringLiteral("reason"), QJsonValue::Null },
        };
    }

    static QJsonObject handoffSentEvent(quint64 opId, const QString &op,
                                        bool ok, const QString &category)
    {
        return QJsonObject{
            { QStringLiteral("type"), QStringLiteral("call_handoff_sent") },
            { QStringLiteral("op_id"), static_cast<double>(opId) },
            { QStringLiteral("lifecycle"), 3 },
            { QStringLiteral("op"), op },
            { QStringLiteral("ok"), ok },
            { QStringLiteral("category"), category },
        };
    }

    void aValidatedHandoffControlReachesTheStateMachine()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QVector<CallHandoffControl> controls;
        QObject::connect(&client, &MatrixClient::callHandoffControl,
                         [&controls](const CallHandoffControl &control) {
                             controls.append(control);
                         });
        QJsonObject ready = handoffControlEvent(QStringLiteral("ready"));
        ready.insert(QStringLiteral("source_epoch"), handoffEpoch());
        ready.insert(QStringLiteral("previous_intent"), QJsonObject{
            { QStringLiteral("mic_enabled"), true },
            { QStringLiteral("camera_enabled"), false },
        });
        client.handleRustEventForTest(ready);
        QCOMPARE(controls.size(), 1);
        const CallHandoffControl control = controls.first();
        QCOMPARE(static_cast<int>(control.op),
                 static_cast<int>(CallHandoffOp::Ready));
        QCOMPARE(control.handoffId, handoffId());
        QCOMPARE(control.roomId, handoffRoom());
        QCOMPARE(control.slotId, QStringLiteral("m.call#room"));
        QCOMPARE(control.lifecycle, quint64(3));
        QVERIFY(control.accountGeneration > 0);
        QCOMPARE(control.sourceEpoch, handoffEpoch());
        QVERIFY(control.hasPreviousIntent);
        QVERIFY(control.microphone);
        QVERIFY(!control.camera);
        QCOMPARE(control.sourceMember.protocol, QStringLiteral("stable4143"));
        QCOMPARE(control.sourceMember.memberId,
                 QStringLiteral("source-instance"));
        QCOMPARE(control.targetMember.memberId,
                 QStringLiteral("target-instance"));
    }

    void malformedHandoffControlsAreDroppedAtTheBoundary()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        int controls = 0;
        QObject::connect(&client, &MatrixClient::callHandoffControl,
                         [&controls](const CallHandoffControl &) {
                             ++controls;
                         });
        const auto dropped = [&client](const QJsonObject &event) {
            client.handleRustEventForTest(event);
        };

        QJsonObject event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("op"), QStringLiteral("steal"));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("handoff_id"),
                     handoffId().toUpper());
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("room_id"),
                     QStringLiteral("!call:example.org\n"));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("source_member"),
                     handoffMember(QStringLiteral("stable4143"),
                                   QStringLiteral("source-instance"), 5));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("source_member"),
                     handoffMember(QStringLiteral("legacy3401"),
                                   QStringLiteral("source-instance")));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("target_member"),
                     event.value(QStringLiteral("source_member")));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("ready"));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("ready"));
        event.insert(QStringLiteral("source_epoch"), handoffEpoch());
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.insert(QStringLiteral("previous_intent"), QJsonObject{
            { QStringLiteral("mic_enabled"), true },
            { QStringLiteral("camera_enabled"), false },
        });
        dropped(event);

        event = handoffControlEvent(QStringLiteral("cancel"));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("cancel"));
        event.insert(QStringLiteral("reason"), QStringLiteral("because"));
        dropped(event);

        event = handoffControlEvent(QStringLiteral("complete"));
        event.insert(QStringLiteral("source_epoch"), handoffEpoch());
        event.insert(QStringLiteral("previous_intent"), QJsonObject{
            { QStringLiteral("mic_enabled"), true },
            { QStringLiteral("camera_enabled"), false },
        });
        dropped(event);

        event = handoffControlEvent(QStringLiteral("request"));
        event.remove(QStringLiteral("lifecycle"));
        dropped(event);

        QCOMPARE(controls, 0);
    }

    void handoffSendOutcomeSettlesOnceAndKeepsIndeterminate()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QVector<CallHandoffOutcome> outcomes;
        QObject::connect(&client, &MatrixClient::callHandoffSendOutcome,
                         [&outcomes](const CallHandoffOutcome &outcome) {
                             outcomes.append(outcome);
                         });
        QCOMPARE(client.admitOperationForTest(
                     900, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:ready"), handoffRoom()),
                 900ull);
        client.handleRustEventForTest(
            handoffSentEvent(900, QStringLiteral("ready"), false,
                             QStringLiteral("send_failed")));
        QCOMPARE(outcomes.size(), 1);
        QCOMPARE(outcomes.first().opId, 900ull);
        QCOMPARE(static_cast<int>(outcomes.first().op),
                 static_cast<int>(CallHandoffOp::Ready));
        QVERIFY(!outcomes.first().ok);
        QVERIFY2(outcomes.first().indeterminate,
                 "a transport failure may still have reached the peer");
        QCOMPARE(outcomes.first().category, QStringLiteral("send_failed"));

        client.handleRustEventForTest(
            handoffSentEvent(900, QStringLiteral("ready"), true, QString()));
        QCOMPARE(outcomes.size(), 1);
        client.handleRustEventForTest(
            handoffSentEvent(900, QStringLiteral("ready"), false,
                             QStringLiteral("send_failed")));
        QCOMPARE(outcomes.size(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, quint64(2));
    }

    void aHandoffRefusalIsNotIndeterminate()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QVector<CallHandoffOutcome> outcomes;
        QObject::connect(&client, &MatrixClient::callHandoffSendOutcome,
                         [&outcomes](const CallHandoffOutcome &outcome) {
                             outcomes.append(outcome);
                         });
        QCOMPARE(client.admitOperationForTest(
                     901, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:request"), handoffRoom()),
                 901ull);
        client.handleRustEventForTest(
            handoffSentEvent(901, QStringLiteral("request"), false,
                             QStringLiteral("untrusted")));
        QCOMPARE(outcomes.size(), 1);
        QVERIFY(!outcomes.first().indeterminate);

        QCOMPARE(client.admitOperationForTest(
                     902, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:ready"), handoffRoom()),
                 902ull);
        client.handleRustEventForTest(
            handoffSentEvent(902, QStringLiteral("ready"), false, QString()));
        QCOMPARE(outcomes.size(), 2);
        QVERIFY(outcomes.at(1).indeterminate);

        QCOMPARE(client.admitOperationForTest(
                     903, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:complete"), handoffRoom()),
                 903ull);
        client.handleRustEventForTest(
            handoffSentEvent(903, QStringLiteral("complete"), true, QString()));
        QCOMPARE(outcomes.size(), 3);
        QVERIFY(outcomes.at(2).ok);
        QVERIFY(!outcomes.at(2).indeterminate);
    }

    void aHandoffOutcomeForAnotherOperationIsDropped()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QVector<CallHandoffOutcome> outcomes;
        QObject::connect(&client, &MatrixClient::callHandoffSendOutcome,
                         [&outcomes](const CallHandoffOutcome &outcome) {
                             outcomes.append(outcome);
                         });
        QCOMPARE(client.admitOperationForTest(
                     904, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:ready"), handoffRoom()),
                 904ull);
        client.handleRustEventForTest(
            handoffSentEvent(904, QStringLiteral("complete"), true, QString()));
        QCOMPARE(outcomes.size(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().foreignFamily, quint64(1));
    }

    void aHandoffOutcomeAfterLogoutIsDropped()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        QVector<CallHandoffOutcome> outcomes;
        QObject::connect(&client, &MatrixClient::callHandoffSendOutcome,
                         [&outcomes](const CallHandoffOutcome &outcome) {
                             outcomes.append(outcome);
                         });
        QCOMPARE(client.admitOperationForTest(
                     905, matrix::operations::Family::Calls,
                     QStringLiteral("handoff:ready"), handoffRoom()),
                 905ull);
        client.retireOperationsForTest();
        client.handleRustEventForTest(
            handoffSentEvent(905, QStringLiteral("ready"), true, QString()));
        QCOMPARE(outcomes.size(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, quint64(1));
    }

    void aControlFromAChangedAccountIsDropped()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        int controls = 0;
        QObject::connect(&client, &MatrixClient::callHandoffControl,
                         [&controls](const CallHandoffControl &) {
                             ++controls;
                         });
        const quint64 generation = client.m_lifecycle.beginSession();
        client.handleRustEvent(handoffControlEvent(QStringLiteral("request")),
                               generation);
        QCOMPARE(controls, 1);

        client.invalidateLifecycleForTest();
        client.handleRustEvent(handoffControlEvent(QStringLiteral("request")),
                               generation);
        QCOMPARE(controls, 1);

        const quint64 next = client.m_lifecycle.beginSession();
        QVERIFY(next != generation);
        client.handleRustEvent(handoffControlEvent(QStringLiteral("request")),
                               next);
        QCOMPARE(controls, 2);
    }

    void aRefusedReadySendKeepsTheSourceFenced()
    {
        HandoffPair pair;
        pair.readyDelivery = HandoffPair::ReadyDelivery::Refuse;
        QVERIFY(pair.begin());
        pair.source.quiescenceConfirmed();
        pair.pump();
        QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
        QVERIFY(pair.source.readyMayHaveBeenSent());
        QCOMPARE(handoffCommandCount(pair.sourceCommands,
                                     HandoffCommandType::RestorePublishing),
                 0);
        QVERIFY(pair.target.state()
                == CallHandoffTarget::State::WaitingForReady);
    }

    void anAcceptedHandoffMovesTheCallOnce()
    {
        HandoffPair pair;
        QVERIFY(pair.begin());
        pair.source.quiescenceConfirmed();
        pair.pump();
        QCOMPARE(handoffCommandCount(pair.targetCommands,
                                     HandoffCommandType::SetPublishing),
                 1);
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
        pair.target.publishingConfirmed();
        pair.pump();
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Active);
        QVERIFY(pair.source.state() == CallHandoffSource::State::Closed);
        QCOMPARE(handoffCommandCount(pair.targetCommands,
                                     HandoffCommandType::SendComplete),
                 1);
        QCOMPARE(handoffCommandCount(pair.sourceCommands,
                                     HandoffCommandType::TeardownLocalMedia),
                 1);
    }

    void anIndeterminateReadyTimeoutNeverResumesTheSource()
    {
        HandoffPair pair;
        pair.readyDelivery = HandoffPair::ReadyDelivery::Timeout;
        QVERIFY(pair.begin());
        pair.source.quiescenceConfirmed();
        pair.pump();
        QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
        QVERIFY(pair.source.readyMayHaveBeenSent());

        pair.now += kHandoffTargetDeadlineMs + 1;
        pair.target.tick();
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Failed);
        pair.deliverLateReady();
        pair.pump();
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Failed);
        QCOMPARE(handoffCommandCount(pair.targetCommands,
                                     HandoffCommandType::SetPublishing),
                 0);

        pair.now += kHandoffPausedDeadlineMs + 1;
        pair.source.tick();
        pair.pump();
        QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
        QCOMPARE(handoffCommandCount(pair.sourceCommands,
                                     HandoffCommandType::RestorePublishing),
                 0);

        HandoffEnvelope lateComplete;
        lateComplete.version = kHandoffWireVersion;
        lateComplete.op = HandoffOp::Complete;
        lateComplete.handoffId = pair.source.activeHandoffId();
        lateComplete.roomId = QStringLiteral("!handoff:test");
        lateComplete.slotId = QStringLiteral("m.call#room");
        lateComplete.sourceDevice = QStringLiteral("SOURCE");
        lateComplete.targetDevice = QStringLiteral("TARGET");
        lateComplete.sourceMember = pair.sourceMember;
        lateComplete.targetMember = pair.targetMember;
        lateComplete.sourceEpoch = pair.source.sourceEpoch();
        lateComplete.accountGeneration = 7;
        lateComplete.callGeneration = 11;
        lateComplete.authenticatedSender = QStringLiteral("TARGET");
        lateComplete.authenticatedRecipient = QStringLiteral("SOURCE");
        pair.source.receive(lateComplete);
        pair.pump();
        QVERIFY(pair.source.state() == CallHandoffSource::State::Paused);
        QCOMPARE(handoffCommandCount(pair.sourceCommands,
                                     HandoffCommandType::TeardownLocalMedia),
                 0);
    }

    void aDuplicateReadyActivatesTheTargetOnce()
    {
        HandoffPair pair;
        pair.duplicateReady = true;
        QVERIFY(pair.begin());
        pair.source.quiescenceConfirmed();
        pair.pump();
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
        QCOMPARE(handoffCommandCount(pair.targetCommands,
                                     HandoffCommandType::SetPublishing),
                 1);
        QCOMPARE(handoffCommandCount(pair.targetCommands,
                                     HandoffCommandType::SendComplete),
                 0);
    }

    void aBridgeControlDrivesTheTargetFence()
    {
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        HandoffPair pair;
        pair.target.beginMove(QStringLiteral("SOURCE"), pair.sourceMember);
        pair.target.membershipJoined(pair.targetMember);
        QCOMPARE(handoffCommandCount(pair.target.takeCommands(),
                                     HandoffCommandType::SendRequest),
                 1);
        QVERIFY(pair.target.state()
                == CallHandoffTarget::State::WaitingForReady);

        QObject::connect(&client, &MatrixClient::callHandoffControl,
                         [&pair](const CallHandoffControl &control) {
                             if (control.op != CallHandoffOp::Ready)
                                 return;
                             HandoffEnvelope message;
                             message.version = kHandoffWireVersion;
                             message.op = HandoffOp::Ready;
                             message.handoffId = control.handoffId;
                             message.roomId = control.roomId;
                             message.slotId = control.slotId;
                             message.sourceDevice = QStringLiteral("SOURCE");
                             message.targetDevice = QStringLiteral("TARGET");
                             message.sourceMember = pair.sourceMember;
                             message.targetMember = pair.targetMember;
                             message.sourceEpoch = control.sourceEpoch;
                             message.previousIntent = HandoffIntent{
                                 control.microphone, control.camera, false };
                             message.accountGeneration = 7;
                             message.callGeneration = 11;
                             message.decodedBytes = 512;
                             message.authenticatedSender =
                                 QStringLiteral("SOURCE");
                             message.authenticatedRecipient =
                                 QStringLiteral("TARGET");
                             pair.target.receive(message);
                         });

        QJsonObject ready = handoffControlEvent(QStringLiteral("ready"));
        ready.insert(QStringLiteral("handoff_id"),
                     pair.target.activeHandoffId());
        ready.insert(QStringLiteral("room_id"),
                     QStringLiteral("!handoff:test"));
        ready.insert(QStringLiteral("source_epoch"), handoffEpoch());
        ready.insert(QStringLiteral("previous_intent"), QJsonObject{
            { QStringLiteral("mic_enabled"), true },
            { QStringLiteral("camera_enabled"), true },
        });
        client.handleRustEventForTest(ready);
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
        const QVector<HandoffCommand> first = pair.target.takeCommands();
        QCOMPARE(handoffCommandCount(first, HandoffCommandType::SetPublishing),
                 1);
        for (const HandoffCommand &command : first) {
            if (command.type != HandoffCommandType::SetPublishing)
                continue;
            QVERIFY(command.intent.microphone);
            QVERIFY(command.intent.camera);
            QVERIFY(!command.intent.screenShare);
        }

        client.handleRustEventForTest(ready);
        QCOMPARE(handoffCommandCount(pair.target.takeCommands(),
                                     HandoffCommandType::SetPublishing),
                 0);
        QVERIFY(pair.target.state() == CallHandoffTarget::State::Activating);
    }
};

QTEST_MAIN(E2eeBridgeTest)
#include "E2eeBridgeTest.moc"
