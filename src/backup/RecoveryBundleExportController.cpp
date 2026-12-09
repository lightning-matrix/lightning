#include "backup/RecoveryBundleExportController.h"

#include "app/RoomKeyExportController.h"
#include "app/SettingsManager.h"
#include "backup/BackupManifest.h"
#include "matrix/MatrixClient.h"

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QTemporaryDir>
#include <QThreadPool>

#include <atomic>

namespace {

constexpr int kDefaultTimeoutMs = 10 * 60 * 1000;

bool privateKeyFile(const QString &path)
{
    const QFileInfo info(path);
    if (info.isSymLink() || !info.isFile() || info.size() <= 0)
        return false;
    QFile::setPermissions(path, QFileDevice::ReadOwner
                                    | QFileDevice::WriteOwner);
    return true;
}

bool privateDirectory(QTemporaryDir *dir)
{
    if (!dir || !dir->isValid())
        return false;
    return QFile::setPermissions(dir->path(), QFileDevice::ReadOwner
                                               | QFileDevice::WriteOwner
                                               | QFileDevice::ExeOwner);
}

}

struct RecoveryBundleExportController::Job
{
    quint64 keyOp = 0;
    quint64 publishId = 0;
    quint64 generation = 0;
    QString accountId;
    std::shared_ptr<QTemporaryDir> staging;
    QString keyPath;
    QString targetPath;
    backup::TargetSnapshot expectedTarget;
    QString scope;
    QStringList roomIds;
    bool includeSettings = false;
    bool overwrite = false;
    QString createdAt;
    QString appVersion;
    QByteArray settings;
    std::shared_ptr<std::atomic_bool> cancelled =
        std::make_shared<std::atomic_bool>(false);
};

class MatrixExportBackend : public RecoveryBundleExportBackend
{
public:
    explicit MatrixExportBackend(MatrixClient *client)
        : m_client(client)
    {
        connect(client, &MatrixClient::roomKeyExportProgress, this,
                &RecoveryBundleExportBackend::progress);
        connect(client, &MatrixClient::roomKeyExportFinished, this,
                &RecoveryBundleExportBackend::finished);
    }

    bool available() const override
    {
        return m_client && m_client->supportsRoomKeyExport();
    }
    quint64 startAll(const QString &filePath, const QString &stagingDir,
                     const QString &passphrase) override
    {
        return m_client->exportRoomKeysStrict(filePath, stagingDir, passphrase);
    }
    quint64 startSelected(const QString &filePath, const QString &stagingDir,
                          const QString &passphrase,
                          const QStringList &roomIds) override
    {
        return m_client->exportSelectedRoomKeysStrict(filePath, stagingDir,
                                                      passphrase, roomIds);
    }
    QString takeTerminal(quint64 opId) override
    {
        return m_client ? m_client->takeRoomKeyExportTerminal(opId) : QString();
    }

private:
    MatrixClient *m_client = nullptr;
};

RecoveryBundleExportController::RecoveryBundleExportController(QObject *parent)
    : QObject(parent)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this,
            &RecoveryBundleExportController::onTimeout);
    m_retiredPoll.setInterval(200);
    connect(&m_retiredPoll, &QTimer::timeout, this,
            &RecoveryBundleExportController::pollRetiredStaging);
}

RecoveryBundleExportController::~RecoveryBundleExportController() = default;

void RecoveryBundleExportController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    // A replaced handle does not stop its writer: keep the job and staging
    // until the backend reports that exact writer's terminal.
    if (m_activeKey)
        retireKeyWriter(QStringLiteral("backend"));
    if (m_activePublish) {
        m_activePublish->cancelled->store(true);
        m_activePublish.reset();
    }
    m_client = client;
    if (!m_injectedBackend) {
        m_backend = m_client ? std::make_unique<MatrixExportBackend>(m_client)
                             : nullptr;
        connectBackend();
    }
    if (!m_retiredKey.isEmpty())
        m_retiredPoll.start();
    Q_EMIT changed();
}

