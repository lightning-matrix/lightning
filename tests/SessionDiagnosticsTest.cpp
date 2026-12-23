#include "app/SessionDiagnostics.h"

#include <QCryptographicHash>

#include <QtTest>

using namespace matrix::app_diagnostics;

class SessionDiagnosticsTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void hashIsStableNonReversibleAndShort();
    void hashIsNotReversibleByDictionaryAttack();
    void hashOfEmptyIsEmpty();
    void redactsAccessAndRefreshTokens();
    void redactsPasswordsAndPassphrases();
    void redactsRecoveryKeys();
    void redactsBareMatrixUserIds();
    void redactsLongOpaqueKeyMaterial();
    void keepsLongSnakeCaseReasonCodes();
    void reportNeverLeaksInjectedSecrets();
    void reportKeepsUsefulMetadata();
    void reportContainsNoRawUserId();
    void redactsFilesystemPaths();
    void reportAlwaysStatesLocalStateBoundaries();
    void reportDistinguishesLockedKeyringFromAbsentCredential();
    void reportCountsHeldAndUnconfirmedStores();
    void reportShowsWaitingAndRefusedSends();
    void reportSeparatesAdoptedProfileFromPendingTrust();
    void capabilitiesNeedEveryKindOfEvidence();
    void theReportShowsCapabilitiesAsEvidenceNotOneLabel();
    void threadsNeedMatrix14AndTheServerAnswer();
    void pollsNeedNoServerFeature();
    void callsAreNotBlockedByAnUnstableFeaturesFlag();
    void unCheckedServerEvidenceRendersAsNotChecked();
    void reportPendingReconnectSeparatesCapturedFromConfigured();
    void reportLeavesTrustUnknownWithoutABuiltClient();
    void reportKeepsAdoptedBackgroundPolicyAndRedactsIdentifiers();
    void applyHandleTrustPolicyMapsTheLoginOkSnapshot();
};

void SessionDiagnosticsTest::hashIsStableNonReversibleAndShort()
{
    const QByteArray salt = newReportSalt();
    const QString a = hashIdentifier(QStringLiteral("@alice:example.org"), salt);
    const QString b = hashIdentifier(QStringLiteral("@alice:example.org"), salt);
    const QString c = hashIdentifier(QStringLiteral("@bob:example.org"), salt);

    QCOMPARE(a, b);
    QVERIFY(a != c);
    QCOMPARE(a.size(), 16);
    QVERIFY(!a.contains(QLatin1String("alice")));
    QCOMPARE(hashIdentifier(QStringLiteral("  @alice:example.org  "), salt), a);
}

void SessionDiagnosticsTest::hashIsNotReversibleByDictionaryAttack()
{
    const QString id = QStringLiteral("@alice:example.org");
    const QByteArray saltA = newReportSalt();
    const QByteArray saltB = newReportSalt();

    QVERIFY(saltA != saltB);
    QCOMPARE(saltA.size(), 32);
    QVERIFY(hashIdentifier(id, saltA) != hashIdentifier(id, saltB));

    const QByteArray unsalted =
        QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256);
    QVERIFY(hashIdentifier(id, saltA)
            != QString::fromLatin1(unsalted.toHex().left(16)));
}

void SessionDiagnosticsTest::hashOfEmptyIsEmpty()
{
    const QByteArray salt = newReportSalt();
    QVERIFY(hashIdentifier(QString{}, salt).isEmpty());
    QVERIFY(hashIdentifier(QStringLiteral("   "), salt).isEmpty());
}

void SessionDiagnosticsTest::redactsAccessAndRefreshTokens()
{
    const QString out = redactSensitive(QStringLiteral(
        "sync failed: access_token=syt_bWl6ZXJk_AbCdEfGhIjKlMnOp_1a2b3c "
        "refresh_token: mda_QQQQwwwwEEEErrrrTTTTyyyy"));
    QVERIFY(!out.contains(QLatin1String("syt_")));
    QVERIFY(!out.contains(QLatin1String("mda_")));
    QVERIFY(!out.contains(QLatin1String("bWl6ZXJk")));
    QVERIFY(out.contains(QLatin1String("<redacted>")));
    QVERIFY(out.contains(QLatin1String("access_token")));
}

