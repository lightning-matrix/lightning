#include "smoke/RustSdkSmokeTest.h"

#ifdef ENABLE_RUST_SDK_BACKEND

#include "matrix/MatrixClient.h"
#include "matrix/RoomInfo.h"
#include "matrix/RustSdkMatrixClient.h"
#include "matrix/RustSessionPolicy.h"
#include "matrix/TimelineEvent.h"
#include "smoke/RestoreRehearsalReport.h"
#include "storage/AppDataPaths.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>
#include <QTimer>

#include <cstdlib>
#include <functional>
#include <memory>

namespace {

QString envStr(const char *name)
{
    const char *v = std::getenv(name);
    return v ? QString::fromLocal8Bit(v) : QString();
}

void say(const QString &line)
{
    QTextStream out(stdout);
    out << "smoke: " << line << "\n";
    out.flush();
}

void warn(const QString &line)
{
    QTextStream err(stderr);
    err << "smoke: WARN " << line << "\n";
    err.flush();
}

QString sanitiseError(const QString &raw)
{
    QString clean = raw;
    clean.replace(QLatin1Char('\r'), QLatin1Char(' '));
    clean.replace(QLatin1Char('\n'), QLatin1Char(' '));
    if (clean.size() > 240)
        clean = clean.left(240) + QLatin1String("…");
    return clean;
}

const char *stateLabel(MatrixClient::ConnectionState s)
{
    switch (s) {
    case MatrixClient::Disconnected: return "disconnected";
    case MatrixClient::Connecting:   return "connecting";
    case MatrixClient::Syncing:      return "syncing";
    case MatrixClient::Error:        return "error";
    case MatrixClient::Offline:      return "offline";
    }
    return "?";
}

QString redactedDeviceId(const QString &deviceId)
{
    const QString id = deviceId.trimmed();
    if (id.isEmpty())
        return QStringLiteral("unknown");
    if (id.size() <= 8)
        return id;
    return id.left(4) + QLatin1String("...") + id.right(4);
}

struct StoredSessionMeta {
    bool exists = false;
    bool valid = false;
    QString homeserver;
    QString userId;
    QString deviceId;
};

StoredSessionMeta readStoredSessionMeta(const QString &path)
{
    StoredSessionMeta meta;
    QFile f(path);
    if (!f.exists())
        return meta;
    meta.exists = true;
    if (!f.open(QIODevice::ReadOnly))
        return meta;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject())
        return meta;
    const QJsonObject root = doc.object();
    const QJsonObject session = root.value(QStringLiteral("session")).toObject();
    meta.homeserver = root.value(QStringLiteral("homeserver")).toString();
    meta.userId = session.value(QStringLiteral("user_id")).toString();
    meta.deviceId = session.value(QStringLiteral("device_id")).toString();
    meta.valid = !meta.userId.isEmpty() && !meta.deviceId.isEmpty();
    return meta;
}

struct Counters {
    QString loginResult = QStringLiteral("n/a");
    QString syncResult  = QStringLiteral("n/a");
    QString restoreResult = QStringLiteral("n/a");
    QString sendResult  = QStringLiteral("n/a");
    QString sendReason;
    QString encryptedSendResult = QStringLiteral("n/a");
    QString encryptedSendReason;
    QString encryptedSendMarker;
    int roomCount = 0;
    int encryptedRoomCount = 0;
    int spaceCount = 0;
    int timelineEventCount = 0;
    int encryptedEventCount = 0;
    int decryptedEventCount = 0;
    int undecryptableCount = 0;
    int timelineEventsSinceExpect = 0;
    QString lastRoomsLine;
    bool initialSyncDone = false;
    bool sendActive = false;
    bool encryptedSendActive = false;
    bool finalised = false;

    QString expectText;
    bool    requireExpect = false;
    QString expectResult = QStringLiteral("n/a");
    int     expectWaitSeconds = 90;

    bool    waitingForExpect = false;
    bool    firstTimelineAfterExpect = false;
    int     encryptedEventsSinceExpect = 0;
    int     decryptedEventsSinceExpect = 0;
    int     undecryptableSinceExpect = 0;

    QString keyBackupResult = QStringLiteral("n/a");
    QString keyBackupReason;

    // Rehearsal-only outgoing steps.
    QString probeRoomId;
    QString probeEventId;
    QString threadMarker;
    QString attachmentMarker;
    QString attachmentBytes;
    quint64 threadOpId = 0;
    quint64 attachmentOpId = 0;
    bool threadSendActive = false;
    bool threadSent = false;
    bool attachmentSendActive = false;
    bool attachmentSent = false;
    bool backupSetupRequested = false;
    bool backupSetupDone = false;
    bool backupUploadWait = false;
    bool backupUploadActive = false;
    bool backupUploadDone = false;

    // Rehearsal-only observations on the recovering device.
    bool beforeRecoveryFixture = false;
    bool beforeRecoveryMarkerDecrypted = false;
    bool markerDecrypted = false;
    bool threadDecrypted = false;
    bool attachmentEventKey = false;
    bool attachmentMediaFetchStarted = false;
    bool attachmentMediaBytes = false;
    bool attachmentMediaSettled = false;
    RestoreRehearsalReport::Failure failure =
        RestoreRehearsalReport::Failure::None;
    bool recoveryAttempted = false;
    bool recoveryIdentityImported = false;
    bool recoveryBackupUsable = false;
    bool recoveryBackupExists = false;
    bool recoveryBackupExistsKnown = false;
    bool recoveryScanScheduled = false;
    bool supportsE2ee = false;
    bool cleanupRootRemoved = false;
    bool cleanupReleaseScheduled = false;
    bool cleanupRequested = false;
    bool cleanupAttempted = false;
    bool cleanupDeviceRevoked = false;
    bool cleanupStoreReleased = false;
    bool cleanupFinished = false;
    bool cleanupTimeoutScheduled = false;
};

constexpr const char *kRehearsalAttachmentBytes = "rehearsal-attachment-bytes";

RestoreRehearsalReport::Failure failureClass(const QString &name)
{
    if (name == QLatin1String("wrongKey")) return RestoreRehearsalReport::Failure::WrongKey;
    if (name == QLatin1String("missingBackup")) return RestoreRehearsalReport::Failure::MissingBackup;
    if (name == QLatin1String("unreachableServer")) return RestoreRehearsalReport::Failure::UnreachableServer;
    if (name == QLatin1String("partialSecretRecovery")) return RestoreRehearsalReport::Failure::PartialSecretRecovery;
    if (name == QLatin1String("interrupted")) return RestoreRehearsalReport::Failure::Interrupted;
    if (name == QLatin1String("expiredSession")) return RestoreRehearsalReport::Failure::ExpiredSession;
    return RestoreRehearsalReport::Failure::Unknown;
}

int exitCodeFor(const Counters &c)
{
    if (c.loginResult != QLatin1String("ok"))                       return 10;
    if (c.syncResult  != QLatin1String("ok"))                       return 11;
    if (c.roomCount   < 1)                                          return 12;
    const bool sendFinal = c.sendResult != QLatin1String("n/a");
    if (sendFinal
        && c.sendResult != QLatin1String("ok")
        && c.sendResult != QLatin1String("skipped")
        && c.sendResult != QLatin1String("blocked"))                return 13;
    if (c.requireExpect && c.expectResult != QLatin1String("seen")) return 14;
    const bool encFinal = c.encryptedSendResult != QLatin1String("n/a");
    if (encFinal
        && c.encryptedSendResult != QLatin1String("ok")
        && c.encryptedSendResult != QLatin1String("skipped"))       return 15;
    if (c.backupSetupRequested && !c.backupSetupDone)               return 16;
    if (c.backupUploadWait && !c.backupUploadDone)                  return 17;
    if (c.cleanupRequested && c.cleanupFinished
        && !c.cleanupDeviceRevoked)                                 return 18;
    if (c.threadSendActive || (c.threadOpId != 0 && !c.threadSent)) return 19;
    if (c.attachmentSendActive
        || (c.attachmentOpId != 0 && !c.attachmentSent))            return 20;
    return 0;
}

