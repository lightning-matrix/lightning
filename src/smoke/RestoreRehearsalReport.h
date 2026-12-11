#pragma once

#include <QString>
#include <QStringList>

// Sanitised result contract for the disposable fresh-device restore
// rehearsal. Inputs are observations only; no room content, key material,
// token, store path or SDK error text can reach the emitted line.
class RestoreRehearsalReport
{
public:
    enum class Failure {
        None,
        WrongKey,
        MissingBackup,
        UnreachableServer,
        PartialSecretRecovery,
        Interrupted,
        ExpiredSession,
        Unknown,
    };

    void setBeforeRecovery(bool fixturePresent, bool markerDecrypted)
    {
        m_beforeFixture = fixturePresent;
        m_beforeMarkerDecrypted = markerDecrypted;
    }
    void setRecoveryOutcome(bool backupUsable, bool identityImported,
                            bool markerDecrypted, bool threadDecrypted,
                            bool attachmentEventKey, bool attachmentMediaBytes)
    {
        m_backupUsable = backupUsable;
        m_identityImported = identityImported;
        m_markerDecrypted = markerDecrypted;
        m_threadDecrypted = threadDecrypted;
        m_attachmentEventKey = attachmentEventKey;
        m_attachmentMediaBytes = attachmentMediaBytes;
    }
    void setCleanup(bool attempted, bool deviceRevoked, bool storeReleased,
                    bool rootRemoved)
    {
        m_cleanupAttempted = attempted;
        m_cleanupDeviceRevoked = deviceRevoked;
        m_cleanupStoreReleased = storeReleased;
        m_cleanupRootRemoved = rootRemoved;
    }
    void setFailure(Failure failure) { m_failure = failure; }

    // recovery_reconcile:<verdict>:<cross>:<backupEnabled>:<backupExists>; each flag 1, 0 or -1 (?).
    static bool parseReconcileFlags(const QString &state, int *crossSigned,
                                    int *backupEnabled, int *backupExists)
    {
        const QStringList parts = state.split(QLatin1Char(':'));
        if (parts.size() != 5
            || parts.at(0) != QStringLiteral("recovery_reconcile")) {
            return false;
        }
        const auto flag = [](const QString &part) {
            if (part == QLatin1String("1")) return 1;
            if (part == QLatin1String("0")) return 0;
            return -1;
        };
        *crossSigned = flag(parts.at(2));
        *backupEnabled = flag(parts.at(3));
        *backupExists = flag(parts.at(4));
        return true;
    }

    static Failure classifyRecoveryOutcome(const QString &terminalState,
                                           bool identityImported,
                                           bool backupUsable,
                                           bool backupExistsKnown,
                                           bool backupExists)
    {
        if (terminalState == QLatin1String("ok"))
            return Failure::None;
        if (terminalState == QLatin1String("ok_no_backup")) {
            return backupExistsKnown && !backupExists
                ? Failure::MissingBackup
                : Failure::PartialSecretRecovery;
        }
        if (identityImported && !backupUsable)
            return Failure::PartialSecretRecovery;
        if (backupExistsKnown && !backupExists
            && (terminalState == QLatin1String("failed")
                || terminalState == QLatin1String("nothing_restored"))) {
            return Failure::MissingBackup;
        }
        return Failure::Unknown;
    }

    // A restore is exercised only when the fixture was unreadable first and
    // the selected historical markers decrypted afterwards. A partial secret
    // import (identity signed, backup unusable) never counts.
    QString restoreResultType() const
    {
        if (m_failure != Failure::None || !m_beforeFixture
            || m_beforeMarkerDecrypted || !m_backupUsable
            || !m_markerDecrypted) {
            return QStringLiteral("freshDeviceRestoreNotExercised");
        }
        return QStringLiteral("freshDeviceRestoreExercised");
    }

    QString cleanupResultType() const
    {
        if (!m_cleanupAttempted)
            return QStringLiteral("cleanupNotAttempted");
        if (m_cleanupDeviceRevoked && m_cleanupStoreReleased
            && m_cleanupRootRemoved) {
            return QStringLiteral("cleanupComplete");
        }
        return QStringLiteral("cleanupPending");
    }

    QString failureName() const
    {
        switch (m_failure) {
        case Failure::None:                  return QStringLiteral("none");
        case Failure::WrongKey:              return QStringLiteral("wrongKey");
        case Failure::MissingBackup:         return QStringLiteral("missingBackup");
        case Failure::UnreachableServer:     return QStringLiteral("unreachableServer");
        case Failure::PartialSecretRecovery: return QStringLiteral("partialSecretRecovery");
        case Failure::Interrupted:           return QStringLiteral("interrupted");
        case Failure::ExpiredSession:        return QStringLiteral("expiredSession");
        case Failure::Unknown:               return QStringLiteral("unknown");
        }
        return QStringLiteral("unknown");
    }

    QString evidenceLine() const
    {
        return QStringLiteral(
                   "rehearsal before_fixture=%1 before_marker_decrypted=%2 "
                   "backup_usable=%3 identity_imported=%4 marker_decrypted=%5 "
                   "thread_decrypted=%6 attachment_event_key=%7 "
                   "attachment_media_bytes=%8 failure=%9 restore=%10 "
                   "cleanup=%11")
            .arg(yesNo(m_beforeFixture), yesNo(m_beforeMarkerDecrypted),
                 yesNo(m_backupUsable), yesNo(m_identityImported),
                 yesNo(m_markerDecrypted), yesNo(m_threadDecrypted),
                 yesNo(m_attachmentEventKey), yesNo(m_attachmentMediaBytes),
                 failureName(), restoreResultType(), cleanupResultType());
    }

private:
    static QString yesNo(bool value)
    {
        return value ? QStringLiteral("yes") : QStringLiteral("no");
    }

    bool m_beforeFixture = false;
    bool m_beforeMarkerDecrypted = false;
    bool m_backupUsable = false;
    bool m_identityImported = false;
    bool m_markerDecrypted = false;
    bool m_threadDecrypted = false;
    bool m_attachmentEventKey = false;
    bool m_attachmentMediaBytes = false;
    bool m_cleanupAttempted = false;
    bool m_cleanupDeviceRevoked = false;
    bool m_cleanupStoreReleased = false;
    bool m_cleanupRootRemoved = false;
    Failure m_failure = Failure::None;
};
