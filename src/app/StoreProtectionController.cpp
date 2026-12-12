#include "app/StoreProtectionController.h"

#include "storage/AppDataPaths.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>
#include <QStorageInfo>
#include <QtConcurrent>

namespace {

bool isActivatedPhase(const QString &phase)
{
    return phase == QLatin1String("activated") || phase == QLatin1String("cleanup_pending")
        || phase == QLatin1String("complete");
}

bool isKnownPhase(const QString &phase)
{
    return phase == QLatin1String("planned") || phase == QLatin1String("copied")
        || phase == QLatin1String("verified") || isActivatedPhase(phase);
}

quint64 treeBytes(const QString &rootDir)
{
    quint64 total = 0;
    QDirIterator it(rootDir, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += static_cast<quint64>(it.fileInfo().size());
        if (total > (quint64(64) << 30))
            break;
    }
    return total;
}

bool validKeyId(const QString &value)
{
    if (value.size() != 32)
        return false;
    for (const QChar c : value) {
        const bool ok = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
            || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
        if (!ok)
            return false;
    }
    return true;
}

bool validAccountRecordId(const QString &id)
{
    if (id.isEmpty() || id.size() > 128)
        return false;
    for (const QChar c : id) {
        const unsigned short u = c.unicode();
        if (u < 0x20 || (u >= 0x7f && u <= 0x9f))
            return false;
    }
    return true;
}

bool validOperationId(const QString &id)
{
    if (id.isEmpty() || id.size() > 64 || id == QLatin1String(".")
        || id == QLatin1String(".."))
        return false;
    for (const QChar c : id) {
        const bool ok = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
            || (c >= QLatin1Char('a') && c <= QLatin1Char('z'))
            || (c >= QLatin1Char('A') && c <= QLatin1Char('Z'))
            || c == QLatin1Char('-') || c == QLatin1Char('_') || c == QLatin1Char('.');
        if (!ok)
            return false;
    }
    return true;
}

bool hasOnlyKeys(const QJsonObject &object, const QStringList &allowed)
{
    for (const QString &key : object.keys()) {
        if (!allowed.contains(key))
            return false;
    }
    return true;
}

bool readBoundedJsonObject(const QString &path, QJsonObject *object)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > 64 * 1024)
        return false;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return false;
    *object = doc.object();
    return true;
}

// The marker must parse under the Rust rules and agree with the journal
// account; the caller then checks generation agreement per phase.
bool validMarkerGeneration(const QString &storeRootDir, const QString &accountRecordId,
                           QString *generation)
{
    QJsonObject marker;
    if (!readBoundedJsonObject(
            QDir(storeRootDir).filePath(QStringLiteral("lightning-store-protection.json")),
            &marker))
        return false;
    if (!hasOnlyKeys(marker,
                     { QStringLiteral("account_record_id"),
                       QStringLiteral("active_generation"), QStringLiteral("layout_version"),
                       QStringLiteral("stores") }))
        return false;
    const QJsonValue layout = marker.value(QStringLiteral("layout_version"));
    if (!layout.isDouble() || layout.toInt() != 1 || layout.toDouble() != 1.0)
        return false;
    const QJsonValue account = marker.value(QStringLiteral("account_record_id"));
    if (!account.isString() || !validAccountRecordId(account.toString())
        || account.toString() != accountRecordId)
        return false;
    const QJsonValue active = marker.value(QStringLiteral("active_generation"));
    if (!active.isString() || !matrix::app_data::isValidStoreGeneration(active.toString()))
        return false;
    const QJsonValue stores = marker.value(QStringLiteral("stores"));
    if (!stores.isObject() || stores.toObject().size() > 5)
        return false;
    static const QStringList kKinds = { QStringLiteral("state"),
                                        QStringLiteral("event_cache"), QStringLiteral("crypto"),
                                        QStringLiteral("media"), QStringLiteral("search") };
    static const QStringList kModes = { QStringLiteral("plain"),
                                        QStringLiteral("sdk-values-v1"),
                                        QStringLiteral("sqlcipher-v4-v1") };
    const QJsonObject storesObject = stores.toObject();
    for (auto it = storesObject.constBegin(); it != storesObject.constEnd(); ++it) {
        if (!kKinds.contains(it.key()) || !it.value().isObject())
            return false;
        const QJsonObject record = it.value().toObject();
        if (!hasOnlyKeys(record, { QStringLiteral("mode"), QStringLiteral("key_id") }))
            return false;
        const QJsonValue mode = record.value(QStringLiteral("mode"));
        if (!mode.isString() || !kModes.contains(mode.toString()))
            return false;
        const QJsonValue keyId = record.value(QStringLiteral("key_id"));
        if (mode.toString() == QLatin1String("plain")) {
            if (record.contains(QStringLiteral("key_id")) && !keyId.isNull())
                return false;
        } else if (!keyId.isString() || !validKeyId(keyId.toString())) {
            return false;
        }
    }
    *generation = active.toString();
    return true;
}