void RecoveryBundleExportController::setBackend(
    std::unique_ptr<RecoveryBundleExportBackend> backend)
{
    if (m_backend && m_backend.get() == backend.get())
        return;
    if (m_activeKey)
        retireKeyWriter(QStringLiteral("backend"));
    m_injectedBackend = true;
    m_backend = std::move(backend);
    connectBackend();
    if (!m_retiredKey.isEmpty())
        m_retiredPoll.start();
    Q_EMIT changed();
}

void RecoveryBundleExportController::connectBackend()
{
    if (!m_backend)
        return;
    connect(m_backend.get(), &RecoveryBundleExportBackend::progress, this,
            &RecoveryBundleExportController::onKeyProgress);
    connect(m_backend.get(), &RecoveryBundleExportBackend::finished, this,
            &RecoveryBundleExportController::onKeyFinished);
}

void RecoveryBundleExportController::setSettings(SettingsManager *settings)
{
    m_settings = settings;
}

void RecoveryBundleExportController::setAccountId(const QString &accountId)
{
    if (m_accountId == accountId)
        return;
    m_accountId = accountId;
    ++m_generation;
    if (m_activeKey) {
        retireKeyWriter(QStringLiteral("account"));
        return;
    }
    if (m_activePublish) {
        retirePublisher();
        return;
    }
    if (m_state == QLatin1String("idle"))
        releaseUiState();
}

void RecoveryBundleExportController::setExportTimeoutMs(int ms)
{
    m_timeout.setInterval(ms > 0 ? ms : kDefaultTimeoutMs);
}

void RecoveryBundleExportController::setStagingRoot(const QString &root)
{
    m_stagingRoot = root;
}

void RecoveryBundleExportController::setPreparationGateForTest(
    std::function<void()> gate)
{
    m_preparationGate = std::move(gate);
}

void RecoveryBundleExportController::setCompletionGateForTest(
    std::function<void()> gate)
{
    m_completionGate = std::move(gate);
}

bool RecoveryBundleExportController::available() const
{
    return m_backend && m_backend->available();
}

bool RecoveryBundleExportController::busy() const
{
    return m_activeKey != nullptr || m_activePublish != nullptr;
}

int RecoveryBundleExportController::minimumLength() const
{
    return RoomKeyExportController::kMinimumLength;
}

int RecoveryBundleExportController::requiredStrength() const
{
    return RoomKeyExportController::kRequiredStrength;
}

int RecoveryBundleExportController::strength(const QString &passphrase) const
{
    return RoomKeyExportController::strengthOf(passphrase);
}

QString RecoveryBundleExportController::localProblem(
    const QString &passphrase, const QString &confirmation) const
{
    return RoomKeyExportController::localProblem(passphrase, confirmation);
}

QString RecoveryBundleExportController::suggestedFileName() const
{
    return QStringLiteral("lightning-recovery-%1.zip")
        .arg(QDate::currentDate().toString(Qt::ISODate));
}