int rehearsalExitCode(const Counters &c, const QString &expectedFailure,
                      bool requireRecovery, bool requireThread,
                      bool requireAttachment, bool requireMedia)
{
    if (!expectedFailure.isEmpty()
        && (c.failure == RestoreRehearsalReport::Failure::None
            || c.failure != failureClass(expectedFailure)))
        return 21;
    if (requireRecovery && !c.markerDecrypted)   return 22;
    if (requireThread && !c.threadDecrypted)     return 23;
    if (requireAttachment && !c.attachmentEventKey) return 24;
    if (requireMedia && !c.attachmentMediaBytes) return 25;
    return exitCodeFor(c);
}

}

int runRustSdkSmokeTest(int argc, char *argv[])
{
    const QString homeserver     = envStr("LIGHTNING_TEST_HOMESERVER");
    const QString user           = envStr("LIGHTNING_TEST_USER");
    const QString password       = envStr("LIGHTNING_TEST_PASSWORD");
    const bool    persistentStore =
        envStr("LIGHTNING_TEST_PERSISTENT_STORE") == QLatin1String("1");
    const bool    doSend         = envStr("LIGHTNING_TEST_SEND") == QLatin1String("1");
    const QString explicitRoomId = envStr("LIGHTNING_TEST_ROOM_ID");
    const bool    doSendEncrypted =
        envStr("LIGHTNING_TEST_SEND_ENCRYPTED") == QLatin1String("1");
    const QString expectText     = envStr("LIGHTNING_TEST_EXPECT_TEXT");
    const bool    requireExpect  =
        envStr("LIGHTNING_TEST_REQUIRE_EXPECT") == QLatin1String("1");
    QString       recoveryKey    = envStr("LIGHTNING_TEST_RECOVERY_KEY");
    const QString recoveryKeyFile = envStr("LIGHTNING_TEST_RECOVERY_KEY_FILE");
    const QString recoveryKeyOut = envStr("LIGHTNING_TEST_RECOVERY_KEY_OUT");
    const QString recoveryPass   = envStr("LIGHTNING_TEST_RECOVERY_PASSPHRASE");
    const bool    enableBackup   = envStr("LIGHTNING_TEST_ENABLE_BACKUP") == QLatin1String("1");
    const bool    waitForBackup  = envStr("LIGHTNING_TEST_WAIT_BACKUP") == QLatin1String("1");
    const bool    sendThread     = envStr("LIGHTNING_TEST_SEND_THREAD") == QLatin1String("1");
    const bool    sendAttachment = envStr("LIGHTNING_TEST_SEND_ATTACHMENT") == QLatin1String("1");
    const QString expectThread   = envStr("LIGHTNING_TEST_EXPECT_THREAD");
    const QString expectAttachment = envStr("LIGHTNING_TEST_EXPECT_ATTACHMENT");
    const bool    expectMedia    = envStr("LIGHTNING_TEST_EXPECT_MEDIA") == QLatin1String("1");
    const bool    beforeRecovery = envStr("LIGHTNING_TEST_BEFORE_RECOVERY") == QLatin1String("1");
    const bool    cleanupRevokeSelf =
        envStr("LIGHTNING_TEST_CLEANUP_REVOKE_SELF") == QLatin1String("1");
    const bool    releaseStore   = envStr("LIGHTNING_TEST_RELEASE_STORE") == QLatin1String("1");
    const QString expectedFailure = envStr("LIGHTNING_TEST_EXPECT_FAILURE");
    const bool    requireRecovery = envStr("LIGHTNING_TEST_REQUIRE_RECOVERY") == QLatin1String("1");
    const bool    requireThread = envStr("LIGHTNING_TEST_REQUIRE_THREAD") == QLatin1String("1");
    const bool    requireAttachment =
        envStr("LIGHTNING_TEST_REQUIRE_ATTACHMENT") == QLatin1String("1");
    const bool    requireMedia = envStr("LIGHTNING_TEST_REQUIRE_MEDIA") == QLatin1String("1");
    int beforeRecoverySeconds = 8;
    {
        const QString raw = envStr("LIGHTNING_TEST_BEFORE_RECOVERY_SECONDS");
        if (!raw.isEmpty()) {
            bool ok = false;
            const int v = raw.toInt(&ok);
            if (ok && v > 0 && v <= 300) beforeRecoverySeconds = v;
        }
    }
    const bool rehearsalMode = !expectThread.isEmpty()
        || !expectAttachment.isEmpty() || beforeRecovery || cleanupRevokeSelf
        || enableBackup || !recoveryKeyOut.isEmpty();
    if (recoveryKey.isEmpty() && !recoveryKeyFile.isEmpty()) {
        QFile keyFile(recoveryKeyFile);
        if (keyFile.open(QIODevice::ReadOnly))
            recoveryKey = QString::fromUtf8(keyFile.readAll()).trimmed();
    }
    int           expectWaitSeconds = 90;
    {
        const QString raw = envStr("LIGHTNING_TEST_EXPECT_WAIT_SECONDS");
        if (!raw.isEmpty()) {
            bool ok = false;
            const int v = raw.toInt(&ok);
            if (ok && v > 0 && v <= 3600) expectWaitSeconds = v;
        }
    }

    if (homeserver.isEmpty() || user.isEmpty() || password.isEmpty()) {
        QTextStream(stderr) <<
            "lightning-matrix --rust-sdk-smoke-test: missing environment.\n"
            "Set LIGHTNING_TEST_HOMESERVER, LIGHTNING_TEST_USER, "
            "LIGHTNING_TEST_PASSWORD.\n"
            "Optional: LIGHTNING_TEST_SEND=1, LIGHTNING_TEST_ROOM_ID=<id>.\n"
            "See docs/build-and-test.md for details.\n";
        return 2;
    }

    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("matrix-client-smoke"));
    QCoreApplication::setApplicationVersion(QLatin1String(APP_VERSION));

    matrix::app_data::AccountIdentity requestedIdentity;
    if (!matrix::app_data::resolveAccountIdentity(
            homeserver, user, &requestedIdentity)) {
        QTextStream(stderr) <<
            "lightning-matrix --rust-sdk-smoke-test: invalid homeserver or user.\n";
        return 2;
    }
    const QString canonicalHomeserver = requestedIdentity.homeserver;
    const QString canonicalUserId = requestedIdentity.userId;

    std::unique_ptr<QTemporaryDir> tempStore;
    QString storePath;
    QString sessionPath;
    StoredSessionMeta storedSession;
    QString storeAccountMatch = QStringLiteral("unknown");
    bool restoreAvailable = false;

    if (persistentStore) {
        storePath = matrix::app_data::rustSdkStorePath(canonicalUserId);
        sessionPath = matrix::app_data::rustSdkSmokeSessionPath(canonicalUserId);
        if (storePath.isEmpty() || sessionPath.isEmpty()) {
            QTextStream(stderr) <<
                "lightning-matrix --rust-sdk-smoke-test: no app data root "
                "available for persistent Rust SDK store "
                "(neither $HOME nor $XDG_DATA_HOME is set).\n";
            return 2;
        }

        storedSession = readStoredSessionMeta(sessionPath);
        if (storedSession.exists && storedSession.valid) {
            matrix::app_data::AccountIdentity storedIdentity;
            const bool accountMatches =
                matrix::app_data::resolveAccountIdentity(
                    storedSession.homeserver, storedSession.userId,
                    &storedIdentity)
                && storedIdentity.userId == canonicalUserId
                && storedIdentity.homeserver == canonicalHomeserver;
            storeAccountMatch = accountMatches
                ? QStringLiteral("yes")
                : QStringLiteral("no");
            restoreAvailable = accountMatches;
        }
    } else {
        tempStore = std::make_unique<QTemporaryDir>(
            QDir::tempPath()
            + QStringLiteral("/lightning-rust-sdk-smoke-XXXXXX"));
        if (!tempStore->isValid()) {
            QTextStream(stderr) <<
                "lightning-matrix --rust-sdk-smoke-test: failed to create "
                "temporary Rust SDK store under "
                << QDir::tempPath() << ".\n";
            return 2;
        }
        storePath = tempStore->path()
            + QStringLiteral("/matrix-rust-sdk-store");
    }

    // No parent: destroyed explicitly before exec() returns, while tempStore is
    // still valid.
    auto client = std::make_unique<RustSdkMatrixClient>(nullptr, nullptr);
    if (persistentStore)
        client->setPersistentSessionFile(sessionPath);
    else
        client->setStorePathOverride(storePath);
    if (!expectThread.isEmpty())
        client->setThreadRepliesInLiveTimeline(true);

    say(QStringLiteral("store=%1")
            .arg(persistentStore
                 ? QStringLiteral("persistent")
                 : QStringLiteral("temporary")));
    say(QStringLiteral("store_path=%1")
            .arg(rehearsalMode ? QStringLiteral("redacted") : storePath));
    say(QStringLiteral("store_exists=%1")
            .arg(QFileInfo::exists(storePath)
                 ? QStringLiteral("yes")
                 : QStringLiteral("no")));
    say(QStringLiteral("store_account_match=%1").arg(storeAccountMatch));
    if (persistentStore && storedSession.exists && storedSession.valid) {
        say(QStringLiteral("device_id=%1")
                .arg(redactedDeviceId(storedSession.deviceId)));
    } else {
        say(QStringLiteral("device_id=unknown"));
    }
    say(QStringLiteral("supports_e2ee=%1")
            .arg(client->rustSupportsE2ee()
                 ? QStringLiteral("true")
                 : QStringLiteral("false")));

    Counters counters;
    counters.supportsE2ee = client->rustSupportsE2ee();
    counters.expectText = expectText;
    counters.requireExpect = requireExpect;
    counters.expectWaitSeconds = expectWaitSeconds;
    if (!expectText.isEmpty()) {
        counters.expectResult = QStringLiteral("not_seen");
        say(QStringLiteral("expect_text=configured require=%1")
                .arg(requireExpect
                     ? QStringLiteral("true")
                     : QStringLiteral("false")));
    }

    auto finalise = std::make_shared<std::function<void()>>();
    *finalise = [&]() {
        if (counters.finalised) return;
        if (cleanupRevokeSelf && !counters.cleanupFinished) {
            if (counters.cleanupAttempted)
                return;
            counters.cleanupAttempted = true;
            counters.cleanupRequested = true;
            if (!counters.cleanupTimeoutScheduled) {
                counters.cleanupTimeoutScheduled = true;
                QTimer::singleShot(15000, &app, [&]() {
                    if (counters.cleanupFinished) return;
                    counters.cleanupFinished = true;
                    counters.cleanupDeviceRevoked = false;
                    say(QStringLiteral("cleanup_device_revoked=no reason=timeout"));
                    (*finalise)();
                });
            }
            const QString ownDevice = client->currentDeviceId();
            if (ownDevice.isEmpty() || client->deleteDevices({ownDevice}) == 0) {
                counters.cleanupFinished = true;
                say(QStringLiteral("cleanup=failed reason=delete_not_started"));
                (*finalise)();
            }
            return;
        }
        if (cleanupRevokeSelf && counters.cleanupFinished
            && !counters.cleanupStoreReleased
            && !counters.cleanupReleaseScheduled) {
            counters.cleanupReleaseScheduled = true;
            QTimer::singleShot(0, &app, [&]() {
                if (client) {
                    client->stopSync();
                    client.reset();
                }
                counters.cleanupStoreReleased = true;
                if (tempStore) {
                    const QString root = tempStore->path();
                    tempStore.reset();
                    counters.cleanupRootRemoved = !QFileInfo::exists(root);
                } else {
                    QDir(storePath).removeRecursively();
                    if (!sessionPath.isEmpty())
                        QFile::remove(sessionPath);
                    counters.cleanupRootRemoved = !QFileInfo::exists(storePath)
                        && (sessionPath.isEmpty()
                            || !QFileInfo::exists(sessionPath));
                }
                (*finalise)();
            });
            return;
        }
        counters.finalised = true;
        const QString sendSummary = counters.sendReason.isEmpty()
            ? counters.sendResult
            : QStringLiteral("%1(%2)").arg(counters.sendResult, counters.sendReason);
        const QString encSendSummary = counters.encryptedSendReason.isEmpty()
            ? counters.encryptedSendResult
            : QStringLiteral("%1(%2)").arg(counters.encryptedSendResult,
                                           counters.encryptedSendReason);
        const QString kbSummary = counters.keyBackupReason.isEmpty()
            ? counters.keyBackupResult
            : QStringLiteral("%1(%2)").arg(counters.keyBackupResult,
                                           counters.keyBackupReason);
        say(QStringLiteral(
                "summary restore=%1 login=%2 sync=%3 rooms=%4 encrypted_rooms=%5 "
                "spaces=%6 timeline_events=%7 encrypted_events=%8 "
                "decrypted_events=%9 undecryptable=%10 send=%11 "
                "encrypted_send=%12 expect_text=%13 key_backup=%14 "
                "timeline_events_since_expect=%20 "
                "encrypted_events_since_expect=%15 "
                "decrypted_events_since_expect=%16 "
                "undecryptable_since_expect=%17 "
                "first_timeline_after_expect=%18 "
                "supports_e2ee=%19")
                .arg(counters.restoreResult, counters.loginResult)
                .arg(counters.syncResult)
                .arg(counters.roomCount)
                .arg(counters.encryptedRoomCount)
                .arg(counters.spaceCount)
                .arg(counters.timelineEventCount)
                .arg(counters.encryptedEventCount)
                .arg(counters.decryptedEventCount)
                .arg(counters.undecryptableCount)
                .arg(sendSummary)
                .arg(encSendSummary)
                .arg(counters.expectResult, kbSummary)
                .arg(counters.encryptedEventsSinceExpect)
                .arg(counters.decryptedEventsSinceExpect)
                .arg(counters.undecryptableSinceExpect)
                .arg(counters.firstTimelineAfterExpect
                     ? QStringLiteral("yes")
                     : QStringLiteral("no"),
                     (client ? client->rustSupportsE2ee()
                             : counters.supportsE2ee)
                     ? QStringLiteral("true")
                     : QStringLiteral("false"))
                .arg(counters.timelineEventsSinceExpect));
        if (counters.failure == RestoreRehearsalReport::Failure::None) {
            const auto observed = RestoreRehearsalReport::classifyRecoveryOutcome(
                counters.keyBackupResult, counters.recoveryIdentityImported,
                counters.recoveryBackupUsable,
                counters.recoveryBackupExistsKnown,
                counters.recoveryBackupExists);
            if (observed != RestoreRehearsalReport::Failure::Unknown) {
                counters.failure = observed;
            } else if (!expectedFailure.isEmpty()) {
                counters.failure = failureClass(expectedFailure);
            } else if (counters.keyBackupResult == QLatin1String("failed")
                       || counters.keyBackupResult
                              == QLatin1String("ok_no_backup")
                       || counters.keyBackupResult
                              == QLatin1String("nothing_restored")) {
                counters.failure = RestoreRehearsalReport::Failure::Unknown;
            }
        }
        if (!expectThread.isEmpty() || !expectAttachment.isEmpty()
            || beforeRecovery || cleanupRevokeSelf) {
            RestoreRehearsalReport report;
            report.setBeforeRecovery(counters.beforeRecoveryFixture,
                                     counters.beforeRecoveryMarkerDecrypted);
            report.setRecoveryOutcome(
                counters.recoveryBackupUsable,
                counters.recoveryIdentityImported,
                counters.markerDecrypted, counters.threadDecrypted,
                counters.attachmentEventKey, counters.attachmentMediaBytes);
            report.setFailure(counters.failure);
            report.setCleanup(counters.cleanupAttempted,
                              counters.cleanupDeviceRevoked,
                              counters.cleanupStoreReleased,
                              counters.cleanupRootRemoved);
            say(report.evidenceLine());
        }
        QCoreApplication::exit(rehearsalExitCode(
            counters, expectedFailure, requireRecovery,
            requireThread, requireAttachment, requireMedia));
    };

    auto postSendFinalise = std::make_shared<std::function<void()>>();
    *postSendFinalise = [&, finalise]() {
        if (counters.finalised) return;
        if (expectMedia && counters.attachmentEventKey
            && counters.attachmentMediaFetchStarted
            && !counters.attachmentMediaSettled)
            return;
        if (counters.expectText.isEmpty()
            || counters.expectResult == QLatin1String("seen")) {
            (*finalise)();
            return;
        }
        if (counters.waitingForExpect) return;
        counters.waitingForExpect = true;
        counters.timelineEventsSinceExpect = 0;
        counters.encryptedEventsSinceExpect = 0;
        counters.decryptedEventsSinceExpect = 0;
        counters.undecryptableSinceExpect = 0;
        counters.firstTimelineAfterExpect = false;
        say(QStringLiteral("expect_text=waiting timeout_s=%1")
                .arg(counters.expectWaitSeconds));

        auto heartbeat = std::make_shared<QTimer>();
        heartbeat->setInterval(30 * 1000);
        heartbeat->setSingleShot(false);
        auto startTs = QDateTime::currentSecsSinceEpoch();
        QObject::connect(heartbeat.get(), &QTimer::timeout, &app,
                         [&, heartbeat, startTs]() {
            if (!counters.waitingForExpect) {
                heartbeat->stop();
                return;
            }
            const qint64 elapsed = QDateTime::currentSecsSinceEpoch() - startTs;
            say(QStringLiteral(
                    "sync=alive elapsed_s=%1 "
                    "timeline_events_since_expect=%2 "
                    "encrypted_events_since_expect=%3 "
                    "decrypted_events_since_expect=%4 "
                    "undecryptable_since_expect=%5")
                    .arg(elapsed)
                    .arg(counters.timelineEventsSinceExpect)
                    .arg(counters.encryptedEventsSinceExpect)
                    .arg(counters.decryptedEventsSinceExpect)
                    .arg(counters.undecryptableSinceExpect));
        });
        heartbeat->start();

        QTimer::singleShot(counters.expectWaitSeconds * 1000, &app,
                           [&, finalise, heartbeat]() {
            heartbeat->stop();
            if (!counters.waitingForExpect) return;
            counters.waitingForExpect = false;
            if (counters.expectResult != QLatin1String("seen")) {
                counters.expectResult = QStringLiteral("not_seen");
                say(QStringLiteral(
                    "expect_text=not_seen reason=timeout"));
            }
            (*finalise)();
        });
    };

    int totalBudgetSec = 60;
    if (!expectText.isEmpty()) {
        totalBudgetSec = qMax(totalBudgetSec, expectWaitSeconds + 30);
        if (!recoveryKey.isEmpty())
            totalBudgetSec = qMax(totalBudgetSec, expectWaitSeconds + 60);
    }
    totalBudgetSec = qBound(1, totalBudgetSec, 3660);
    say(QStringLiteral("budget timeout_s=%1").arg(totalBudgetSec));
    QTimer::singleShot(totalBudgetSec * 1000, &app,
                       [totalBudgetSec, finalise]() {
        say(QStringLiteral("budget=exhausted timeout_s=%1")
                .arg(totalBudgetSec));
        (*finalise)();
    });

    enum class AuthAttempt { None, Restore, Login };
    AuthAttempt authAttempt = AuthAttempt::None;
    bool resetRetried = false;

    auto startPasswordLogin = std::make_shared<std::function<void()>>();
    *startPasswordLogin = [&]() {
        authAttempt = AuthAttempt::Login;
        client->login(canonicalHomeserver, canonicalUserId, password);
    };

    auto resetStoreAndRetry = std::make_shared<std::function<void(const QString &)>>();
    *resetStoreAndRetry = [&, finalise, startPasswordLogin](const QString &reason) {
        resetRetried = true;
        if (authAttempt == AuthAttempt::Restore) {
            counters.restoreResult = QStringLiteral("failed");
            say(QStringLiteral("restore=failed reason=%1").arg(sanitiseError(reason)));
        }
        say(QStringLiteral("store_reset=account_device_mismatch"));
        if (!client->resetRustStore()) {
            counters.loginResult = QStringLiteral("failed");
            say(QStringLiteral("login=failed reason=%1")
                    .arg(QStringLiteral("failed_to_reset_rust_sdk_store")));
            (*finalise)();
            return;
        }
        if (!sessionPath.isEmpty())
            QFile::remove(sessionPath);
        say(QStringLiteral("store_exists=no"));
        (*startPasswordLogin)();
    };

    QObject::connect(client.get(), &MatrixClient::loginSucceeded,
                     &app, [&, finalise](const QString &) {
        if (authAttempt == AuthAttempt::Restore) {
            counters.restoreResult = QStringLiteral("ok");
            say(QStringLiteral("restore=ok"));
        }
        counters.loginResult = QStringLiteral("ok");
        say(QStringLiteral("login=ok"));
        say(QStringLiteral("device_id=%1")
                .arg(redactedDeviceId(client->currentDeviceId())));
        client->startSync();
        QTimer::singleShot(30000, &app, [&, finalise]() {
            if (!counters.initialSyncDone) {
                warn(QStringLiteral("initial sync did not complete within 30s"));
                counters.syncResult = QStringLiteral("timeout");
                (*finalise)();
            }
        });
    });

    QObject::connect(client.get(), &MatrixClient::loginFailed,
                     &app, [&, finalise](const QString &reason) {
        if (persistentStore && !resetRetried
            && matrix::rust_session::isStoreOwnershipMismatch(reason)) {
            (*resetStoreAndRetry)(reason);
            return;
        }
        if (authAttempt == AuthAttempt::Restore) {
            counters.restoreResult = QStringLiteral("failed");
            say(QStringLiteral("restore=failed reason=%1").arg(sanitiseError(reason)));
        }
        counters.loginResult = QStringLiteral("failed");
        say(QStringLiteral("login=failed reason=%1").arg(sanitiseError(reason)));
        (*finalise)();
    });

    QObject::connect(client.get(), &MatrixClient::connectionStateChanged,
                     &app, [](MatrixClient::ConnectionState s) {
        say(QStringLiteral("state=%1").arg(QLatin1String(stateLabel(s))));
    });

    auto attemptSend = std::make_shared<std::function<void()>>();
    *attemptSend = [&, postSendFinalise]() {
        const auto rooms = client->rooms();
        QString target = explicitRoomId;
        const RoomInfo *targetRoom = nullptr;
        bool explicitTarget = !target.isEmpty();
        if (explicitTarget) {
            for (const auto &r : rooms) {
                if (r.id == target) {
                    targetRoom = &r;
                    break;
                }
            }
            if (!targetRoom) {
                counters.sendResult = QStringLiteral("blocked");
                counters.sendReason = QStringLiteral("target_not_in_synced_rooms");
                say(QStringLiteral(
                    "send=blocked reason=target_not_in_synced_rooms"));
                (*postSendFinalise)();
                return;
            }
        } else {
            for (const auto &r : rooms) {
                if (r.isSpace || r.encrypted) continue;
                target = r.id;
                targetRoom = &r;
                break;
            }
            if (!targetRoom) {
                counters.sendResult = QStringLiteral("skipped");
                counters.sendReason = QStringLiteral("no_unencrypted_room");
                say(QStringLiteral(
                    "send=skipped reason=no_unencrypted_room"));
                (*postSendFinalise)();
                return;
            }
        }
        if (targetRoom->isSpace) {
            counters.sendResult = QStringLiteral("blocked");
            counters.sendReason = QStringLiteral("target_is_space");
            say(QStringLiteral("send=blocked reason=target_is_space"));
            (*postSendFinalise)();
            return;
        }
        if (targetRoom->encrypted) {
            counters.sendResult = QStringLiteral("blocked");
            counters.sendReason = QStringLiteral("encrypted_room_e2ee_disabled");
            say(QStringLiteral(
                "send=blocked reason=encrypted_room_e2ee_disabled"));
            (*postSendFinalise)();
            return;
        }
        counters.sendActive = true;
        const QString body = QStringLiteral("Lightning smoke-test %1")
            .arg(QDateTime::currentSecsSinceEpoch());
        say(QStringLiteral("send=start room=%1").arg(target));
        client->sendTextMessage(target, body);
        QTimer::singleShot(15000, &app, [&, postSendFinalise]() {
            if (counters.sendActive) {
                warn(QStringLiteral("send did not confirm within 15s"));
                counters.sendResult = QStringLiteral("timeout");
                counters.sendActive = false;
                (*postSendFinalise)();
            }
        });
    };

    auto attemptEncryptedProbe = std::make_shared<std::function<void()>>();
    *attemptEncryptedProbe = [&, postSendFinalise]() {
        const auto rooms = client->rooms();
        QString target = explicitRoomId;
        const RoomInfo *targetRoom = nullptr;
        if (!target.isEmpty()) {
            for (const auto &r : rooms) {
                if (r.id == target) { targetRoom = &r; break; }
            }
            if (!targetRoom || !targetRoom->encrypted || targetRoom->isSpace) {
                counters.encryptedSendResult = QStringLiteral("skipped");
                counters.encryptedSendReason = QStringLiteral("target_not_encrypted_room");
                say(QStringLiteral(
                    "encrypted_send=skipped reason=target_not_encrypted_room"));
                (*postSendFinalise)();
                return;
            }
        } else {
            for (const auto &r : rooms) {
                if (r.isSpace || !r.encrypted) continue;
                target = r.id;
                targetRoom = &r;
                break;
            }
            if (!targetRoom) {
                counters.encryptedSendResult = QStringLiteral("skipped");
                counters.encryptedSendReason = QStringLiteral("no_encrypted_room");
                say(QStringLiteral(
                    "encrypted_send=skipped reason=no_encrypted_room"));
                (*postSendFinalise)();
                return;
            }
        }
        counters.encryptedSendActive = true;
        counters.encryptedSendMarker = QStringLiteral("SMK-%1")
            .arg(QDateTime::currentSecsSinceEpoch());
        const QString body = QStringLiteral(
            "Lightning encrypted-send probe %1")
            .arg(counters.encryptedSendMarker);
        say(QStringLiteral("encrypted_send=start room=%1 marker=%2")
                .arg(target, counters.encryptedSendMarker));
        client->probeEncryptedSend(target, body, counters.encryptedSendMarker);
        QTimer::singleShot(30000, &app, [&, postSendFinalise]() {
            if (counters.encryptedSendActive) {
                warn(QStringLiteral(
                    "encrypted-send probe did not confirm within 30s"));
                counters.encryptedSendResult = QStringLiteral("timeout");
                counters.encryptedSendActive = false;
                (*postSendFinalise)();
            }
        });
    };

    auto sendsDone = std::make_shared<std::function<void()>>();
    auto requestUpload = std::make_shared<std::function<void()>>();
    auto startSends = std::make_shared<std::function<void()>>();
    *sendsDone = [&, postSendFinalise, requestUpload]() {
        if (counters.encryptedSendActive || counters.threadSendActive
            || counters.attachmentSendActive) {
            return;
        }
        if (counters.backupUploadActive)
            return;
        if (waitForBackup && !counters.backupUploadDone
            && counters.backupSetupDone) {
            (*requestUpload)();
            return;
        }
        (*postSendFinalise)();
    };
    *requestUpload = [&, sendsDone]() {
        if (counters.backupUploadActive) return;
        counters.backupUploadActive = true;
        counters.backupUploadWait = true;
        say(QStringLiteral("backup_upload=waiting"));
        client->requestBackupProgress();
        auto elapsed = std::make_shared<int>(0);
        auto poll = std::make_shared<QTimer>();
        poll->setInterval(3000);
        QObject::connect(poll.get(), &QTimer::timeout, &app, [&, poll, elapsed, sendsDone]() {
            if (!counters.backupUploadActive) { poll->stop(); return; }
            *elapsed += 3;
            if (*elapsed >= 120) {
                counters.backupUploadActive = false;
                poll->stop();
                say(QStringLiteral("backup_upload=timeout"));
                (*sendsDone)();
                return;
            }
            client->requestBackupProgress();
        });
        poll->start();
    };

    auto observeEvent = std::make_shared<std::function<void(const TimelineEvent &)>>();
    *observeEvent = [&](const TimelineEvent &ev) {
        if (!counters.expectText.isEmpty()
            && ev.isDecrypted && !ev.undecryptable
            && !ev.body.isEmpty()
            && ev.body.contains(counters.expectText)) {
            counters.markerDecrypted = true;
            if (counters.expectResult != QLatin1String("seen")) {
                counters.expectResult = QStringLiteral("seen");
                say(QStringLiteral("expect_text=seen"));
                const bool mediaPending = expectMedia
                    && counters.attachmentEventKey
                    && counters.attachmentMediaFetchStarted
                    && !counters.attachmentMediaSettled;
                if (counters.waitingForExpect && !mediaPending) {
                    counters.waitingForExpect = false;
                    (*finalise)();
                }
            }
        }
        if (!expectThread.isEmpty() && ev.isDecrypted && !ev.undecryptable
            && !ev.threadRootId.isEmpty() && ev.body.contains(expectThread)) {
            if (!counters.threadDecrypted)
                say(QStringLiteral("expect_thread=seen"));
            counters.threadDecrypted = true;
        }
        if (!expectAttachment.isEmpty() && ev.isDecrypted && !ev.undecryptable
            && !ev.mediaKey.isEmpty()
            && (ev.mediaFilename.contains(expectAttachment)
                || ev.body.contains(expectAttachment))) {
            if (!counters.attachmentEventKey)
                say(QStringLiteral("expect_attachment=event_key_recovered"));
            counters.attachmentEventKey = true;
            if (client && expectMedia
                && !counters.attachmentMediaFetchStarted) {
                counters.attachmentMediaFetchStarted = true;
                client->fetchMedia(ev.mediaKey, 0);
            }
        }
        if (counters.attachmentSendActive
            && !counters.attachmentMarker.isEmpty()
            && (ev.mediaFilename.contains(counters.attachmentMarker)
                || ev.body.contains(counters.attachmentMarker))) {
            if (ev.status == TimelineEvent::Sent) {
                counters.attachmentSendActive = false;
                counters.attachmentSent = true;
                say(QStringLiteral("attachment_send=sent"));
                (*sendsDone)();
            } else if (ev.status == TimelineEvent::Failed) {
                counters.attachmentSendActive = false;
                counters.attachmentSent = false;
                say(QStringLiteral("attachment_send=failed status"));
                (*sendsDone)();
            }
        }
    };
    auto scanTimeline = std::make_shared<std::function<void()>>();
    *scanTimeline = [&, observeEvent]() {
        if (!client) return;
        const auto rooms = client->rooms();
        for (const auto &room : rooms) {
            const auto events = client->timeline(room.id);
            for (const auto &ev : events)
                (*observeEvent)(ev);
        }
    };

    auto startFollowUps = std::make_shared<std::function<void()>>();
    *startFollowUps = [&, sendsDone]() {
        if (sendThread && !counters.probeEventId.isEmpty()) {
            counters.threadMarker = QStringLiteral("TRD-%1")
                .arg(QDateTime::currentSecsSinceEpoch());
            const QString body = QStringLiteral(
                "Lightning rehearsal thread %1").arg(counters.threadMarker);
            counters.threadSendActive = true;
            counters.threadOpId = client->sendThreadTextAcked(
                counters.probeRoomId, counters.probeEventId, body);
            if (counters.threadOpId == 0) {
                counters.threadSendActive = false;
                say(QStringLiteral("thread_send=failed reason=refused"));
            } else {
                say(QStringLiteral("thread_send=start marker=%1")
                        .arg(counters.threadMarker));
            }
        }
        if (sendAttachment) {
            counters.attachmentMarker = QStringLiteral("ATT-%1")
                .arg(QDateTime::currentSecsSinceEpoch());
            counters.attachmentBytes =
                QString::fromLatin1(kRehearsalAttachmentBytes);
            const QString filename = counters.attachmentMarker
                + QStringLiteral(".txt");
            counters.attachmentSendActive = true;
            counters.attachmentOpId = client->sendAttachmentBytesToRoom(
                counters.probeRoomId,
                counters.attachmentBytes.toUtf8(), filename,
                QStringLiteral("text/plain"), QString(), 0, 0);
            if (counters.attachmentOpId == 0) {
                counters.attachmentSendActive = false;
                say(QStringLiteral("attachment_send=failed reason=refused"));
            } else {
                say(QStringLiteral("attachment_send=start marker=%1")
                        .arg(counters.attachmentMarker));
            }
        }
        (*sendsDone)();
    };

    QObject::connect(client.get(),
                     &RustSdkMatrixClient::encryptedSendProbeResult, &app,
                     [&, sendsDone, startFollowUps](const QString &roomId,
                                   const QString &marker,
                                   bool ok,
                                   const QString &serverEventId,
                                   const QString &message) {
        if (!counters.encryptedSendActive) return;
        counters.encryptedSendActive = false;
        if (marker != counters.encryptedSendMarker) return;
        if (ok) {
            counters.encryptedSendResult = QStringLiteral("ok");
            counters.probeRoomId = roomId;
            counters.probeEventId = serverEventId;
            say(QStringLiteral(
                    "encrypted_send=ok marker=%1 event_id=%2")
                    .arg(marker, serverEventId));
            (*startFollowUps)();
        } else {
            counters.encryptedSendResult = QStringLiteral("failed");
            counters.encryptedSendReason = sanitiseError(message);
            say(QStringLiteral(
                    "encrypted_send=failed marker=%1 reason=%2")
                    .arg(marker, counters.encryptedSendReason));
            (*sendsDone)();
        }
    });

    QObject::connect(client.get(), &MatrixClient::roomSendFinished, &app,
                     [&, sendsDone](quint64 opId, const QString &,
                                    bool ok, const QString &category) {
        if (counters.threadOpId == 0 || opId != counters.threadOpId) return;
        counters.threadSendActive = false;
        counters.threadSent = ok;
        say(QStringLiteral("thread_send=%1%2")
                .arg(ok ? QStringLiteral("ok") : QStringLiteral("failed"),
                     ok || category.isEmpty()
                         ? QString()
                         : QStringLiteral(" category=%1").arg(category)));
        (*sendsDone)();
    });

    QObject::connect(client.get(), &MatrixClient::attachmentQueueFinished,
                     &app, [&, sendsDone](quint64 opId, const QString &,
                                          bool ok, const QString &category,
                                          bool accepted,
                                          const QString &transactionId) {
        if (counters.attachmentOpId == 0 || opId != counters.attachmentOpId)
            return;
        if (accepted) {
            counters.attachmentSendActive = true;
            counters.attachmentSent = false;
            say(QStringLiteral("attachment_send=accepted txn=%1")
                    .arg(transactionId));
            return;
        }
        counters.attachmentSendActive = false;
        counters.attachmentSent = ok;
        say(QStringLiteral("attachment_send=%1%2")
                .arg(ok ? QStringLiteral("ok") : QStringLiteral("failed"),
                     ok || category.isEmpty()
                         ? QString()
                         : QStringLiteral(" category=%1").arg(category)));
        (*sendsDone)();
    });

    QObject::connect(client.get(), &MatrixClient::backupActionFinished,
                     &app, [&, startSends, finalise](
                               quint64, const QString &action, bool ok,
                               const QString &key, const QString &category,
                               const QString &) {
        if (action != QLatin1String("enable")) return;
        counters.backupSetupDone = ok;
        if (!ok) {
            say(QStringLiteral("backup_setup=failed category=%1")
                    .arg(category.isEmpty() ? QStringLiteral("unknown")
                                            : category));
            (*finalise)();
            return;
        }
        if (!recoveryKeyOut.isEmpty() && !key.isEmpty()) {
            QFile out(recoveryKeyOut);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                out.setPermissions(QFileDevice::ReadOwner
                                   | QFileDevice::WriteOwner);
                out.write(key.toUtf8());
                out.write("\n");
                out.close();
                say(QStringLiteral("recovery_key_written=yes length=%1")
                        .arg(key.size()));
            } else {
                say(QStringLiteral("recovery_key_written=no"));
            }
        } else {
            say(QStringLiteral("recovery_key_written=no"));
        }
        say(QStringLiteral("backup_setup=ok"));
        QTimer::singleShot(1500, &app, [startSends]() { (*startSends)(); });
    });

    QObject::connect(client.get(), &MatrixClient::backupProgress, &app,
                     [&, sendsDone](const QString &, const QString &uploadState,
                                    qint64 backedUp, qint64 total,
                                    quint64, bool countsObserved) {
        if (!counters.backupUploadActive) return;
        say(QStringLiteral(
                "backup_upload state=%1 backed_up=%2 total=%3 observed=%4")
                .arg(uploadState).arg(backedUp).arg(total)
                .arg(countsObserved ? QStringLiteral("yes")
                                    : QStringLiteral("no")));
        const bool complete = uploadState == QLatin1String("done")
            || (countsObserved && total > 0 && backedUp >= total);
        if (!complete) return;
        counters.backupUploadActive = false;
        counters.backupUploadDone = true;
        say(QStringLiteral("backup_upload=done"));
        (*sendsDone)();
    });

    QObject::connect(client.get(), &MatrixClient::mediaReady, &app,
                     [&](quint64, const QString &, int, const QByteArray &bytes,
                         const QString &, const QString &) {
        if (!expectMedia) return;
        const QByteArray expectedBytes = counters.attachmentBytes.isEmpty()
            ? QByteArray(kRehearsalAttachmentBytes)
            : counters.attachmentBytes.toUtf8();
        counters.attachmentMediaBytes = bytes == expectedBytes;
        say(QStringLiteral("expect_media=bytes_%1")
                .arg(counters.attachmentMediaBytes
                         ? QStringLiteral("available")
                         : QStringLiteral("mismatch")));
        if (counters.attachmentMediaFetchStarted) {
            counters.attachmentMediaSettled = true;
            (*postSendFinalise)();
        }
    });

    QObject::connect(client.get(), &MatrixClient::mediaFailed, &app,
                     [&](quint64, const QString &, int, const QString &) {
        if (!expectMedia) return;
        counters.attachmentMediaBytes = false;
        say(QStringLiteral("expect_media=bytes_unavailable"));
        if (counters.attachmentMediaFetchStarted) {
            counters.attachmentMediaSettled = true;
            (*postSendFinalise)();
        }
    });

    QObject::connect(client.get(), &MatrixClient::deviceDeleteFinished, &app,
                     [&](quint64, bool ok, const QString &category) {
        if (!counters.cleanupAttempted) return;
        counters.cleanupFinished = true;
        counters.cleanupDeviceRevoked = ok;
        say(QStringLiteral("cleanup_device_revoked=%1%2")
                .arg(ok ? QStringLiteral("yes") : QStringLiteral("no"),
                     ok || category.isEmpty()
                         ? QString()
                         : QStringLiteral(" category=%1").arg(category)));
        (*finalise)();
    });

    QObject::connect(client.get(), &MatrixClient::uiaRequired, &app,
                     [&, password](quint64 opId, bool hasPassword,
                                   bool wrongPassword, const QStringList &) {
        if (!counters.cleanupAttempted) return;
        if (!hasPassword || wrongPassword) {
            counters.cleanupFinished = true;
            counters.cleanupDeviceRevoked = false;
            say(QStringLiteral("cleanup_device_revoked=no"));
            (*finalise)();
            return;
        }
        client->uiaSubmitPassword(opId, password);
    });

    QObject::connect(client.get(),
                     &RustSdkMatrixClient::keyBackupResult, &app,
                     [&, scanTimeline, postSendFinalise](
                         const QString &state, const QString &message) {
        int crossSigned = -1;
        int backupEnabled = -1;
        int backupExists = -1;
        if (RestoreRehearsalReport::parseReconcileFlags(
                state, &crossSigned, &backupEnabled, &backupExists)) {
            if (crossSigned == 1)
                counters.recoveryIdentityImported = true;
            if (backupEnabled >= 0) {
                counters.recoveryBackupUsable = backupEnabled == 1;
            }
            if (backupExists >= 0) {
                counters.recoveryBackupExists = backupExists == 1;
                counters.recoveryBackupExistsKnown = true;
            }
            say(QStringLiteral("key_backup_reconcile cross=%1 backup_enabled=%2 "
                               "backup_exists=%3")
                    .arg(crossSigned).arg(backupEnabled).arg(backupExists));
            return;
        }
        if (state == QLatin1String("attempted"))
            counters.recoveryAttempted = true;
        if (state == QLatin1String("ok")) {
            counters.recoveryBackupUsable = true;
        } else if (state == QLatin1String("ok_no_backup")) {
            counters.recoveryBackupUsable = false;
            counters.recoveryIdentityImported = true;
        } else if (state == QLatin1String("nothing_restored")) {
            counters.recoveryBackupUsable = false;
            counters.recoveryIdentityImported = false;
        }
        counters.keyBackupResult = state;
        if (state == QLatin1String("failed") && !message.isEmpty())
            counters.keyBackupReason = sanitiseError(message);
        say(QStringLiteral("key_backup=%1%2")
                .arg(state,
                     (state == QLatin1String("failed") && !message.isEmpty())
                         ? QStringLiteral(" reason=%1")
                               .arg(sanitiseError(message))
                         : QString()));
        const bool terminal = state == QLatin1String("ok")
            || state == QLatin1String("ok_no_backup")
            || state == QLatin1String("nothing_restored")
            || state == QLatin1String("failed");
        if (!terminal || !counters.recoveryAttempted
            || counters.recoveryScanScheduled)
            return;
        counters.recoveryScanScheduled = true;
        QTimer::singleShot(1500, &app, [&, scanTimeline, postSendFinalise]() {
            (*scanTimeline)();
            (*postSendFinalise)();
        });
    });

    QObject::connect(client.get(), &RustSdkMatrixClient::roomKeysApplied,
                     &app, [&, scanTimeline](const QString &, int) {
        (*scanTimeline)();
    });

    *startSends = [&, postSendFinalise, attemptSend, attemptEncryptedProbe]() {
        if (doSendEncrypted) (*attemptEncryptedProbe)();
        else if (doSend)     (*attemptSend)();
        else                 (*postSendFinalise)();
    };

    QObject::connect(client.get(), &MatrixClient::initialSyncDoneChanged,
                     &app, [&, postSendFinalise, startSends, recoveryKey,
                            recoveryPass, persistentStore]() {
        if (!client->initialSyncDone()) return;
        counters.initialSyncDone = true;
        counters.syncResult = QStringLiteral("ok");
        say(QStringLiteral("initial_sync=done"));
        // The focused view is the room whose backup keys the SDK downloads.
        if (!explicitRoomId.isEmpty()
            && (!expectText.isEmpty() || !expectThread.isEmpty()
                || !expectAttachment.isEmpty() || beforeRecovery
                || sendThread || sendAttachment)) {
            client->openRoomTimeline(explicitRoomId);
        }

        if (!recoveryKey.isEmpty()) {
            if (!persistentStore) {
                counters.keyBackupResult = QStringLiteral("failed");
                counters.keyBackupReason =
                    QStringLiteral("persistent_store_required");
                say(QStringLiteral(
                    "key_backup=failed reason=persistent_store_required"));
            } else {
                auto beginRecovery = std::make_shared<std::function<void()>>();
                *beginRecovery = [&]() {
                    counters.beforeRecoveryFixture =
                        counters.encryptedEventCount > 0
                        || counters.undecryptableCount > 0;
                    counters.beforeRecoveryMarkerDecrypted =
                        counters.expectResult == QLatin1String("seen");
                    if (beforeRecovery) {
                        say(QStringLiteral(
                                "before_recovery fixture=%1 marker_decrypted=%2 "
                                "encrypted_events=%3 decrypted_events=%4 "
                                "undecryptable=%5")
                                .arg(counters.beforeRecoveryFixture
                                         ? QStringLiteral("yes")
                                         : QStringLiteral("no"),
                                     counters.beforeRecoveryMarkerDecrypted
                                         ? QStringLiteral("yes")
                                         : QStringLiteral("no"))
                                .arg(counters.encryptedEventCount)
                                .arg(counters.decryptedEventCount)
                                .arg(counters.undecryptableCount));
                    }
                    counters.keyBackupResult = QStringLiteral("attempted");
                    counters.recoveryAttempted = true;
                    client->recoverFromBackup(recoveryKey);
                };
                if (beforeRecovery) {
                    QTimer::singleShot(beforeRecoverySeconds * 1000, &app,
                                       [beginRecovery]() { (*beginRecovery)(); });
                } else {
                    (*beginRecovery)();
                }
            }
        } else if (enableBackup) {
            counters.backupSetupRequested = true;
            say(QStringLiteral("backup_setup=start"));
            client->backupAction(QStringLiteral("enable"));
        } else if (!recoveryPass.isEmpty()) {
            counters.keyBackupResult = QStringLiteral("failed");
            counters.keyBackupReason =
                QStringLiteral("passphrase_not_supported");
            say(QStringLiteral(
                "key_backup=failed reason=passphrase_not_supported"));
        } else {
            counters.keyBackupResult = QStringLiteral("not_configured");
        }

        if (!recoveryKey.isEmpty() || enableBackup)
            return;
        QTimer::singleShot(2000, &app, [&, startSends]() {
            (*startSends)();
        });
    });

    QObject::connect(client.get(), &MatrixClient::roomsChanged,
                     &app, [&]() {
        const auto rooms = client->rooms();
        int joined = 0, encrypted = 0, spaces = 0;
        for (const auto &room : rooms) {
            if (room.isSpace) { ++spaces; continue; }
            ++joined;
            if (room.encrypted) ++encrypted;
        }
        counters.roomCount = joined;
        counters.encryptedRoomCount = encrypted;
        counters.spaceCount = spaces;
        const QString line = QStringLiteral(
                "rooms joined=%1 encrypted=%2 spaces=%3")
                .arg(joined).arg(encrypted).arg(spaces);
        if (line != counters.lastRoomsLine) {
            counters.lastRoomsLine = line;
            say(line);
        }
    });

    QObject::connect(client.get(), &MatrixClient::eventAppended,
                     &app, [&, observeEvent](const QString &,
                                             const TimelineEvent &ev) {
        ++counters.timelineEventCount;
        if (ev.isEncrypted)   ++counters.encryptedEventCount;
        if (ev.isDecrypted)   ++counters.decryptedEventCount;
        if (ev.undecryptable) ++counters.undecryptableCount;

        if (counters.waitingForExpect) {
            ++counters.timelineEventsSinceExpect;
            if (!counters.firstTimelineAfterExpect) {
                counters.firstTimelineAfterExpect = true;
                say(QStringLiteral("first_timeline_after_expect=yes"));
            }
            if (ev.isEncrypted)   ++counters.encryptedEventsSinceExpect;
            if (ev.isDecrypted)   ++counters.decryptedEventsSinceExpect;
            if (ev.undecryptable) ++counters.undecryptableSinceExpect;
        }

        (*observeEvent)(ev);
    });

    QObject::connect(client.get(), &MatrixClient::eventReplaced,
                     &app, [&, postSendFinalise, observeEvent](
                              const QString &, const QString &,
                              const TimelineEvent &ev) {
        (*observeEvent)(ev);
        if (!counters.sendActive) return;
        if (ev.status == TimelineEvent::Sent) {
            counters.sendResult = QStringLiteral("ok");
            counters.sendActive = false;
            say(QStringLiteral("send=ok"));
            (*postSendFinalise)();
        }
    });

    QObject::connect(client.get(), &MatrixClient::eventStatusChanged,
                     &app, [&, postSendFinalise](
                               const QString &roomId, const QString &eventId,
                               TimelineEvent::Status s) {
        if (client && counters.attachmentSendActive
            && !counters.attachmentMarker.isEmpty()
            && (s == TimelineEvent::Sent
                || s == TimelineEvent::Failed)) {
            for (const auto &ev : client->timeline(roomId)) {
                if (ev.eventId != eventId
                    || !(ev.mediaFilename.contains(counters.attachmentMarker)
                         || ev.body.contains(counters.attachmentMarker)))
                    continue;
                counters.attachmentSendActive = false;
                counters.attachmentSent = s == TimelineEvent::Sent;
                say(QStringLiteral("attachment_send=%1 status")
                        .arg(counters.attachmentSent
                                 ? QStringLiteral("sent")
                                 : QStringLiteral("failed")));
                (*sendsDone)();
                break;
            }
        }
        if (!counters.sendActive) return;
        if (s == TimelineEvent::Sent) {
            counters.sendResult = QStringLiteral("ok");
            counters.sendActive = false;
            say(QStringLiteral("send=ok"));
            (*postSendFinalise)();
        } else if (s == TimelineEvent::Failed) {
            counters.sendResult = QStringLiteral("failed");
            counters.sendActive = false;
            say(QStringLiteral("send=failed"));
            (*postSendFinalise)();
        }
    });

    QObject::connect(client.get(), &MatrixClient::errorOccurred,
                     &app, [](const QString &err) {
        warn(sanitiseError(err));
    });

    say(QStringLiteral("start homeserver=%1").arg(canonicalHomeserver));
    QTimer::singleShot(0, &app, [&, startPasswordLogin]() {
        if (persistentStore && restoreAvailable) {
            authAttempt = AuthAttempt::Restore;
            counters.restoreResult = QStringLiteral("attempted");
            say(QStringLiteral("restore=attempted"));
            if (!client->restoreSessionFromFile(
                    canonicalHomeserver, canonicalUserId)) {
                counters.restoreResult = QStringLiteral("failed");
                say(QStringLiteral("restore=failed reason=%1")
                        .arg(QStringLiteral("restore_start_failed")));
                (*startPasswordLogin)();
            }
            return;
        }

        counters.restoreResult = persistentStore
            ? QStringLiteral("not_available")
            : QStringLiteral("skipped");
        say(QStringLiteral("restore=%1").arg(counters.restoreResult));
        (*startPasswordLogin)();
    });

    const int rc = QCoreApplication::exec();

    // Leak the Rust handle at exit. matrix-sdk's deadpool-sqlite async drop
    // needs a live Tokio runtime, and run_async's per-call current_thread
    // runtime is gone by the time the client is destroyed, so dropping it here
    // panics with "there is no reactor running". The process is exiting, so
    // stop sync and let the OS reclaim everything. The GUI still calls
    // mx_rust_destroy normally.
    if (client) {
        client->stopSync();
        QThread::msleep(300);
        if (releaseStore) {
            say(QStringLiteral("store_release=destroying"));
            client.reset();
            say(QStringLiteral("shutdown=store_released"));
        } else {
            say(QStringLiteral("shutdown=leaked_for_process_exit"));
            (void)client.release();
        }
    } else {
        say(QStringLiteral("shutdown=store_released"));
    }

    say(QStringLiteral("state=disconnected"));
    return rc;
}

#endif
