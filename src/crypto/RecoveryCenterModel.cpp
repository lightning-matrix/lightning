#include "crypto/RecoveryCenterModel.h"

#include "crypto/BackupController.h"
#include "crypto/CryptoBootstrapModel.h"
#include "crypto/CryptoHealthModel.h"
#include "crypto/SignOutKeyRisk.h"

RecoveryCenterModel::RecoveryCenterModel(QObject *parent)
    : QAbstractListModel(parent), m_readiness(emptyReadiness())
{
    m_refreshTimer.setSingleShot(true);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        if (!m_refreshing)
            return;
        m_refreshing = false;
        m_progressOutstanding = false;
        Q_EMIT refreshingChanged();
        rebuild();
    });
}

RecoveryCenterModel::Row RecoveryCenterModel::row(
    const QString &issueId, Severity severity, Knowledge knowledge,
    const QString &label, const QString &explanation, const QString &actionId,
    const QDateTime &observedAt)
{
    Row r;
    r.issueId = issueId;
    r.severity = severity;
    r.knowledge = knowledge;
    r.label = label;
    r.explanation = explanation;
    r.actionId = actionId;
    r.observedAt = observedAt;
    return r;
}

QString RecoveryCenterModel::severityName(Severity severity)
{
    switch (severity) {
    case Severity::Info:
        return QStringLiteral("info");
    case Severity::Warning:
        return QStringLiteral("warning");
    case Severity::Critical:
        return QStringLiteral("critical");
    }
    return QStringLiteral("info");
}

QString RecoveryCenterModel::knowledgeName(Knowledge knowledge)
{
    switch (knowledge) {
    case Knowledge::Checking:
        return QStringLiteral("checking");
    case Knowledge::Known:
        return QStringLiteral("known");
    case Knowledge::Unknown:
        return QStringLiteral("unknown");
    case Knowledge::Unsupported:
        return QStringLiteral("unsupported");
    }
    return QStringLiteral("unknown");
}

QDateTime RecoveryCenterModel::now() const
{
    return m_clock ? m_clock() : QDateTime::currentDateTimeUtc();
}

QVariantMap RecoveryCenterModel::emptyReadiness()
{
    QVariantMap map;
    map.insert(QStringLiteral("resultType"),
               QStringLiteral("readinessObserved"));
    map.insert(QStringLiteral("observed"), false);
    return map;
}