bool RecoveryBundleExportController::start(const QUrl &target,
                                           const QString &passphrase,
                                           const QString &confirmation,
                                           const QString &scope,
                                           const QStringList &roomIds,
                                           bool includeSettings, bool overwrite)
{
    if (busy())
        return false;
    if (!available()) {
        setError(QStringLiteral("unavailable"));
        return false;
    }
    if (scope != QLatin1String("all") && scope != QLatin1String("selected")) {
        setError(QStringLiteral("invalid_scope"));
        return false;
    }
    QStringList unique;
    for (const QString &roomId : roomIds) {
        if (!roomId.isEmpty() && !unique.contains(roomId))
            unique.append(roomId);
    }
    if (scope == QLatin1String("selected") && unique.isEmpty()) {
        setError(QStringLiteral("empty_selection"));
        return false;
    }
    if (!target.isValid() || !target.isLocalFile()) {
        setError(QStringLiteral("invalid_path"));
        return false;
    }
    const QFileInfo targetInfo(target.toLocalFile());
    const QString targetPath = targetInfo.absoluteFilePath();
    if (targetPath.isEmpty() || targetInfo.isDir()
        || targetInfo.fileName().isEmpty()) {
        setError(QStringLiteral("invalid_path"));
        return false;
    }
    if (!QFileInfo(targetInfo.absolutePath()).isDir()) {
        setError(QStringLiteral("invalid_path"));
        return false;
    }
    if (m_accountId.isEmpty()) {
        setError(QStringLiteral("not_signed_in"));
        return false;
    }
    const QString problem = localProblem(passphrase, confirmation);
    if (!problem.isEmpty()) {
        setError(problem);
        return false;
    }
    if (includeSettings && !m_settings) {
        setError(QStringLiteral("no_settings"));
        return false;
    }

    auto job = std::make_shared<Job>();
    job->generation = m_generation;
    job->accountId = m_accountId;
    job->targetPath = targetPath;
    if (!backup::snapshotTarget(targetPath, &job->expectedTarget)) {
        setError(QStringLiteral("invalid_path"));
        return false;
    }
    job->scope = scope;
    job->roomIds = unique;
    job->includeSettings = includeSettings;
    job->overwrite = overwrite;

    if (!m_stagingRoot.isEmpty()) {
        QDir().mkpath(m_stagingRoot);
        job->staging = std::make_shared<QTemporaryDir>(
            QDir(m_stagingRoot).filePath(QStringLiteral(".lightning-keys-XXXXXX")));
    } else {
        job->staging = std::make_shared<QTemporaryDir>();
    }
    if (!privateDirectory(job->staging.get())) {
        job->staging.reset();
        setError(QStringLiteral("staging"));
        return false;
    }
    job->keyPath = job->staging->filePath(QStringLiteral("room-keys.txt"));

    m_resultOk = false;
    m_resultMessage.clear();
    m_message.clear();
    m_collected = 0;
    m_activeKey = job;
    m_state = QStringLiteral("exporting");
    m_message = tr("Exporting room keys…");
    Q_EMIT changed();
    m_timeout.start(m_timeout.interval() > 0 ? m_timeout.interval()
                                             : kDefaultTimeoutMs);

    if (!m_backend) {
        m_timeout.stop();
        m_activeKey.reset();
        setError(QStringLiteral("unavailable"));
        return false;
    }
    const QString stagingPath = job->staging->path();
    const quint64 op = scope == QLatin1String("all")
        ? m_backend->startAll(job->keyPath, stagingPath, passphrase)
        : m_backend->startSelected(job->keyPath, stagingPath, passphrase,
                                   job->roomIds);
    if (op == 0) {
        m_timeout.stop();
        m_activeKey.reset();
        setError(QStringLiteral("not_signed_in"));
        return false;
    }
    job->keyOp = op;
    return true;
}

void RecoveryBundleExportController::cancel()
{
    if (m_activeKey) {
        retireKeyWriter(QStringLiteral("cancel"));
        return;
    }
    if (m_activePublish) {
        m_activePublish->cancelled->store(true);
        m_state = QStringLiteral("cancelling");
        m_message = tr("Cancelling… If the bundle was already written, its "
                       "result is kept.");
        Q_EMIT changed();
        return;
    }
    clear();
}

void RecoveryBundleExportController::clear()
{
    if (busy())
        return;
    m_timeout.stop();
    releaseUiState();
    Q_EMIT changed();
}

void RecoveryBundleExportController::releaseUiState()
{
    m_state = QStringLiteral("idle");
    m_message.clear();
    m_resultOk = false;
    m_resultMessage.clear();
    m_collected = 0;
}