void SessionDiagnosticsTest::redactsPasswordsAndPassphrases()
{
    const QString out = redactSensitive(QStringLiteral(
        "login rejected password=hunter2correcthorse passphrase: \"s3cr3t-phrase\""));
    QVERIFY(!out.contains(QLatin1String("hunter2correcthorse")));
    QVERIFY(!out.contains(QLatin1String("s3cr3t-phrase")));
}

void SessionDiagnosticsTest::redactsRecoveryKeys()
{
    const QString out = redactSensitive(QStringLiteral(
        "recovery: EsTc 5rPk 9uWq 2mFa 7vNz 3xLb 8jHd 4kGy 6tRs 1pQw 5nMv 9cZx"));
    QVERIFY(!out.contains(QLatin1String("EsTc")));
    QVERIFY(!out.contains(QLatin1String("9cZx")));
    QVERIFY(out.contains(QLatin1String("<redacted>")));
}

void SessionDiagnosticsTest::redactsBareMatrixUserIds()
{
    const QString out = redactSensitive(
        QStringLiteral("restore failed for @mizerd:matrix.example.net"));
    QVERIFY(!out.contains(QLatin1String("mizerd")));
    QVERIFY(!out.contains(QLatin1String("matrix.example.net")));
}

void SessionDiagnosticsTest::redactsLongOpaqueKeyMaterial()
{
    const QString megolm = QStringLiteral(
        "AgAAAAxvbGl2ZXIrbWVnb2xtK3Nlc3Npb24ra2V5K21hdGVyaWFs");
    const QString out = redactSensitive(
        QStringLiteral("imported session ") + megolm);
    QVERIFY(!out.contains(megolm));
    QVERIFY(out.contains(QLatin1String("<redacted>")));
}

void SessionDiagnosticsTest::keepsLongSnakeCaseReasonCodes()
{
    for (const auto &code : {QStringLiteral("saved_session_without_store"),
                             QStringLiteral("store_without_session_metadata"),
                             QStringLiteral("existing_store_requires_restore"),
                             QStringLiteral("sdk_store_ownership_mismatch"),
                             QStringLiteral("invalid_saved_account_identity")}) {
        QVERIFY2(redactSensitive(code).contains(code),
                 qPrintable(QStringLiteral("redacted reason code: %1").arg(code)));
    }
    const QString mixed = QStringLiteral("AbCd3fGh1jKlMn0pQrSt2vWxYz");
    QVERIFY(!redactSensitive(mixed).contains(mixed));
}

void SessionDiagnosticsTest::reportNeverLeaksInjectedSecrets()
{
    Report r;
    r.appVersion = QStringLiteral("0.6.4");
    r.backendName = QStringLiteral("rust");
    r.rustSdkVersion =
        QStringLiteral("matrix-sdk 0.18 token=syt_leakedtokenvalue_abcdef");
    r.connectionStatus =
        QStringLiteral("error: access_token=syt_anotherleak_zzz rejected");
    r.syncMode = QStringLiteral("sliding");
    r.loginStage = QStringLiteral("authenticating");
    r.cryptoStatusSummary = QStringLiteral(
        "recovery_key: EsTc 5rPk 9uWq 2mFa 7vNz 3xLb 8jHd 4kGy 6tRs 1pQw 5nMv 9cZx");
    r.sessionTrustState = QStringLiteral("Verified for @mizerd:example.net");
    r.verificationState = QStringLiteral("done");
    r.osProduct = QStringLiteral("NixOS 25.11");
    r.desktopSession = QStringLiteral("KDE");

    const QString out = renderReport(r);

    QVERIFY(!out.contains(QLatin1String("syt_")));
    QVERIFY(!out.contains(QLatin1String("leakedtokenvalue")));
    QVERIFY(!out.contains(QLatin1String("anotherleak")));
    QVERIFY(!out.contains(QLatin1String("EsTc")));
    QVERIFY(!out.contains(QLatin1String("mizerd")));
    QVERIFY(!out.contains(QLatin1String("example.net")));
}