QVariantMap RecoveryCenterModel::buildReadiness() const
{
    auto entry = [](const QString &state, const QDateTime &at) {
        QVariantMap map;
        map.insert(QStringLiteral("state"), state);
        map.insert(QStringLiteral("observedAt"), at);
        return map;
    };

    const bool healthObserved =
        m_health && m_health->cryptoSupported()
        && (m_health->cryptoReady() || m_health->cryptoError());
    if (!healthObserved)
        return emptyReadiness();

    QVariantMap readiness;
    readiness.insert(QStringLiteral("resultType"),
                     QStringLiteral("readinessObserved"));
    readiness.insert(QStringLiteral("observed"), true);
    const QDateTime healthObservedAt = m_health->lastRefreshed();

    auto triStateName = [](CryptoHealthModel::TriState state) {
        switch (state) {
        case CryptoHealthModel::Yes:
            return QStringLiteral("yes");
        case CryptoHealthModel::No:
            return QStringLiteral("no");
        default:
            return QStringLiteral("unknown");
        }
    };

    QString session = QStringLiteral("unknown");
    QString backupExists = QStringLiteral("unknown");
    QString backupUsable = QStringLiteral("unknown");
    if (m_health->cryptoReady()) {
        session = triStateName(m_health->currentDeviceVerified());
        backupExists = triStateName(m_health->keyBackupAvailable());
        if (m_health->keyBackupAvailable() == CryptoHealthModel::Yes)
            backupUsable = m_health->keyBackupUsable()
                ? QStringLiteral("yes") : QStringLiteral("no");
        else
            backupUsable = backupExists;
    }
    readiness.insert(QStringLiteral("sessionVerified"),
                     entry(session, healthObservedAt));
    readiness.insert(QStringLiteral("backupExists"),
                     entry(backupExists, healthObservedAt));
    readiness.insert(QStringLiteral("backupUsable"),
                     entry(backupUsable, healthObservedAt));

    QVariantMap upload;
    const bool uploadAnswered = m_backup && m_backup->progressAnswered();
    upload.insert(QStringLiteral("observedAt"),
                  m_uploadAccepted && uploadAnswered
                      ? m_progressObservedAt : QDateTime{});
    if (!m_uploadAccepted || !uploadAnswered || !m_uploadCountsObserved) {
        upload.insert(QStringLiteral("state"), QStringLiteral("unknown"));
        upload.insert(QStringLiteral("backedUp"), 0);
        upload.insert(QStringLiteral("total"), 0);
    } else if (m_uploadBackedUp == 0 && m_uploadTotal == 0) {
        upload.insert(QStringLiteral("state"), QStringLiteral("nothing"));
        upload.insert(QStringLiteral("backedUp"), 0);
        upload.insert(QStringLiteral("total"), 0);
    } else {
        upload.insert(QStringLiteral("state"),
                      m_uploadBackedUp < m_uploadTotal
                          ? QStringLiteral("some")
                          : QStringLiteral("complete"));
        upload.insert(QStringLiteral("backedUp"), m_uploadBackedUp);
        upload.insert(QStringLiteral("total"), m_uploadTotal);
    }
    readiness.insert(QStringLiteral("upload"), upload);

    QString otherVerified = QStringLiteral("unknown");
    if (m_devicesLoaded) {
        otherVerified = QStringLiteral("no");
        for (const QVariant &value : m_sessionDevices) {
            const QVariantMap device = value.toMap();
            if (!device.value(QStringLiteral("isCurrent")).toBool()
                && device.value(QStringLiteral("trusted")).toBool()) {
                otherVerified = QStringLiteral("yes");
                break;
            }
        }
    }
    readiness.insert(QStringLiteral("otherVerifiedDevice"),
                     entry(otherVerified, m_devicesObservedAt));
    return readiness;
}

void RecoveryCenterModel::setSessionDevices(bool loaded,
                                            const QVariantList &devices)
{
    m_sessionDevices = devices;
    m_devicesLoaded = loaded;
    m_devicesObservedAt = loaded ? now() : QDateTime{};
    rebuild();
}

void RecoveryCenterModel::setSources(CryptoHealthModel *health,
                                     CryptoBootstrapModel *bootstrap,
                                     BackupController *backup)
{
    abortRefresh();
    if (m_health)
        disconnect(m_health, nullptr, this, nullptr);
    if (m_bootstrap)
        disconnect(m_bootstrap, nullptr, this, nullptr);
    if (m_backup)
        disconnect(m_backup, nullptr, this, nullptr);
    m_health = health;
    m_bootstrap = bootstrap;
    m_backup = backup;
    m_generation = m_health ? m_health->generation() : 0;
    m_backupGeneration = m_backup ? m_backup->sessionGeneration() : 0;
    m_backupHealthGeneration = m_generation;
    if (m_health) {
        connect(m_health, &CryptoHealthModel::healthChanged, this,
                &RecoveryCenterModel::onHealthChanged);
    }
    if (m_bootstrap) {
        connect(m_bootstrap, &CryptoBootstrapModel::changed, this,
                [this] { rebuild(); });
    }
    if (m_backup) {
        connect(m_backup, &BackupController::progressChanged, this,
                &RecoveryCenterModel::onProgressChanged);
        connect(m_backup, &BackupController::setupInterruptedChanged, this,
                &RecoveryCenterModel::onBackupChanged);
        connect(m_backup, &BackupController::stateChanged, this,
                &RecoveryCenterModel::onBackupChanged);
    }
    Q_EMIT generationChanged();
    publish({});
}

void RecoveryCenterModel::setAccountUserId(const QString &userId)
{
    resetForAccount(userId);
}

void RecoveryCenterModel::resetForAccount(const QString &userId)
{
    abortRefresh();
    m_sessionDevices.clear();
    m_devicesLoaded = false;
    m_devicesObservedAt = QDateTime{};
    const QString trimmed = userId.trimmed();
    if (m_accountUserId != trimmed) {
        m_accountUserId = trimmed;
        Q_EMIT accountUserIdChanged();
    }
    m_pendingAccountUserId.clear();
    m_pendingGeneration = 0;
    bindBackupContext();
    publish({});
}