void RecoveryBundleExportController::pollRetiredStaging()
{
    if (m_retiredKey.isEmpty()) {
        m_retiredPoll.stop();
        return;
    }
    // A replacement handle reaches the same process-wide terminal registry;
    // keep polling until one exists to take the retired terminal.
    if (!m_backend)
        return;
    QList<quint64> stopped;
    for (auto it = m_retiredKey.constBegin(); it != m_retiredKey.constEnd();
         ++it) {
        if (!m_backend->takeTerminal(it.key()).isEmpty())
            stopped.append(it.key());
    }
    for (quint64 opId : stopped)
        m_retiredKey.remove(opId);
    if (m_retiredKey.isEmpty())
        m_retiredPoll.stop();
}

void RecoveryBundleExportController::onKeyProgress(quint64 opId, int collected)
{
    if (!m_activeKey || opId == 0 || opId != m_activeKey->keyOp
        || collected <= m_collected) {
        return;
    }
    m_collected = collected;
    Q_EMIT changed();
}

void RecoveryBundleExportController::onKeyFinished(quint64 opId, bool ok,
                                                    int exported,
                                                    const QString &category)
{
    Q_UNUSED(exported);
    if (opId == 0)
        return;

    if (m_activeKey && opId == m_activeKey->keyOp) {
        const std::shared_ptr<Job> job = m_activeKey;
        m_activeKey.reset();
        m_timeout.stop();
        if (m_backend)
            m_backend->takeTerminal(opId);
        if (!ok) {
            setError(category.isEmpty() ? QStringLiteral("failed") : category);
            return;
        }
        if (!runMatches(*job)) {
            m_state = QStringLiteral("cancelled");
            m_resultOk = false;
            m_resultMessage = tr("The account changed. No recovery bundle was "
                                 "written.");
            m_message = m_resultMessage;
            Q_EMIT changed();
            return;
        }
        if (!privateKeyFile(job->keyPath)) {
            setError(QStringLiteral("key_export"));
            return;
        }
        startPublication(job);
        return;
    }

    auto retired = m_retiredKey.find(opId);
    if (retired != m_retiredKey.end()) {
        // The retired writer stopped. Its staging can be released now; the
        // terminal never settles or publishes the active operation.
        m_retiredKey.erase(retired);
        if (m_backend)
            m_backend->takeTerminal(opId);
        if (m_retiredKey.isEmpty())
            m_retiredPoll.stop();
    }
}

void RecoveryBundleExportController::retireKeyWriter(const QString &reason)
{
    const std::shared_ptr<Job> job = m_activeKey;
    m_activeKey.reset();
    m_timeout.stop();
    if (job && job->keyOp != 0) {
        m_retiredKey.insert(job->keyOp, job);
        m_retiredPoll.start();
    }
    m_state = reason == QLatin1String("timeout")
        ? QStringLiteral("indeterminate") : QStringLiteral("cancelled");
    m_resultOk = false;
    m_resultMessage = reason == QLatin1String("timeout")
        ? tr("The room-key export did not finish in time, so no recovery bundle "
             "was written. Its outcome is unknown; it will not be retried, and "
             "its private staging is kept until the writer stops.")
        : reason == QLatin1String("account")
            ? tr("The account changed. No recovery bundle will be written; "
                 "start the backup again for this account.")
            : reason == QLatin1String("backend")
                ? tr("The Matrix backend was replaced. No recovery bundle will "
                     "be written; its private staging is kept until the key "
                     "writer stops.")
                : tr("Cancelled. No recovery bundle was written.");
    m_message = m_resultMessage;
    Q_EMIT changed();
}

void RecoveryBundleExportController::retirePublisher()
{
    const std::shared_ptr<Job> job = m_activePublish;
    m_activePublish.reset();
    if (job)
        job->cancelled->store(true);
    m_state = QStringLiteral("cancelled");
    m_resultOk = false;
    m_resultMessage =
        tr("The account changed. Any recovery bundle already being written may "
           "still finish; its result is not shown here.");
    m_message = m_resultMessage;
    Q_EMIT changed();
}