bool pathPresent(const QString &path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

// The retired generation's plaintext inventory: fixed database names (with
// sidecars) at the legacy root, or whatever remains in a named generation.
bool retiredPlaintextPresent(const QString &storeRootDir, const QString &fromGeneration)
{
    if (fromGeneration == QLatin1String("gen-1")) {
        static const QStringList kNames = {
            QStringLiteral("matrix-sdk-state.sqlite3"),
            QStringLiteral("matrix-sdk-crypto.sqlite3"),
            QStringLiteral("matrix-sdk-event-cache.sqlite3"),
            QStringLiteral("lightning-search.sqlite3"),
            QStringLiteral("matrix-sdk-media.sqlite3"),
        };
        static const QStringList kSuffixes = { QString(), QStringLiteral("-wal"),
                                               QStringLiteral("-shm"),
                                               QStringLiteral("-journal") };
        for (const QString &name : kNames) {
            for (const QString &suffix : kSuffixes) {
                if (pathPresent(QDir(storeRootDir).filePath(name + suffix)))
                    return true;
            }
        }
        const QString cacheDir = QDir(storeRootDir).filePath(QStringLiteral("cache"));
        for (const QString &name : { QStringLiteral("matrix-sdk-event-cache.sqlite3"),
                                     QStringLiteral("matrix-sdk-media.sqlite3") }) {
            for (const QString &suffix : kSuffixes) {
                if (pathPresent(QDir(cacheDir).filePath(name + suffix)))
                    return true;
            }
        }
        const QString mediaFiles =
            QDir(storeRootDir).filePath(QStringLiteral("lightning-media-files"));
        if (pathPresent(mediaFiles)) {
            const QFileInfo info(mediaFiles);
            if (!info.isDir()
                || !QDir(mediaFiles)
                        .entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden
                                   | QDir::System)
                        .isEmpty())
                return true;
        }
        return false;
    }
    const QString dir = matrix::app_data::generationStoreDir(storeRootDir, fromGeneration);
    if (dir.isEmpty() || !QFileInfo::exists(dir))
        return false;
    return !QDir(dir)
                .entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden
                           | QDir::System)
                .isEmpty();
}

} // namespace

StoreProtectionController::StoreProtectionController(QObject *parent)
    : QObject(parent)
{
}

StoreProtectionController::~StoreProtectionController() = default;

void StoreProtectionController::setBackend(std::unique_ptr<StoreMigrationBackend> backend)
{
    m_backend = std::move(backend);
    Q_EMIT stateChanged();
}

void StoreProtectionController::setAccount(const QString &userId, quint64 generation,
                                           const QString &storeRootDir)
{
    if (userId == m_accountId && generation == m_generation
        && storeRootDir == m_storeRootDir)
        return;
    m_accountId = userId;
    m_generation = generation;
    m_storeRootDir = storeRootDir;
    m_blocker.clear();
    m_requiredBytes = 0;
    m_sizeReady = false;
    readJournal();
    scheduleSizeScan();
    Q_EMIT stateChanged();
}

bool StoreProtectionController::available() const
{
    return m_backend && m_backend->isAvailable() && !m_storeRootDir.isEmpty();
}

bool StoreProtectionController::canCancel() const
{
    return m_phase == QLatin1String("planned") || m_phase == QLatin1String("copied")
        || m_phase == QLatin1String("verified");
}

bool StoreProtectionController::canCleanup() const
{
    return m_phase == QLatin1String("activated")
        || m_phase == QLatin1String("cleanup_pending");
}