void RecoveryCenterModel::setCredentialsUnavailable(bool unavailable)
{
    if (m_credentialsUnavailable == unavailable)
        return;
    m_credentialsUnavailable = unavailable;
    rebuild();
}

void RecoveryCenterModel::setHealthRefresh(std::function<void()> refresh)
{
    m_healthRefresh = std::move(refresh);
}

void RecoveryCenterModel::setClockForTest(std::function<QDateTime()> clock)
{
    m_clock = std::move(clock);
}

void RecoveryCenterModel::setRefreshTimeoutMsForTest(int ms)
{
    m_refreshTimeoutMs = qMax(0, ms);
}

void RecoveryCenterModel::abortRefresh()
{
    m_refreshTimer.stop();
    m_refreshStartedAt = QDateTime{};
    m_uploadAccepted = false;
    m_uploadCountsObserved = false;
    m_progressObservedAt = QDateTime{};
    m_readiness = emptyReadiness();
    const bool wasRefreshing = m_refreshing;
    m_refreshing = false;
    m_progressOutstanding = false;
    if (wasRefreshing)
        Q_EMIT refreshingChanged();
}

void RecoveryCenterModel::onHealthChanged()
{
    if (!m_health)
        return;
    if (m_health->generation() != m_generation) {
        // A new session epoch began: rows from the old one are not about this
        // account any more.
        abortRefresh();
        m_sessionDevices.clear();
        m_devicesLoaded = false;
        m_devicesObservedAt = QDateTime{};
        m_generation = m_health->generation();
        bindBackupContext();
        Q_EMIT generationChanged();
        publish({});
        return;
    }
    rebuild();
}

void RecoveryCenterModel::bindBackupContext()
{
    if (m_backup && m_backup->accountUserId() == m_accountUserId
        && m_backup->sessionGeneration() != m_backupGeneration
        && (!m_health || m_generation != m_backupHealthGeneration)) {
        m_backupGeneration = m_backup->sessionGeneration();
        m_backupHealthGeneration = m_generation;
    }
}

bool RecoveryCenterModel::backupContextCurrent() const
{
    return !m_backup || !m_health || !m_health->cryptoSupported()
        || ((m_backup->accountUserId().isEmpty()
             || m_backup->accountUserId() == m_accountUserId)
            && m_backup->sessionGeneration() == m_backupGeneration
            && m_backupHealthGeneration == m_generation));
}

void RecoveryCenterModel::onBackupChanged()
{
    bindBackupContext();
    if (backupContextCurrent()) {
        rebuild();
    } else {
        abortRefresh();
        if (!m_rows.isEmpty())
            publish({});
    }
}

void RecoveryCenterModel::onProgressChanged()
{
    if (!backupContextCurrent())
        return;
    const bool answered = m_backup && m_backup->progressAnswered();
    bool captured = false;
    if (answered
        && m_refreshStartedAt.isValid()) {
        m_uploadAccepted = true;
        m_uploadBackedUp = m_backup->backedUp();
        m_uploadTotal = m_backup->total();
        m_uploadCountsObserved = m_backup->progressCountsObserved();
        m_progressObservedAt = now();
        captured = true;
    }
    if (!m_refreshing) {
        // A direct request must clear the shown result while it is pending;
        // only a captured accepted reply refreshes the values and time.
        if (captured || m_uploadAccepted)
            rebuild();
        return;
    }
    if (m_accountUserId != m_pendingAccountUserId
        || (m_health && m_health->generation() != m_pendingGeneration)) {
        return;
    }
    if (answered) {
        m_refreshTimer.stop();
        m_progressOutstanding = false;
        const bool wasRefreshing = m_refreshing;
        m_refreshing = false;
        if (wasRefreshing)
            Q_EMIT refreshingChanged();
        rebuild();
        return;
    }
    rebuild();
}