void RecoveryBundleExportController::startPublication(
    const std::shared_ptr<Job> &job)
{
    job->publishId = ++m_nextPublishId;
    job->createdAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    job->appVersion = QCoreApplication::applicationVersion();
    if (job->includeSettings) {
        QString error;
        job->settings = backup::settingsForBackup(
            m_settings, job->appVersion, job->createdAt, &error);
        if (job->settings.isEmpty()) {
            setError(error.isEmpty() ? QStringLiteral("settings") : error);
            return;
        }
    }

    m_publishJobs.insert(job->publishId, job);
    m_activePublish = job;
    m_state = QStringLiteral("writing");
    m_message = tr("Writing the recovery bundle…");
    Q_EMIT changed();

    QPointer<RecoveryBundleExportController> self(this);
    const std::function<void()> gate = m_preparationGate;
    const std::function<void()> completionGate = m_completionGate;
    QThreadPool::globalInstance()->start([self, job, gate, completionGate] {
        backup::WriteRequest request;
        request.targetPath = job->targetPath;
        request.expectedTarget = job->expectedTarget;
        request.expectedTargetSet = true;
        request.createdAt = job->createdAt;
        request.appVersion = job->appVersion;
        request.scope = job->scope == QLatin1String("all")
            ? backup::Scope::AllRooms : backup::Scope::SelectedRooms;
        request.selectedRoomCount = request.scope == backup::Scope::AllRooms
            ? 0 : job->roomIds.size();
        request.settings = job->settings;
        request.overwrite = job->overwrite;
        const QString keyPath = job->keyPath;
        request.writeKeys = [keyPath](const QString &path, QString *error) {
            if (!QFile::copy(keyPath, path)) {
                if (error)
                    *error = QStringLiteral("key_copy");
                return false;
            }
            return privateKeyFile(path);
        };
        const std::shared_ptr<std::atomic_bool> cancelled = job->cancelled;
        request.keepGoing = [cancelled, gate] {
            if (gate)
                gate();
            return !cancelled->load();
        };

        const backup::WriteResult result = backup::writeBundle(request);
        const std::function<void()> completion = completionGate;
        if (completion)
            completion();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, job, result] {
                if (!self)
                    return;
                self->onPublishFinished(job, result);
            },
            Qt::QueuedConnection);
    });
}

void RecoveryBundleExportController::onPublishFinished(
    const std::shared_ptr<Job> &job, const backup::WriteResult &result)
{
    m_publishJobs.remove(job->publishId);
    if (!m_activePublish || m_activePublish->publishId != job->publishId)
        return;
    m_activePublish.reset();
    // Publication is the single final decision: if the rename won, keep the
    // real success even when Cancel arrived before this queued completion.
    if (result.status == backup::WriteStatus::Ok) {
        setSuccess(tr("Recovery bundle saved. It holds your encrypted room "
                      "keys%1. Message history and media are not in it; they "
                      "come from your homeserver and are decrypted by the "
                      "restored keys.")
                       .arg(job->includeSettings
                                ? tr(" and the readable portable settings")
                                : QString()));
        return;
    }
    if (job->cancelled->load()) {
        m_state = QStringLiteral("cancelled");
        m_resultOk = false;
        m_resultMessage = tr("Cancelled. The previous file, if any, is unchanged.");
        m_message = m_resultMessage;
        Q_EMIT changed();
        return;
    }
    if (result.status == backup::WriteStatus::TargetExists) {
        m_state = QStringLiteral("needs_overwrite");
        m_resultOk = false;
        m_resultMessage = tr("A file with that name already exists. Confirm "
                             "replacing it, or choose another name.");
        m_message = m_resultMessage;
        Q_EMIT changed();
        return;
    }
    setError(result.status == backup::WriteStatus::KeyExportFailed
                 ? QStringLiteral("key_export")
                 : result.status == backup::WriteStatus::SettingsRejected
                     ? QStringLiteral("settings")
                     : result.status == backup::WriteStatus::FlushFailed
                         || result.status == backup::WriteStatus::RenameFailed
                         || result.status == backup::WriteStatus::WriteFailed
                         ? QStringLiteral("write_failed")
                         : QStringLiteral("bundle"));
}