void SessionDiagnosticsTest::reportKeepsUsefulMetadata()
{
    Report r;
    r.appVersion = QStringLiteral("0.6.4");
    r.buildType = QStringLiteral("release");
    r.backendName = QStringLiteral("rust");
    r.qtVersion = QStringLiteral("6.11.1");
    r.osProduct = QStringLiteral("NixOS 25.11");
    r.accountCount = 2;
    const QByteArray salt = newReportSalt();
    r.activeAccountHash = hashIdentifier(QStringLiteral("@a:example.org"), salt);
    r.accountHashes = {r.activeAccountHash,
                       hashIdentifier(QStringLiteral("@b:example.org"), salt)};
    r.storeLayoutVersion = QStringLiteral("per-account-root/v1");
    r.secretStoreBackend = QStringLiteral("libsecret");
    r.secretStoreSecure = true;
    r.loginStage = QStringLiteral("authenticating");
    r.localSessionFailureReason = QStringLiteral("saved_session_without_store");
    r.keyBackupUsable = true;

    const QString out = renderReport(r);

    QVERIFY(out.contains(QLatin1String("0.6.4")));
    QVERIFY(out.contains(QLatin1String("rust")));
    QVERIFY(out.contains(QLatin1String("6.11.1")));
    QVERIFY(out.contains(QLatin1String("NixOS 25.11")));
    QVERIFY(out.contains(QLatin1String("count: 2")));
    QVERIFY(out.contains(QLatin1String("per-account-root/v1")));
    QVERIFY(out.contains(QLatin1String("libsecret")));
    QVERIFY(out.contains(QLatin1String("authenticating")));
    QVERIFY(out.contains(QLatin1String("saved_session_without_store")));
    QVERIFY(out.contains(QLatin1String("key_backup_usable: yes")));
    QVERIFY(out.contains(r.activeAccountHash));
}

void SessionDiagnosticsTest::reportContainsNoRawUserId()
{
    Report r;
    r.accountCount = 1;
    r.activeAccountHash =
        hashIdentifier(QStringLiteral("@mizerd:example.net"), newReportSalt());
    r.accountHashes = {r.activeAccountHash};
    r.localSessionFailureAccountHash = r.activeAccountHash;

    const QString out = renderReport(r);
    QVERIFY(!out.contains(QLatin1String("@mizerd")));
    QVERIFY(!out.contains(QLatin1String("mizerd")));
    QVERIFY(out.contains(r.activeAccountHash));
}

void SessionDiagnosticsTest::redactsFilesystemPaths()
{
    const QString posix = redactSensitive(QStringLiteral(
        "store unusable: /home/mizerd/.local/share/Lightning/mizerd_matrix.org/store"));
    QVERIFY2(!posix.contains(QLatin1String("mizerd")), qPrintable(posix));
    QVERIFY2(!posix.contains(QLatin1String("/home/")), qPrintable(posix));
    QVERIFY(posix.contains(QLatin1String("store unusable:")));

    const QString windows = redactSensitive(QStringLiteral(
        "cannot open C:\\Users\\mizerd\\AppData\\Local\\Lightning\\store"));
    QVERIFY2(!windows.contains(QLatin1String("mizerd")), qPrintable(windows));

    const QString kept = redactSensitive(QStringLiteral("state=connected/synced v6.11.1"));
    QCOMPARE(kept, QStringLiteral("state=connected/synced v6.11.1"));

    const QString url = redactSensitive(QStringLiteral(
        "connect failed: https://matrix.example.org/_matrix/client/versions"));
    QCOMPARE(url, QStringLiteral("connect failed: https://matrix.example.org/<path>"));
    const QString ws = redactSensitive(QStringLiteral("focus wss://sfu.example.net/rtc refused"));
    QCOMPARE(ws, QStringLiteral("focus wss://sfu.example.net/<path> refused"));
    const QString bare = redactSensitive(QStringLiteral("server https://matrix.example.org down"));
    QCOMPARE(bare, QStringLiteral("server https://matrix.example.org down"));
    QCOMPARE(redactSensitive(QStringLiteral("HTTPS://matrix.example.org/_matrix/x")),
             QStringLiteral("HTTPS://matrix.example.org/<path>"));
    const QString fileUrl = redactSensitive(QStringLiteral("opened file:///home/mizerd/store"));
    QVERIFY2(!fileUrl.contains(QLatin1String("mizerd")), qPrintable(fileUrl));
}