void RecoveryCenterModel::refresh()
{
    if (m_refreshing || !backupContextCurrent())
        return;
    if (m_health) {
        if (m_health->generation() != m_generation) {
            m_generation = m_health->generation();
            bindBackupContext();
            Q_EMIT generationChanged();
            if (!backupContextCurrent())
                return;
        }
        m_pendingGeneration = m_generation;
    } else {
        m_pendingGeneration = m_generation;
    }
    m_pendingAccountUserId = m_accountUserId;
    m_refreshing = true;
    m_progressOutstanding = m_backup != nullptr;
    m_refreshStartedAt = now();
    Q_EMIT refreshingChanged();
    if (m_backup)
        m_backup->requestProgress();
    rebuild();
    if (m_healthRefresh)
        m_healthRefresh();
    m_refreshTimer.start(m_refreshTimeoutMs);
}

void RecoveryCenterModel::appendSetupRows(QVector<Row> &rows,
                                          const QDateTime &healthObserved,
                                          const QDateTime &progressObserved) const
{
    if (m_backup && m_backup->hasDisplayedRecoveryKey()) {
        rows.append(row(
            QStringLiteral("keyNotAcknowledged"), Severity::Warning,
            Knowledge::Known, tr("Confirm that your recovery key is saved"),
            tr("Save the recovery key shown in the recovery controls, then "
               "confirm that you have saved it."),
            QStringLiteral("openBackupSetup"), healthObserved));
        return;
    }

    if (m_backup && m_backup->savedRecoveryKeyPending()) {
        rows.append(row(
            QStringLiteral("keyNotAcknowledged"), Severity::Warning,
            Knowledge::Known, tr("A recovery key may not have been saved"),
            tr("Lightning has not recorded that you saved the new recovery "
               "key. Check the recovery controls before changing the setup."),
            QStringLiteral("openBackupSetup"), healthObserved));
        return;
    }

    const bool interrupted = m_backup && m_backup->setupInterrupted();
    const bool ready = m_health && m_health->cryptoReady();
    const bool reported = ready
        && m_health->recoveryState() != QLatin1String("unknown");
    const bool required = ready && m_health->recoveryRequired();
    if (!interrupted && !required)
        return;

    if (interrupted && !reported) {
        const bool checking =
            !ready && m_health && !m_health->cryptoError();
        rows.append(row(
            QStringLiteral("setupStateUnknown"), Severity::Warning,
            checking ? Knowledge::Checking : Knowledge::Unknown,
            tr("Recovery setup state is not known yet"),
            tr("An earlier recovery setup did not finish, and Lightning has "
               "not yet read what it left on your account. Check again before "
               "changing anything."),
            QStringLiteral("refresh"), progressObserved));
        return;
    }

    if (interrupted && m_health->recoveryAvailable()) {
        rows.append(row(
            QStringLiteral("keyNotAcknowledged"), Severity::Warning,
            Knowledge::Known, tr("A recovery key may not have been saved"),
            tr("Recovery is set up on this account, but an earlier setup did "
               "not finish. Lightning cannot confirm whether you saved its "
               "recovery key. Check the recovery controls before changing "
               "the setup."),
            QStringLiteral("openBackupSetup"), healthObserved));
        return;
    }

    const QString guidance =
        interrupted ? m_backup->setupInterruptedGuidance() : QString();
    rows.append(row(
        QStringLiteral("setupIncomplete"), Severity::Warning, Knowledge::Known,
        tr("Recovery setup is incomplete"),
        guidance.isEmpty()
            ? tr("A previous recovery setup may have been partly applied. "
                 "Lightning does not reset or reconcile it automatically; "
                 "check the recovery controls.")
            : guidance,
        QStringLiteral("openBackupSetup"), healthObserved));
}