void RecoveryBundleExportController::onTimeout()
{
    if (!m_activeKey)
        return;
    retireKeyWriter(QStringLiteral("timeout"));
}

bool RecoveryBundleExportController::runMatches(const Job &job) const
{
    return !m_accountId.isEmpty() && job.generation == m_generation;
}

void RecoveryBundleExportController::setError(const QString &category)
{
    m_resultOk = false;
    m_state = QStringLiteral("failed");
    if (category == QLatin1String("empty_selection"))
        m_resultMessage = tr("Choose at least one room. An empty selection does "
                             "not export everything.");
    else if (category == QLatin1String("invalid_scope"))
        m_resultMessage = tr("Choose all rooms or at least one room for the "
                             "bundle.");
    else if (category == QLatin1String("empty"))
        m_resultMessage = tr("Enter a passphrase to protect the room keys.");
    else if (category == QLatin1String("mismatch"))
        m_resultMessage = tr("The passphrases do not match.");
    else if (category == QLatin1String("too_short"))
        m_resultMessage = tr("Use at least %1 characters.").arg(minimumLength());
    else if (category == QLatin1String("too_weak"))
        m_resultMessage = tr("This passphrase is too weak to protect your keys. "
                             "Use at least 12 characters, or 10 that mix upper "
                             "and lower case, digits or symbols.");
    else if (category == QLatin1String("invalid_path"))
        m_resultMessage = tr("Lightning cannot save to that location. Choose "
                             "another folder or file name.");
    else if (category == QLatin1String("permission_denied"))
        m_resultMessage = tr("Lightning is not allowed to write the room-key "
                             "staging file. Choose another folder.");
    else if (category == QLatin1String("disk_full"))
        m_resultMessage = tr("There is not enough space to prepare the room "
                             "keys. Nothing was written.");
    else if (category == QLatin1String("partial_file"))
        m_resultMessage = tr("The room-key staging file was incomplete. "
                             "Nothing was published.");
    else if (category == QLatin1String("no_encryption"))
        m_resultMessage = tr("Encryption is not ready on this session yet. Try "
                             "again in a moment.");
    else if (category == QLatin1String("not_signed_in"))
        m_resultMessage = tr("Sign in before backing up this account.");
    else if (category == QLatin1String("unavailable"))
        m_resultMessage = tr("Backing up room keys needs the Matrix SDK "
                             "backend.");
    else if (category == QLatin1String("already_running"))
        m_resultMessage = tr("A room-key export is already running. Wait for it "
                             "to finish before making a recovery bundle.");
    else if (category == QLatin1String("no_settings"))
        m_resultMessage = tr("Portable settings are not available in this "
                             "build.");
    else if (category == QLatin1String("key_export"))
        m_resultMessage = tr("The room keys could not be prepared. Nothing was "
                             "written.");
    else if (category == QLatin1String("write_failed")
             || category == QLatin1String("staging"))
        m_resultMessage = tr("Writing the bundle failed. The previous file, if "
                             "any, is unchanged.");
    else
        m_resultMessage = tr("The recovery bundle could not be written. The "
                             "previous file, if any, is unchanged.");
    m_message = m_resultMessage;
    Q_EMIT changed();
}

void RecoveryBundleExportController::setSuccess(const QString &message)
{
    m_state = QStringLiteral("success");
    m_resultOk = true;
    m_resultMessage = message;
    m_message = message;
    Q_EMIT changed();
}