void SessionDiagnosticsTest::reportAlwaysStatesLocalStateBoundaries()
{
    const QString out = renderReport(Report{});

    QVERIFY2(out.contains(QLatin1String("[local state]")), qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("keyring: unknown")), qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("keyring_misses_inconclusive: no")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("media_cache: unknown")), qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("store_handles_live: 0")), qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("store_handles_retiring: 0")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("store_close_unconfirmed: 0")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("next_step: (none)")), qPrintable(out));
}

void SessionDiagnosticsTest::reportDistinguishesLockedKeyringFromAbsentCredential()
{
    Report locked;
    locked.secretStoreBackend = QStringLiteral("libsecret");
    locked.secretStoreSecure = true;
    locked.secretStoreState = QStringLiteral("locked_or_unavailable");
    locked.mediaCacheMode = QStringLiteral("notKeptKeyring");

    const QString lockedOut = renderReport(locked);
    QVERIFY2(lockedOut.contains(QLatin1String("keyring: locked_or_unavailable")),
             qPrintable(lockedOut));
    QVERIFY2(lockedOut.contains(QLatin1String("media_cache: notKeptKeyring")),
             qPrintable(lockedOut));
    QVERIFY2(lockedOut.contains(
                 QLatin1String("next_step: unlock the system keyring")),
             qPrintable(lockedOut));
    QVERIFY2(!lockedOut.contains(QLatin1String("media_cache: notKeptNewSignIn")),
             qPrintable(lockedOut));

    Report absentCredential;
    absentCredential.secretStoreBackend = QStringLiteral("libsecret");
    absentCredential.secretStoreSecure = true;
    absentCredential.secretStoreState = QStringLiteral("available");
    absentCredential.mediaCacheMode = QStringLiteral("notKeptNewSignIn");

    const QString absentOut = renderReport(absentCredential);
    QVERIFY2(absentOut.contains(QLatin1String("keyring: available")),
             qPrintable(absentOut));
    QVERIFY2(absentOut.contains(QLatin1String("media_cache: notKeptNewSignIn")),
             qPrintable(absentOut));
    QVERIFY2(!absentOut.contains(QLatin1String("keyring: locked_or_unavailable")),
             qPrintable(absentOut));
    QVERIFY2(!absentOut.contains(QLatin1String("unlock the system keyring")),
             qPrintable(absentOut));

    Report absentKey;
    absentKey.secretStoreBackend = QStringLiteral("libsecret");
    absentKey.secretStoreSecure = true;
    absentKey.secretStoreState = QStringLiteral("available");
    absentKey.mediaCacheMode = QStringLiteral("notKeptKeyring");

    const QString absentKeyOut = renderReport(absentKey);
    QVERIFY2(absentKeyOut.contains(QLatin1String("keyring: available")),
             qPrintable(absentKeyOut));
    QVERIFY2(absentKeyOut.contains(
                 QLatin1String("the keyring holds no usable media key")),
             qPrintable(absentKeyOut));
    QVERIFY2(!absentKeyOut.contains(QLatin1String("unlock the system keyring")),
             qPrintable(absentKeyOut));
}