void RecoveryCenterModel::rebuild()
{
    if (!backupContextCurrent())
        return;
    m_readiness = buildReadiness();
    QVector<Row> rows;
    const QDateTime healthObserved =
        m_health ? m_health->lastRefreshed() : QDateTime{};
    const QDateTime progressObserved =
        m_refreshStartedAt.isValid() ? m_refreshStartedAt : healthObserved;

    if (!m_health || !m_health->cryptoSupported()) {
        rows.append(row(
            QStringLiteral("unsupported"), Severity::Info,
            Knowledge::Unsupported, tr("Recovery is not available"),
            tr("This build cannot check or restore encryption recovery state."),
            QString(), QDateTime{}));
        publish(rows);
        return;
    }

    if (m_health->cryptoError()) {
        rows.append(row(
            QStringLiteral("checkFailed"), Severity::Warning, Knowledge::Unknown,
            tr("Recovery state could not be read"),
            tr("Lightning could not read this session's encryption state. "
               "Nothing was changed."),
            QStringLiteral("refresh"), QDateTime{}));
    } else if (!m_health->cryptoReady()) {
        rows.append(row(
            QStringLiteral("checking"), Severity::Info, Knowledge::Checking,
            tr("Checking recovery state"),
            tr("Lightning has not finished reading this session's encryption "
               "state."),
            QStringLiteral("refresh"), QDateTime{}));
    } else {
        switch (m_health->currentDeviceVerified()) {
        case CryptoHealthModel::Yes:
            rows.append(row(
                QStringLiteral("deviceVerified"), Severity::Info,
                Knowledge::Known, tr("This session is verified"),
                tr("Your account's cross-signing identity has signed this "
                   "session. That does not mean every older message is backed "
                   "up."),
                QString(), healthObserved));
            break;
        case CryptoHealthModel::No: {
            const bool recoveryKey =
                m_bootstrap && m_bootstrap->needsRecoveryKey();
            const QString setup = m_health->crossSigningSetup();
            QString explanation;
            if (recoveryKey) {
                explanation = tr("Enter your recovery key, or verify this "
                                 "session from another session.");
            } else if (setup == QLatin1String("not_set_up")) {
                explanation = tr("This account has no cross-signing identity, "
                                 "so this session cannot be verified yet. "
                                 "Verification needs one; set up cross-signing "
                                 "first.");
            } else if (setup == QLatin1String("unconfirmed")) {
                explanation = tr("Cross-signing setup has not finished, so this "
                                 "session cannot be verified yet. Finish the "
                                 "cross-signing setup first.");
            } else {
                explanation = tr("Verify this session from another session.");
            }
            rows.append(row(
                QStringLiteral("deviceUnverified"), Severity::Warning,
                Knowledge::Known, tr("This session is not verified"),
                explanation,
                recoveryKey ? QStringLiteral("openRecoveryKeyEntry")
                            : QStringLiteral("openVerification"),
                healthObserved));
            break;
        }
        default:
            rows.append(row(
                QStringLiteral("deviceUnknown"), Severity::Warning,
                Knowledge::Unknown,
                tr("This session's verification state is not known"),
                tr("Lightning could not read whether another session has "
                   "verified this one."),
                QStringLiteral("refresh"), healthObserved));
            break;
        }

        switch (m_health->keyBackupAvailable()) {
        case CryptoHealthModel::No:
            rows.append(row(
                QStringLiteral("backupAbsent"), Severity::Warning,
                Knowledge::Known, tr("No key backup is configured"),
                tr("There is no key backup on the server for this account. "
                   "Setting one up changes your account; Lightning does not do "
                   "that automatically."),
                QStringLiteral("openBackupSetup"), healthObserved));
            break;
        case CryptoHealthModel::Unknown:
            rows.append(row(
                QStringLiteral("backupUnknown"), Severity::Warning,
                Knowledge::Unknown, tr("Key backup state is not known"),
                tr("Lightning could not tell whether this account has a key "
                   "backup on the server. Do not set up a new one until this "
                   "is checked: it could replace an existing backup."),
                QStringLiteral("refresh"), healthObserved));
            break;
        default: {
            const SignOutKeyRisk::Progress progress =
                m_backup
                    ? SignOutKeyRisk::progress(
                          m_backup->backupState(), m_backup->uploadState(),
                          m_backup->backedUp(), m_backup->total(),
                          m_backup->progressAnswered())
                    : SignOutKeyRisk::Progress{};
            const auto appendProgressFailed = [&] {
                rows.append(row(
                    QStringLiteral("checkFailed"), Severity::Warning,
                    Knowledge::Unknown,
                    tr("Backup progress could not be checked"),
                    tr("The key backup's state on the server could not be "
                       "checked. Lightning will not report it as usable until "
                       "that succeeds."),
                    QStringLiteral("refresh"), progressObserved));
            };
            if (!m_health->keyBackupUsable()) {
                rows.append(row(
                    QStringLiteral("backupUnusable"), Severity::Warning,
                    Knowledge::Known,
                    tr("A key backup exists but this session cannot use it"),
                    tr("Enter your recovery key, or verify this session from "
                       "another session, to unlock the backup."),
                    QStringLiteral("openRecoveryKeyEntry"), healthObserved));
            }
            if (progress.kind == SignOutKeyRisk::ProgressKind::Checking
                && m_progressOutstanding) {
                rows.append(row(
                    QStringLiteral("checking"), Severity::Info,
                    Knowledge::Checking, tr("Checking backup progress"),
                    tr("The key backup exists. Lightning is checking how much "
                       "of it this session can use."),
                    QStringLiteral("refresh"), progressObserved));
            } else if (progress.kind == SignOutKeyRisk::ProgressKind::Unknown
                       || progress.kind
                           == SignOutKeyRisk::ProgressKind::Checking) {
                appendProgressFailed();
            } else if (progress.kind
                       == SignOutKeyRisk::ProgressKind::Uploading) {
                rows.append(row(
                    QStringLiteral("uploadPending"), Severity::Warning,
                    Knowledge::Known, tr("Some keys are not backed up yet"),
                    tr("%1 of %2 keys are reported backed up. Messages you "
                       "have not seen may not be recoverable yet.")
                        .arg(m_backup->backedUp())
                        .arg(m_backup->total()),
                    QStringLiteral("openBackupProgress"), progressObserved));
                if (m_health->keyBackupUsable() && progress.uploadStateKnown) {
                    rows.append(row(
                        QStringLiteral("backupUsable"), Severity::Info,
                        Knowledge::Known,
                        tr("This session can use the key backup"),
                        tr("Lightning can read history that the backup holds. "
                           "It cannot promise that every older message is in "
                           "the backup."),
                        QStringLiteral("openBackupProgress"), healthObserved));
                } else if (!progress.uploadStateKnown) {
                    appendProgressFailed();
                }
            } else if (m_health->keyBackupUsable()) {
                rows.append(row(
                    QStringLiteral("backupUsable"), Severity::Info,
                    Knowledge::Known, tr("This session can use the key backup"),
                    tr("Lightning can read history that the backup holds. It "
                       "cannot promise that every older message is in the "
                       "backup."),
                    QStringLiteral("openBackupProgress"), healthObserved));
            }
            break;
        }
        }
    }

    appendSetupRows(rows, healthObserved, progressObserved);

    if (m_credentialsUnavailable) {
        rows.append(row(
            QStringLiteral("credentialsUnavailable"), Severity::Warning,
            Knowledge::Known, tr("Unlock the credential store"),
            tr("Lightning cannot read this account's saved sign-in. Unlock "
               "your system keyring or restore access, then refresh."),
            QStringLiteral("openCredentialHelp"), progressObserved));
    }

    publish(rows);
}

void RecoveryCenterModel::publish(const QVector<Row> &rows)
{
    beginResetModel();
    m_rows = rows;
    endResetModel();
    ++m_revision;
    Q_EMIT readinessChanged();
    Q_EMIT revisionChanged();
}

int RecoveryCenterModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_rows.size());
}

QVariant RecoveryCenterModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const Row &r = m_rows.at(index.row());
    switch (role) {
    case IssueIdRole:
        return r.issueId;
    case SeverityRole:
        return severityName(r.severity);
    case KnowledgeRole:
        return knowledgeName(r.knowledge);
    case LabelRole:
        return r.label;
    case ExplanationRole:
        return r.explanation;
    case ActionIdRole:
        return r.actionId;
    case ObservedAtRole:
        return r.observedAt;
    default:
        return {};
    }
}

QHash<int, QByteArray> RecoveryCenterModel::roleNames() const
{
    return {
        { IssueIdRole, "issueId" },
        { SeverityRole, "severity" },
        { KnowledgeRole, "knowledge" },
        { LabelRole, "label" },
        { ExplanationRole, "explanation" },
        { ActionIdRole, "actionId" },
        { ObservedAtRole, "observedAt" },
    };
}