void StoreProtectionController::readJournal()
{
    m_phase = QStringLiteral("none");
    m_authoritativeGeneration.clear();
    m_residualPlaintextCopy = false;
    if (m_storeRootDir.isEmpty())
        return;
    const QString journalPath = matrix::app_data::migrationJournalFile(m_storeRootDir);
    if (!pathPresent(journalPath)) {
        const QString dir = matrix::app_data::resolveActiveGenerationDir(m_storeRootDir);
        if (!dir.isEmpty())
            m_authoritativeGeneration =
                dir == m_storeRootDir ? QStringLiteral("gen-1") : QFileInfo(dir).fileName();
        return;
    }
    QJsonObject journal;
    bool valid = readBoundedJsonObject(journalPath, &journal)
        && hasOnlyKeys(journal,
                       { QStringLiteral("version"), QStringLiteral("account_record_id"),
                         QStringLiteral("operation_id"), QStringLiteral("from_generation"),
                         QStringLiteral("to_generation"), QStringLiteral("phase"),
                         QStringLiteral("key_record_fingerprint") });
    QString phase;
    QString from;
    QString to;
    if (valid) {
        const QJsonValue version = journal.value(QStringLiteral("version"));
        const QJsonValue account = journal.value(QStringLiteral("account_record_id"));
        const QJsonValue operation = journal.value(QStringLiteral("operation_id"));
        const QJsonValue fromValue = journal.value(QStringLiteral("from_generation"));
        const QJsonValue toValue = journal.value(QStringLiteral("to_generation"));
        const QJsonValue phaseValue = journal.value(QStringLiteral("phase"));
        valid = version.isDouble() && version.toInt() == 1 && version.toDouble() == 1.0
            && account.isString() && validAccountRecordId(account.toString())
            && operation.isString() && validOperationId(operation.toString())
            && fromValue.isString() && toValue.isString() && phaseValue.isString()
            && matrix::app_data::isValidStoreGeneration(fromValue.toString())
            && matrix::app_data::isValidStoreGeneration(toValue.toString())
            && fromValue.toString() != toValue.toString()
            && isKnownPhase(phaseValue.toString());
        if (valid) {
            phase = phaseValue.toString();
            from = fromValue.toString();
            to = toValue.toString();
            const QJsonValue fingerprint =
                journal.value(QStringLiteral("key_record_fingerprint"));
            const bool fingerprintPresent =
                journal.contains(QStringLiteral("key_record_fingerprint"))
                && !fingerprint.isNull();
            valid = (!fingerprintPresent && !isActivatedPhase(phase))
                || (fingerprint.isString() && validKeyId(fingerprint.toString()));
        }
        if (valid) {
            QString markerGeneration;
            valid = validMarkerGeneration(m_storeRootDir, account.toString(),
                                          &markerGeneration)
                && (isActivatedPhase(phase)
                        ? (markerGeneration == from || markerGeneration == to)
                        : markerGeneration == from);
        }
    }
    if (!valid) {
        m_phase = QStringLiteral("needs_inspection");
        return;
    }
    m_phase = phase;
    m_authoritativeGeneration = isActivatedPhase(phase) ? to : from;
    if (phase == QLatin1String("activated") || phase == QLatin1String("cleanup_pending"))
        m_residualPlaintextCopy = retiredPlaintextPresent(m_storeRootDir, from);
}

void StoreProtectionController::scheduleSizeScan()
{
    if (m_storeRootDir.isEmpty()) {
        m_requiredBytes = 0;
        m_sizeReady = false;
        return;
    }
    const quint64 seq = ++m_scanSeq;
    const QString accountId = m_accountId;
    const quint64 generation = m_generation;
    const QString rootDir = m_storeRootDir;
    auto *watcher = new QFutureWatcher<quint64>(this);
    connect(watcher, &QFutureWatcher<quint64>::finished, this,
            [this, watcher, seq, accountId, generation, rootDir] {
                const quint64 bytes = watcher->result();
                watcher->deleteLater();
                if (seq != m_scanSeq || accountId != m_accountId
                    || generation != m_generation || rootDir != m_storeRootDir)
                    return;
                m_requiredBytes = bytes;
                m_sizeReady = true;
                Q_EMIT stateChanged();
            });
    watcher->setFuture(QtConcurrent::run([rootDir] { return treeBytes(rootDir); }));
}

void StoreProtectionController::ensureRequiredBytes()
{
    if (m_sizeReady || m_storeRootDir.isEmpty())
        return;
    ++m_scanSeq;
    m_requiredBytes = treeBytes(m_storeRootDir);
    m_sizeReady = true;
}

void StoreProtectionController::refresh()
{
    readJournal();
    Q_EMIT stateChanged();
}

QString StoreProtectionController::sanitizedBlocker(const QString &blocker) const
{
    static const QStringList kKnown = {
        QStringLiteral("driver_unavailable"), QStringLiteral("already_activated"),
        QStringLiteral("nothing_to_cancel"), QStringLiteral("nothing_to_clean_up"),
        QStringLiteral("disk_full"), QStringLiteral("wrong_passphrase"),
        QStringLiteral("needs_inspection"), QStringLiteral("migration_failed"),
    };
    return kKnown.contains(blocker) ? blocker : QStringLiteral("migration_failed");
}