void SessionDiagnosticsTest::reportCountsHeldAndUnconfirmedStores()
{
    Report r;
    r.storeHandlesLive = 2;
    r.storeHandlesRetiring = 1;
    r.storeCloseUnconfirmed = 1;

    const QString out = renderReport(r);
    QVERIFY2(out.contains(QLatin1String("store_handles_live: 2")), qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("store_handles_retiring: 1")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("store_close_unconfirmed: 1")),
             qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("store_handles_live: 0")),
             qPrintable(out));
}

void SessionDiagnosticsTest::reportShowsWaitingAndRefusedSends()
{
    const QString unread = renderReport(Report{});
    QVERIFY2(unread.contains(QLatin1String("[sending]\nsend_queue: unknown\n")),
             qPrintable(unread));

    Report r;
    r.sending = QJsonObject{
        {QStringLiteral("rooms_waiting"), 1},
        {QStringLiteral("items_waiting"), 3},
        {QStringLiteral("items_refused"), 1},
        {QStringLiteral("queues_disabled"), 0},
        {QStringLiteral("oldest_minutes"), 95},
        {QStringLiteral("refusals"),
         QJsonObject{{QStringLiteral("M_DUPLICATE_ANNOTATION"), 1}}},
    };
    const QString out = renderReport(r);
    QVERIFY2(out.contains(QLatin1String(
                 "[sending]\nrooms_waiting: 1\nitems_waiting: 3\n"
                 "items_refused: 1\nqueues_disabled: 0\noldest_minutes: 95\n"
                 "refusals: M_DUPLICATE_ANNOTATION (1)\n")),
             qPrintable(out));

    r.sending = QJsonObject{{QStringLiteral("rooms_waiting"), 0},
                            {QStringLiteral("oldest_minutes"), QJsonValue::Null}};
    const QString idle = renderReport(r);
    QVERIFY2(idle.contains(QLatin1String("oldest_minutes: (none)\nrefusals: (none)\n")),
             qPrintable(idle));
}

void SessionDiagnosticsTest::reportSeparatesAdoptedProfileFromPendingTrust()
{
    Report adopted;
    adopted.adoptedProfile = QStringLiteral("background");
    adopted.strictTrustEffective = QStringLiteral("off");
    adopted.strictTrustConfigured = QStringLiteral("on");

    const QString out = renderReport(adopted);
    QVERIFY2(out.contains(QLatin1String("adopted_profile: background")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_effective: off")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_configured: on")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("pending_settings: strict_trust")),
             qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("pending_settings: (none)")),
             qPrintable(out));

    Report settled;
    settled.adoptedProfile = QStringLiteral("foreground");
    settled.strictTrustEffective = QStringLiteral("on");
    settled.strictTrustConfigured = QStringLiteral("on");
    const QString settledOut = renderReport(settled);
    QVERIFY2(settledOut.contains(QLatin1String("adopted_profile: foreground")),
             qPrintable(settledOut));
    QVERIFY2(settledOut.contains(QLatin1String("pending_settings: (none)")),
             qPrintable(settledOut));

    const QString unknownOut = renderReport(Report{});
    QVERIFY2(unknownOut.contains(QLatin1String("adopted_profile: unknown")),
             qPrintable(unknownOut));
    QVERIFY2(unknownOut.contains(QLatin1String("pending_settings: unknown")),
             qPrintable(unknownOut));

    Report unsafe;
    unsafe.adoptedProfile = QStringLiteral(
        "background /home/alice/.local/share/Lightning @alice:example.org");
    const QString unsafeOut = renderReport(unsafe);
    QVERIFY2(!unsafeOut.contains(QLatin1String("alice")), qPrintable(unsafeOut));
    QVERIFY2(!unsafeOut.contains(QLatin1String("/home/")), qPrintable(unsafeOut));
    QVERIFY2(unsafeOut.contains(QLatin1String("adopted_profile: background")),
             qPrintable(unsafeOut));
}

