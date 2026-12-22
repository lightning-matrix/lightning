#pragma once

#include <QList>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace matrix::app_diagnostics {

// Short pseudonym for correlating an account within one report. `salt` must
// be random per report: an unsalted hash of a Matrix ID is reversible by
// hashing candidates. Empty input yields an empty string.
QString hashIdentifier(const QString &value, const QByteArray &salt);

QByteArray newReportSalt();

QString redactSensitive(const QString &input);

// One capability, with the evidence that produced its label. A compiled-in
// feature is never "available" without enablement, platform, server and
// verification evidence.
struct CapabilityEvidence {
    QString id;
    QString label;
    bool implemented = false;
    bool enabled = false;
    bool experimental = false;
    bool platformSupported = true;
    bool serverRequired = false;
    bool serverChecked = false;
    bool serverSupported = false;
    // "release-tested", "automated-only" or "not-tested".
    QString verification;
};

QString capabilityState(const CapabilityEvidence &evidence);
QString renderCapabilities(const QList<CapabilityEvidence> &capabilities);

// Server requirements come from the protocol, never from a compiled feature or
// an unrelated unstable-features flag. An unanswered homeserver is "not checked".
struct CapabilityServerEvidence {
    bool required = false;
    bool checked = false;
    bool supported = false;
};

bool serverVersionAtLeast(const QStringList &versions, const QString &spec);
CapabilityServerEvidence capabilityServerEvidence(const QString &id,
                                                   const QStringList &versions,
                                                   bool homeserverAnswered);

struct Report {
    QString appVersion;
    QString qtVersion;
    QString backendName;
    QString rustSdkVersion;
    QString buildType;

    QString osProduct;
    QString kernelVersion;
    QString desktopSession;
    QString sessionType;

    QString secretStoreBackend;
    bool secretStoreSecure = false;
    QString secretStoreState;
    bool secretStoreMissesInconclusive = false;
    QString mediaCacheMode;
    int storeHandlesLive = 0;
    int storeHandlesRetiring = 0;
    int storeCloseUnconfirmed = 0;

    // mx_rust_send_queue_stats(); empty when the queue could not be read.
    QJsonObject sending;

    int accountCount = 0;
    QStringList accountHashes;
    QString activeAccountHash;
    QString storeLayoutVersion;

    QString connectionStatus;
    QString syncMode;
    QString loginStage;
    bool initialSyncDone = false;

    QString localSessionFailureReason;
    QString localSessionFailureAccountHash;

    QString adoptedProfile;
    QString strictTrustEffective;
    QString strictTrustConfigured;

    QString sessionTrustState;
    QString verificationState;
    QString cryptoStatusSummary;
    bool crossSigningAvailable = false;
    bool keyBackupUsable = false;

    QList<CapabilityEvidence> capabilities;
};

// Safe per-handle trust_snapshot from a login_ok. Empty until a client is
// built: its effective policy is unknown then, never strict-off.
void applyHandleTrustPolicy(const QJsonObject &policy, Report &report);

QString renderReport(const Report &report);

}