quint64 StoreProtectionController::beginOp(OpKind kind)
{
    const quint64 token = ++m_nextToken;
    m_op = token;
    m_opKind = kind;
    m_opAccountId = m_accountId;
    m_opGeneration = m_generation;
    m_opStoreRootDir = m_storeRootDir;
    m_blocker.clear();
    return token;
}

void StoreProtectionController::complete(quint64 token, bool ok, const QString &blocker,
                                         const QString &accountId, quint64 generation,
                                         const QString &storeRootDir)
{
    if (token == 0 || token != m_op)
        return;
    const bool sameScope = accountId == m_accountId && generation == m_generation
        && storeRootDir == m_storeRootDir;
    m_op = 0;
    m_opKind = OpKind::None;
    m_opAccountId.clear();
    m_opGeneration = 0;
    m_opStoreRootDir.clear();
    if (sameScope) {
        m_blocker = ok ? QString() : sanitizedBlocker(blocker);
        readJournal();
    }
    Q_EMIT stateChanged();
}

quint64 StoreProtectionController::startMigration()
{
    if (m_op != 0)
        return m_op;
    if (!available()) {
        m_blocker = QStringLiteral("driver_unavailable");
        Q_EMIT stateChanged();
        return 0;
    }
    if (m_phase == QLatin1String("needs_inspection")) {
        m_blocker = QStringLiteral("needs_inspection");
        Q_EMIT stateChanged();
        return 0;
    }
    if (canCleanup() || isActivatedPhase(m_phase)) {
        m_blocker = QStringLiteral("already_activated");
        Q_EMIT stateChanged();
        return 0;
    }
    ensureRequiredBytes();
    const qint64 freeBytes = m_freeSpaceProvider
        ? m_freeSpaceProvider(m_storeRootDir)
        : QStorageInfo(m_storeRootDir).bytesAvailable();
    if (freeBytes >= 0 && static_cast<quint64>(freeBytes) < m_requiredBytes) {
        m_blocker = QStringLiteral("disk_full");
        Q_EMIT stateChanged();
        return 0;
    }
    const QString accountId = m_accountId;
    const quint64 generation = m_generation;
    const QString storeRootDir = m_storeRootDir;
    const quint64 token = beginOp(OpKind::Start);
    Q_EMIT stateChanged();
    m_backend->startMigration(token, [this, accountId, generation, storeRootDir](
                                     quint64 t, bool ok, const QString &b) {
        complete(t, ok, b, accountId, generation, storeRootDir);
    });
    return token;
}

void StoreProtectionController::cancelMigration()
{
    if (m_opKind == OpKind::Cancel || m_opKind == OpKind::Cleanup)
        return;
    if (!available()) {
        m_blocker = QStringLiteral("driver_unavailable");
        Q_EMIT stateChanged();
        return;
    }
    if (!canCancel()) {
        m_blocker = isActivatedPhase(m_phase) ? QStringLiteral("already_activated")
                                               : QStringLiteral("nothing_to_cancel");
        Q_EMIT stateChanged();
        return;
    }
    const QString accountId = m_accountId;
    const quint64 generation = m_generation;
    const QString storeRootDir = m_storeRootDir;
    const quint64 token = beginOp(OpKind::Cancel);
    m_backend->cancelMigration(token, [this, accountId, generation, storeRootDir](
                                      quint64 t, bool ok, const QString &b) {
        complete(t, ok, b, accountId, generation, storeRootDir);
    });
    Q_EMIT stateChanged();
}

void StoreProtectionController::finishCleanup()
{
    if (m_op != 0)
        return;
    if (!available()) {
        m_blocker = QStringLiteral("driver_unavailable");
        Q_EMIT stateChanged();
        return;
    }
    if (!canCleanup()) {
        m_blocker = QStringLiteral("nothing_to_clean_up");
        Q_EMIT stateChanged();
        return;
    }
    const QString accountId = m_accountId;
    const quint64 generation = m_generation;
    const QString storeRootDir = m_storeRootDir;
    const quint64 token = beginOp(OpKind::Cleanup);
    m_backend->finishCleanup(token, [this, accountId, generation, storeRootDir](
                                    quint64 t, bool ok, const QString &b) {
        complete(t, ok, b, accountId, generation, storeRootDir);
    });
    Q_EMIT stateChanged();
}