void SessionDiagnosticsTest::capabilitiesNeedEveryKindOfEvidence()
{
    CapabilityEvidence e;
    e.id = QStringLiteral("threads");
    e.label = QStringLiteral("Threads");
    e.implemented = false;
    QCOMPARE(capabilityState(e), QStringLiteral("not-built"));

    e.implemented = true;
    e.enabled = false;
    QCOMPARE(capabilityState(e), QStringLiteral("disabled"));

    e.enabled = true;
    e.platformSupported = false;
    QCOMPARE(capabilityState(e), QStringLiteral("platform-blocked"));

    e.platformSupported = true;
    e.serverRequired = true;
    e.serverChecked = false;
    QCOMPARE(capabilityState(e), QStringLiteral("server-unchecked"));

    e.serverChecked = true;
    e.serverSupported = false;
    QCOMPARE(capabilityState(e), QStringLiteral("server-blocked"));

    e.serverSupported = true;
    e.verification = QStringLiteral("release-tested");
    QCOMPARE(capabilityState(e), QStringLiteral("available"));

    e.experimental = true;
    QCOMPARE(capabilityState(e), QStringLiteral("experimental"));

    e.experimental = false;
    e.verification = QStringLiteral("automated-only");
    QCOMPARE(capabilityState(e), QStringLiteral("unverified"));

    e.verification = QStringLiteral("not-tested");
    QCOMPARE(capabilityState(e), QStringLiteral("not-tested"));
}

void SessionDiagnosticsTest::threadsNeedMatrix14AndTheServerAnswer()
{
    QVERIFY(serverVersionAtLeast({QStringLiteral("v1.11")},
                                 QStringLiteral("v1.4")));
    QVERIFY(!serverVersionAtLeast({QStringLiteral("v1.3")},
                                  QStringLiteral("v1.4")));
    QVERIFY(!serverVersionAtLeast({}, QStringLiteral("v1.4")));

    const CapabilityServerEvidence oldThreads =
        capabilityServerEvidence(QStringLiteral("threads"),
                                 {QStringLiteral("v1.3")}, true);
    QVERIFY(oldThreads.required);
    QVERIFY(oldThreads.checked);
    QVERIFY(!oldThreads.supported);

    const CapabilityServerEvidence newThreads =
        capabilityServerEvidence(QStringLiteral("threads"),
                                 {QStringLiteral("v1.4")}, true);
    QVERIFY(newThreads.required);
    QVERIFY(newThreads.checked);
    QVERIFY(newThreads.supported);

    const CapabilityServerEvidence unansweredThreads =
        capabilityServerEvidence(QStringLiteral("threads"),
                                 {QStringLiteral("v1.4")}, false);
    QVERIFY(unansweredThreads.required);
    QVERIFY(!unansweredThreads.checked);
    QVERIFY(!unansweredThreads.supported);
}

void SessionDiagnosticsTest::pollsNeedNoServerFeature()
{
    const CapabilityServerEvidence polls =
        capabilityServerEvidence(QStringLiteral("polls"),
                                 {QStringLiteral("v1.3")}, true);
    QVERIFY(!polls.required);
    QVERIFY(!polls.checked);
    QVERIFY(!polls.supported);
}

void SessionDiagnosticsTest::callsAreNotBlockedByAnUnstableFeaturesFlag()
{
    const CapabilityServerEvidence calls =
        capabilityServerEvidence(QStringLiteral("calls"),
                                 {QStringLiteral("v1.4")}, true);
    QVERIFY(calls.required);
    QVERIFY(!calls.checked);
    QVERIFY(!calls.supported);
}

void SessionDiagnosticsTest::unCheckedServerEvidenceRendersAsNotChecked()
{
    CapabilityEvidence e;
    e.id = QStringLiteral("calls");
    e.label = QStringLiteral("Calls");
    e.implemented = true;
    e.enabled = true;
    e.serverRequired = true;
    e.serverChecked = false;
    e.verification = QStringLiteral("automated-only");
    QCOMPARE(capabilityState(e), QStringLiteral("server-unchecked"));
    const QString text = renderCapabilities({ e });
    QVERIFY(text.contains(QLatin1String("state: server-unchecked")));
    QVERIFY(text.contains(QLatin1String("server: not checked")));
    QVERIFY(!text.contains(QLatin1String("state: server-blocked")));
    QVERIFY(!text.contains(QLatin1String("server: blocked")));
}

