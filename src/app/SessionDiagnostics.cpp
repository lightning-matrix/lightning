#include "app/SessionDiagnostics.h"

#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QRegularExpression>

namespace matrix::app_diagnostics {
namespace {

constexpr QLatin1String kRedacted{"<redacted>"};

const QRegularExpression &credentialAssignment()
{
    static const QRegularExpression re(
        QStringLiteral(
            R"((\baccess[_-]?token|\brefresh[_-]?token|\bauth[_-]?token|\bbearer)"
            R"(|\bpassword|\bpassphrase|\brecovery[_-]?key|\bsecret[_-]?storage)"
            R"(|\bsecret|\bsession[_-]?key|\broom[_-]?key|\bprivate[_-]?key)"
            R"(|\bapi[_-]?key)(\s*["']?\s*[:=]\s*["']?)([^\s"',;}]+))"),
        QRegularExpression::CaseInsensitiveOption);
    return re;
}

const QRegularExpression &tokenPrefix()
{
    static const QRegularExpression re(
        QStringLiteral(R"((?i)\b(?:syt|mda|mdt)_[A-Za-z0-9_.=+/-]+)"));
    return re;
}

const QRegularExpression &recoveryKeyGroups()
{
    static const QRegularExpression re(
        QStringLiteral(R"(\b(?:[A-Za-z0-9]{4}\s+){7,}[A-Za-z0-9]{4}\b)"));
    return re;
}

const QRegularExpression &matrixUserId()
{
    static const QRegularExpression re(
        QStringLiteral(R"(@[^\s:@"']+:[A-Za-z0-9.-]+(?::\d+)?)"));
    return re;
}

const QRegularExpression &longOpaqueRun()
{
    static const QRegularExpression re(
        QStringLiteral(R"([A-Za-z0-9+/=_-]{24,})"));
    return re;
}

bool looksLikeIdentifier(const QString &run)
{
    for (const QChar ch : run) {
        if (!((ch >= QLatin1Char('a') && ch <= QLatin1Char('z'))
              || ch == QLatin1Char('_'))) {
            return false;
        }
    }
    return true;
}

QString redactLongOpaqueRuns(const QString &input)
{
    QString out;
    out.reserve(input.size());
    qsizetype cursor = 0;
    auto it = longOpaqueRun().globalMatch(input);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += input.mid(cursor, m.capturedStart() - cursor);
        out += looksLikeIdentifier(m.captured()) ? m.captured()
                                                 : QString(kRedacted);
        cursor = m.capturedEnd();
    }
    out += input.mid(cursor);
    return out;
}

QString line(const QString &key, const QString &value)
{
    return key + QLatin1String(": ")
        + (value.isEmpty() ? QStringLiteral("(none)") : value)
        + QLatin1Char('\n');
}

QString line(const QString &key, bool value)
{
    return line(key, value ? QStringLiteral("yes") : QStringLiteral("no"));
}

QString line(const QString &key, int value)
{
    return line(key, QString::number(value));
}

QString knownOrUnknown(const QString &value)
{
    return value.isEmpty() ? QStringLiteral("unknown") : value;
}

QString pendingSettings(const Report &report)
{
    if (report.strictTrustEffective.isEmpty()
        || report.strictTrustConfigured.isEmpty())
        return QStringLiteral("unknown");
    if (report.strictTrustEffective != report.strictTrustConfigured)
        return QStringLiteral("strict_trust");
    return {};
}

QString pendingReconnect(const Report &report)
{
    if (report.strictTrustEffective.isEmpty()
        || report.strictTrustConfigured.isEmpty())
        return QStringLiteral("unknown");
    return report.strictTrustEffective != report.strictTrustConfigured
        ? QStringLiteral("yes")
        : QStringLiteral("no");
}

}

QByteArray newReportSalt()
{
    QByteArray salt(32, Qt::Uninitialized);
    QRandomGenerator::system()->generate(salt.begin(), salt.end());
    return salt;
}

QString hashIdentifier(const QString &value, const QByteArray &salt)
{
    const QString trimmed = value.trimmed();
    if (trimmed.isEmpty())
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(salt);
    hash.addData(trimmed.toUtf8());
    return QString::fromLatin1(hash.result().toHex().left(16));
}

// Filesystem paths (a store path contains the Matrix localpart). The
// long-opaque-run rule cannot see them, since it excludes '.' and '/'.
const QRegularExpression &filesystemPath()
{
    static const QRegularExpression re(QStringLiteral(
        "(?:(?<![A-Za-z0-9:])(?<!:/)/(?:[^\\s/\"']+/)+[^\\s/\"']*)"
        "|(?:\\b[A-Za-z]:\\\\[^\\s\"']+)"));
    return re;
}

const QRegularExpression &urlPath()
{
    static const QRegularExpression re(
        QStringLiteral("\\b([a-z][a-z0-9+.-]*://[^\\s/\"']+)/[^\\s\"']*"),
        QRegularExpression::CaseInsensitiveOption);
    return re;
}

QString redactSensitive(const QString &input)
{
    QString out = input;
    out.replace(urlPath(), QStringLiteral("\\1/<path>"));
    out.replace(filesystemPath(), QStringLiteral("<path>"));
    out.replace(credentialAssignment(), QStringLiteral("\\1\\2") + kRedacted);
    out.replace(tokenPrefix(), kRedacted);
    out.replace(recoveryKeyGroups(), kRedacted);
    out.replace(matrixUserId(), QStringLiteral("@<redacted>"));
    return redactLongOpaqueRuns(out);
}

QString capabilityState(const CapabilityEvidence &e)
{
    if (!e.implemented)
        return QStringLiteral("not-built");
    if (!e.enabled)
        return QStringLiteral("disabled");
    if (!e.platformSupported)
        return QStringLiteral("platform-blocked");
    if (e.serverRequired) {
        if (!e.serverChecked)
            return QStringLiteral("server-unchecked");
        if (!e.serverSupported)
            return QStringLiteral("server-blocked");
    }
    if (e.experimental)
        return QStringLiteral("experimental");
    if (e.verification == QLatin1String("release-tested"))
        return QStringLiteral("available");
    if (e.verification == QLatin1String("automated-only"))
        return QStringLiteral("unverified");
    return QStringLiteral("not-tested");
}

bool serverVersionAtLeast(const QStringList &versions, const QString &spec)
{
    if (!spec.startsWith(QLatin1Char('v')))
        return false;
    const QStringList want = spec.mid(1).split(QLatin1Char('.'));
    if (want.size() < 2)
        return false;
    for (const QString &version : versions) {
        if (!version.startsWith(QLatin1Char('v')))
            continue;
        const QStringList have = version.mid(1).split(QLatin1Char('.'));
        if (have.size() < 2)
            continue;
        if (have.at(0).toInt() > want.at(0).toInt()
            || (have.at(0).toInt() == want.at(0).toInt()
                && have.at(1).toInt() >= want.at(1).toInt()))
            return true;
    }
    return false;
}

CapabilityServerEvidence capabilityServerEvidence(const QString &id,
                                                  const QStringList &versions,
                                                  bool homeserverAnswered)
{
    CapabilityServerEvidence evidence;
    if (id == QLatin1String("threads")) {
        evidence.required = true;
        evidence.checked = homeserverAnswered;
        evidence.supported = homeserverAnswered
            && serverVersionAtLeast(versions, QStringLiteral("v1.4"));
    } else if (id == QLatin1String("calls")) {
        evidence.required = true;
        // MatrixRTC is discovered from rtc_foci, not from unstable_features.
        evidence.checked = false;
    }
    return evidence;
}

QString renderCapabilities(const QList<CapabilityEvidence> &capabilities)
{
    QString out = QLatin1String(
        "No capability is called working from compiled code alone; every "
        "row names its evidence.\n");
    if (capabilities.isEmpty()) {
        out += QLatin1String("(none reported by this build)\n");
        return out;
    }
    for (const CapabilityEvidence &e : capabilities) {
        out += QStringLiteral("\n%1 (%2)\n").arg(e.label, e.id);
        out += QStringLiteral("  state: %1\n").arg(capabilityState(e));
        out += QStringLiteral("  implementation: %1\n")
                   .arg(e.implemented ? QStringLiteral("yes")
                                      : QStringLiteral("no"));
        out += QStringLiteral("  enablement: %1\n")
                   .arg(e.enabled ? QStringLiteral("on") : QStringLiteral("off"));
        out += QStringLiteral("  platform: %1\n")
                   .arg(e.platformSupported ? QStringLiteral("supported")
                                            : QStringLiteral("not supported"));
        QString server = QStringLiteral("not required");
        if (e.serverRequired) {
            server = !e.serverChecked ? QStringLiteral("not checked")
                     : e.serverSupported ? QStringLiteral("supported")
                                         : QStringLiteral("blocked");
        }
        out += QStringLiteral("  server: %1\n").arg(server);
        out += QStringLiteral("  verification: %1\n")
                   .arg(e.verification.isEmpty() ? QStringLiteral("not-tested")
                                                 : e.verification);
    }
    return out;
}

void applyHandleTrustPolicy(const QJsonObject &policy, Report &report)
{
    if (policy.isEmpty())
        return;
    QString profile =
        policy.value(QStringLiteral("source")).toString()
                == QLatin1String("background_profile")
            ? QStringLiteral("background")
            : QStringLiteral("foreground");
    if (policy.value(QStringLiteral("adopted")).toBool())
        profile += QStringLiteral(" (adopted)");
    report.adoptedProfile = profile;
    report.strictTrustConfigured =
        policy.value(QStringLiteral("configured_strict")).toBool()
            ? QStringLiteral("on")
            : QStringLiteral("off");
    report.strictTrustEffective =
        policy.value(QStringLiteral("client_built")).toBool()
            ? (policy.value(QStringLiteral("strict")).toBool()
                   ? QStringLiteral("on")
                   : QStringLiteral("off"))
            : QString();
}

QString renderReport(const Report &report)
{
    QString out;
    out += QLatin1String("Lightning support diagnostics\n");
    out += QLatin1String("(sanitized: no tokens, keys, message content, room "
                         "identifiers, or file paths)\n\n");

    out += QLatin1String("[application]\n");
    out += line(QStringLiteral("lightning_version"), report.appVersion);
    out += line(QStringLiteral("build_type"), report.buildType);
    out += line(QStringLiteral("backend"), report.backendName);
    out += line(QStringLiteral("qt_version"), report.qtVersion);
    out += line(QStringLiteral("rust_sdk"), report.rustSdkVersion);

    out += QLatin1String("\n[environment]\n");
    out += line(QStringLiteral("os"), report.osProduct);
    out += line(QStringLiteral("kernel"), report.kernelVersion);
    out += line(QStringLiteral("desktop"), report.desktopSession);
    out += line(QStringLiteral("session_type"), report.sessionType);

    out += QLatin1String("\n[accounts]\n");
    out += line(QStringLiteral("count"), report.accountCount);
    out += line(QStringLiteral("active"), report.activeAccountHash);
    for (int i = 0; i < report.accountHashes.size(); ++i) {
        out += line(QStringLiteral("account_%1").arg(i),
                    report.accountHashes.at(i));
    }
    out += line(QStringLiteral("store_layout"), report.storeLayoutVersion);
    out += line(QStringLiteral("secret_store"), report.secretStoreBackend);
    out += line(QStringLiteral("secret_store_secure"),
                report.secretStoreSecure);

    out += QLatin1String("\n[session]\n");
    out += line(QStringLiteral("connection"), report.connectionStatus);
    out += line(QStringLiteral("sync_mode"), report.syncMode);
    out += line(QStringLiteral("login_stage"), report.loginStage);
    out += line(QStringLiteral("initial_sync_done"), report.initialSyncDone);
    out += line(QStringLiteral("local_session_failure"),
                report.localSessionFailureReason);
    out += line(QStringLiteral("local_session_failure_account"),
                report.localSessionFailureAccountHash);

    out += QLatin1String("\n[client profile]\n");
    out += line(QStringLiteral("adopted_profile"),
                knownOrUnknown(report.adoptedProfile));
    out += line(QStringLiteral("strict_trust_effective"),
                knownOrUnknown(report.strictTrustEffective));
    out += line(QStringLiteral("strict_trust_configured"),
                knownOrUnknown(report.strictTrustConfigured));
    out += line(QStringLiteral("pending_settings"), pendingSettings(report));
    out += line(QStringLiteral("strict_trust_pending_reconnect"),
                pendingReconnect(report));

    QString nextStep;
    if (report.secretStoreState == QLatin1String("locked_or_unavailable")) {
        nextStep = QStringLiteral("unlock the system keyring, then retry "
                                  "the sign-in");
    } else if (report.mediaCacheMode == QLatin1String("notKeptKeyring")) {
        nextStep = QStringLiteral("the keyring holds no usable media key; "
                                  "check its write access, then restart "
                                  "Lightning");
    } else if (report.mediaCacheMode == QLatin1String("notKeptStore")) {
        nextStep = QStringLiteral("clear stored media in Settings, then "
                                  "restart Lightning");
    } else if (report.mediaCacheMode == QLatin1String("notKeptNewSignIn")) {
        nextStep = QStringLiteral("restart Lightning; media from this "
                                  "session is not kept");
    }
    out += QLatin1String("\n[local state]\n");
    out += line(QStringLiteral("keyring"),
                report.secretStoreState.isEmpty()
                    ? QStringLiteral("unknown")
                    : report.secretStoreState);
    out += line(QStringLiteral("keyring_misses_inconclusive"),
                report.secretStoreMissesInconclusive);
    out += line(QStringLiteral("media_cache"),
                report.mediaCacheMode.isEmpty()
                    ? QStringLiteral("unknown")
                    : report.mediaCacheMode);
    out += line(QStringLiteral("store_handles_live"),
                report.storeHandlesLive);
    out += line(QStringLiteral("store_handles_retiring"),
                report.storeHandlesRetiring);
    out += line(QStringLiteral("store_close_unconfirmed"),
                report.storeCloseUnconfirmed);
    out += line(QStringLiteral("next_step"), nextStep);

    out += QLatin1String("\n[sending]\n");
    if (report.sending.isEmpty()) {
        out += line(QStringLiteral("send_queue"), QStringLiteral("unknown"));
    } else {
        for (const char *key : {"rooms_waiting", "items_waiting",
                                "items_refused", "queues_disabled"}) {
            out += line(QString::fromLatin1(key),
                        report.sending.value(QLatin1String(key)).toInt());
        }
        const QJsonValue oldest =
            report.sending.value(QStringLiteral("oldest_minutes"));
        out += line(QStringLiteral("oldest_minutes"),
                    oldest.isDouble()
                        ? QString::number(qint64(oldest.toDouble()))
                        : QString());
        QStringList refusals;
        const QJsonObject classes =
            report.sending.value(QStringLiteral("refusals")).toObject();
        for (auto it = classes.begin(); it != classes.end(); ++it) {
            refusals.append(
                QStringLiteral("%1 (%2)").arg(it.key()).arg(it.value().toInt()));
        }
        out += line(QStringLiteral("refusals"),
                    refusals.join(QStringLiteral(", ")));
    }

    out += QLatin1String("\n[encryption]\n");
    out += line(QStringLiteral("session_trust"), report.sessionTrustState);
    out += line(QStringLiteral("verification_state"),
                report.verificationState);
    out += line(QStringLiteral("cross_signing_available"),
                report.crossSigningAvailable);
    out += line(QStringLiteral("key_backup_usable"), report.keyBackupUsable);
    out += line(QStringLiteral("crypto_status"), report.cryptoStatusSummary);

    out += QLatin1String("\n[capabilities]\n");
    out += renderCapabilities(report.capabilities);

    return redactSensitive(out);
}

}