void SessionDiagnosticsTest::theReportShowsCapabilitiesAsEvidenceNotOneLabel()
{
    Report r;
    r.appVersion = QStringLiteral("0.11.0");
    CapabilityEvidence built;
    built.id = QStringLiteral("threads");
    built.label = QStringLiteral("Threads");
    built.implemented = true;
    built.enabled = true;
    built.serverRequired = true;
    built.serverChecked = true;
    built.serverSupported = true;
    built.verification = QStringLiteral("automated-only");
    r.capabilities.append(built);

    CapabilityEvidence blocked;
    blocked.id = QStringLiteral("calls");
    blocked.label = QStringLiteral("Calls");
    blocked.implemented = true;
    blocked.enabled = true;
    blocked.serverRequired = true;
    blocked.serverChecked = true;
    blocked.serverSupported = false;
    blocked.verification = QStringLiteral("automated-only");
    r.capabilities.append(blocked);

    const QString text = renderReport(r);
    QVERIFY(text.contains(QLatin1String("[capabilities]")));
    QVERIFY(text.contains(QLatin1String(
        "No capability is called working from compiled code alone")));
    QVERIFY(text.contains(QLatin1String("Threads (threads)")));
    QVERIFY(text.contains(QLatin1String("state: unverified")));
    QVERIFY(text.contains(QLatin1String("state: server-blocked")));
    QVERIFY(text.contains(QLatin1String("implementation: yes")));
    QVERIFY(text.contains(QLatin1String("enablement: on")));
    QVERIFY(text.contains(QLatin1String("server: blocked")));
    QVERIFY(text.contains(QLatin1String("verification: automated-only")));
}

void SessionDiagnosticsTest::reportPendingReconnectSeparatesCapturedFromConfigured()
{
    Report toggled;
    toggled.adoptedProfile = QStringLiteral("foreground");
    toggled.strictTrustEffective = QStringLiteral("off");
    toggled.strictTrustConfigured = QStringLiteral("on");

    const QString out = renderReport(toggled);
    QVERIFY2(out.contains(QLatin1String("strict_trust_effective: off")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_configured: on")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_pending_reconnect: yes")),
             qPrintable(out));

    Report settled = toggled;
    settled.strictTrustEffective = QStringLiteral("on");
    const QString settledOut = renderReport(settled);
    QVERIFY2(settledOut.contains(QLatin1String("strict_trust_pending_reconnect: no")),
             qPrintable(settledOut));
}

void SessionDiagnosticsTest::reportLeavesTrustUnknownWithoutABuiltClient()
{
    Report noClient;
    noClient.adoptedProfile = QStringLiteral("foreground");
    noClient.strictTrustConfigured = QStringLiteral("on");

    const QString out = renderReport(noClient);
    QVERIFY2(out.contains(QLatin1String("strict_trust_effective: unknown")),
             qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("strict_trust_effective: off")),
             qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("strict_trust_effective: on")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_pending_reconnect: unknown")),
             qPrintable(out));
}

void SessionDiagnosticsTest::reportKeepsAdoptedBackgroundPolicyAndRedactsIdentifiers()
{
    Report adopted;
    adopted.adoptedProfile = QStringLiteral("background (adopted)");
    adopted.strictTrustEffective = QStringLiteral("on");
    adopted.strictTrustConfigured = QStringLiteral("on");
    adopted.localSessionFailureReason = QStringLiteral(
        "device SECRETDEVICE0123456789ABCDEF for @alice:example.org at "
        "/home/alice/store");

    const QString out = renderReport(adopted);
    QVERIFY2(out.contains(QLatin1String("adopted_profile: background (adopted)")),
             qPrintable(out));
    QVERIFY2(out.contains(QLatin1String("strict_trust_pending_reconnect: no")),
             qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("alice")), qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("SECRETDEVICE")), qPrintable(out));
    QVERIFY2(!out.contains(QLatin1String("/home/")), qPrintable(out));
}

void SessionDiagnosticsTest::applyHandleTrustPolicyMapsTheLoginOkSnapshot()
{
    Report foreground;
    applyHandleTrustPolicy(QJsonObject{
        {QStringLiteral("source"), QStringLiteral("foreground_setting")},
        {QStringLiteral("adopted"), false},
        {QStringLiteral("client_built"), true},
        {QStringLiteral("strict"), false},
        {QStringLiteral("configured_strict"), false},
    }, foreground);
    QCOMPARE(foreground.adoptedProfile, QStringLiteral("foreground"));
    QCOMPARE(foreground.strictTrustEffective, QStringLiteral("off"));
    foreground.strictTrustConfigured = QStringLiteral("on");
    const QString foregroundOut = renderReport(foreground);
    QVERIFY2(foregroundOut.contains(QLatin1String("strict_trust_effective: off")),
             qPrintable(foregroundOut));
    QVERIFY2(foregroundOut.contains(
                 QLatin1String("strict_trust_pending_reconnect: yes")),
             qPrintable(foregroundOut));

    Report adopted;
    applyHandleTrustPolicy(QJsonObject{
        {QStringLiteral("source"), QStringLiteral("background_profile")},
        {QStringLiteral("adopted"), true},
        {QStringLiteral("client_built"), true},
        {QStringLiteral("strict"), true},
        {QStringLiteral("configured_strict"), false},
    }, adopted);
    QCOMPARE(adopted.adoptedProfile, QStringLiteral("background (adopted)"));
    QCOMPARE(adopted.strictTrustEffective, QStringLiteral("on"));
    adopted.strictTrustConfigured = QStringLiteral("on");
    const QString adoptedOut = renderReport(adopted);
    QVERIFY2(adoptedOut.contains(QLatin1String("strict_trust_effective: on")),
             qPrintable(adoptedOut));
    QVERIFY2(adoptedOut.contains(
                 QLatin1String("strict_trust_pending_reconnect: no")),
             qPrintable(adoptedOut));

    Report untouched;
    applyHandleTrustPolicy(QJsonObject{}, untouched);
    QVERIFY2(untouched.adoptedProfile.isEmpty(), qPrintable(untouched.adoptedProfile));
    QVERIFY2(untouched.strictTrustEffective.isEmpty(),
             qPrintable(untouched.strictTrustEffective));
    QVERIFY2(untouched.strictTrustConfigured.isEmpty(),
             qPrintable(untouched.strictTrustConfigured));
    const QString untouchedOut = renderReport(untouched);
    QVERIFY2(untouchedOut.contains(QLatin1String("strict_trust_effective: unknown")),
             qPrintable(untouchedOut));

    Report notBuilt;
    applyHandleTrustPolicy(QJsonObject{
        {QStringLiteral("source"), QStringLiteral("foreground_setting")},
        {QStringLiteral("adopted"), false},
        {QStringLiteral("strict"), false},
        {QStringLiteral("configured_strict"), false},
    }, notBuilt);
    QVERIFY2(notBuilt.strictTrustEffective.isEmpty(),
             qPrintable(notBuilt.strictTrustEffective));
    const QString notBuiltOut = renderReport(notBuilt);
    QVERIFY2(notBuiltOut.contains(QLatin1String("strict_trust_effective: unknown")),
             qPrintable(notBuiltOut));
    QVERIFY2(!notBuiltOut.contains(QLatin1String("strict_trust_effective: off")),
             qPrintable(notBuiltOut));
}

QTEST_MAIN(SessionDiagnosticsTest)
#include "SessionDiagnosticsTest.moc"
