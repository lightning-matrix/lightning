#include "backup/PortableBackupController.h"

#include "app/LogExport.h"
#include "app/SettingsManager.h"
#include "settings/SettingsPortable.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringDecoder>
#include <QTemporaryDir>

namespace {

constexpr int kDefaultTimeoutMs = 10 * 60 * 1000;

// Mirrors rust/src/keyimport.rs::validate_export. This is a structural and
// work-factor admission check only; the SDK still authenticates and decrypts.
bool preflightKeyExport(const QByteArray &bytes, QString *category)
{
    if (bytes.size() > backup::kMaxKeyExportBytes) {
        *category = QStringLiteral("file_too_large");
        return false;
    }
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString text = decoder.decode(bytes);
    if (decoder.hasError()) {
        *category = QStringLiteral("invalid_key_file");
        return false;
    }
    QStringList lines = text.trimmed().split(QLatin1Char('\n'));
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }
    static const QString begin =
        QStringLiteral("-----BEGIN MEGOLM SESSION DATA-----");
    static const QString end =
        QStringLiteral("-----END MEGOLM SESSION DATA-----");
    if (lines.size() < 2 || lines.first() != begin || lines.last() != end) {
        *category = QStringLiteral("invalid_key_file");
        return false;
    }
    QString payload;
    for (qsizetype i = 1; i + 1 < lines.size(); ++i) {
        const QString &line = lines.at(i);
        if (line.startsWith(begin) || line.startsWith(end)) {
            *category = QStringLiteral("invalid_key_file");
            return false;
        }
        payload += line;
    }
    QByteArray packed = payload.toLatin1();
    while (packed.size() % 4 != 0)
        packed.append('=');
    const auto decoded = QByteArray::fromBase64Encoding(
        packed, QByteArray::Base64Encoding
            | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) {
        *category = QStringLiteral("invalid_key_file");
        return false;
    }
    const QByteArray raw = decoded.decoded;
    constexpr qsizetype kFixedBytes = 1 + 16 + 16 + 4 + 32;
    constexpr qsizetype kRoundsOffset = 1 + 16 + 16;
    if (raw.size() < kFixedBytes || raw.at(0) != '\x01') {
        *category = QStringLiteral("invalid_key_file");
        return false;
    }
    const uchar *roundBytes =
        reinterpret_cast<const uchar *>(raw.constData() + kRoundsOffset);
    const quint32 rounds = (quint32(roundBytes[0]) << 24)
        | (quint32(roundBytes[1]) << 16)
        | (quint32(roundBytes[2]) << 8) | quint32(roundBytes[3]);
    if (rounds == 0 || rounds > 1000000) {
        *category = QStringLiteral("unsupported_work_factor");
        return false;
    }
    if (raw.size() == kFixedBytes) {
        *category = QStringLiteral("invalid_key_file");
        return false;
    }
    return true;
}

bool parseBundleZip(const QByteArray &zip, backup::Manifest *manifest,
                    QByteArray *keys, QByteArray *settings, QString *category)
{
    lightning::logexport::ZipLimits limits;
    limits.maxArchiveBytes = backup::kMaxBundleBytes;
    limits.maxEntryBytes = backup::kMaxKeyExportBytes;
    limits.maxTotalBytes = backup::kMaxBundleBytes;
    limits.maxEntries = 3;
    limits.allowedNames = {
        QString::fromLatin1(backup::kManifestEntryName),
        QString::fromLatin1(backup::kRoomKeysEntryName),
        QString::fromLatin1(backup::kSettingsEntryName),
    };
    limits.requiredNames = {
        QString::fromLatin1(backup::kManifestEntryName),
        QString::fromLatin1(backup::kRoomKeysEntryName),
    };
    limits.perEntryBytes.insert(QString::fromLatin1(backup::kManifestEntryName),
                                backup::kMaxManifestBytes);
    limits.perEntryBytes.insert(QString::fromLatin1(backup::kRoomKeysEntryName),
                                backup::kMaxKeyExportBytes);
    limits.perEntryBytes.insert(QString::fromLatin1(backup::kSettingsEntryName),
                                backup::kMaxSettingsBytes);

    bool ok = false;
    const QList<lightning::logexport::ZipEntry> entries =
        lightning::logexport::readZip(zip, limits, nullptr, &ok);
    if (!ok || entries.size() < 2) {
        *category = QStringLiteral("invalid_bundle");
        return false;
    }

    QByteArray manifestBytes;
    for (const lightning::logexport::ZipEntry &entry : entries) {
        if (entry.name == QLatin1String(backup::kManifestEntryName))
            manifestBytes = entry.data;
        else if (entry.name == QLatin1String(backup::kRoomKeysEntryName))
            *keys = entry.data;
        else if (entry.name == QLatin1String(backup::kSettingsEntryName))
            *settings = entry.data;
        else {
            *category = QStringLiteral("invalid_bundle");
            return false;
        }
    }

    const backup::ParseResult parsed = backup::parseManifest(manifestBytes);
    if (!parsed.ok) {
        *category = parsed.error == QLatin1String("unsupported_version")
            ? QStringLiteral("unsupported_version")
            : QStringLiteral("invalid_bundle");
        return false;
    }
    *manifest = parsed.manifest;

    bool hasKeys = false;
    bool hasSettings = false;
    for (const backup::Entry &entry : parsed.manifest.entries) {
        const QByteArray *data = nullptr;
        if (entry.name == QLatin1String(backup::kRoomKeysEntryName)) {
            data = keys;
            hasKeys = true;
        } else if (entry.name == QLatin1String(backup::kSettingsEntryName)) {
            data = settings;
            hasSettings = true;
        } else {
            *category = QStringLiteral("invalid_bundle");
            return false;
        }
        if (!data || data->isEmpty() || !backup::entryMatches(entry, *data)) {
            *category = QStringLiteral("invalid_bundle");
            return false;
        }
    }
    if (!hasKeys || hasSettings != !settings->isEmpty()) {
        *category = QStringLiteral("invalid_bundle");
        return false;
    }
    return true;
}

}

PortableBackupImportAdapter::PortableBackupImportAdapter(QObject *parent)
    : PortableBackupKeyImporter(parent)
{
    m_reconcile.setInterval(250);
    connect(&m_reconcile, &QTimer::timeout, this,
            &PortableBackupImportAdapter::reconcile);
}

PortableBackupImportAdapter::~PortableBackupImportAdapter()
{
    if (m_receiptForget) {
        for (const RetiredStaging &retired : m_retiredStaging) {
            if (retired.importReceipt != 0)
                m_receiptForget(retired.importReceipt);
        }
        for (quint64 receipt : std::as_const(m_pendingReceipts))
            m_receiptForget(receipt);
    }
}

void PortableBackupImportAdapter::setBackend(CanStart canStart, Start start,
                                             Active active, Recover recover,
                                             Generation generation)
{
    m_canStart = std::move(canStart);
    m_start = std::move(start);
    m_active = std::move(active);
    m_recover = std::move(recover);
    m_handleGeneration = std::move(generation);
}

void PortableBackupImportAdapter::setRetirementReceipts(ReceiptProbe probe,
                                                        ReceiptForget forget)
{
    m_receiptProbe = std::move(probe);
    m_receiptForget = std::move(forget);
}

bool PortableBackupImportAdapter::canImport() const
{
    return m_op == 0 && m_canStart && m_canStart();
}

bool PortableBackupImportAdapter::startCrypto(quint64 controllerOp,
                                              const QByteArray &encryptedKeys,
                                              const QString &passphrase,
                                              bool authenticateOnly)
{
    if (controllerOp == 0 || m_op != 0 || !m_canStart || !m_canStart())
        return false;
    if (!m_staging || !m_staging->isValid()) {
        m_staging = std::make_unique<QTemporaryDir>(
            QDir::tempPath() + QStringLiteral("/lightning-recovery-restore-XXXXXX"));
    }
    if (!m_staging->isValid())
        return false;
    const QString path = m_staging->filePath(QStringLiteral("room-keys.txt"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const bool written = file.write(encryptedKeys) == encryptedKeys.size()
        && file.flush();
    file.close();
    if (!written) {
        QFile::remove(path);
        m_staging.reset();
        return false;
    }

    const quint64 internal = ++m_nextOp;
    m_op = internal;
    m_controllerOp = controllerOp;
    m_authenticateOnly = authenticateOnly;
    m_opGeneration = m_generation;
    m_opHandleGeneration = m_handleGeneration ? m_handleGeneration() : 0;
    m_stagingOp = internal;
    if (!m_start || !m_start(internal, path, passphrase, authenticateOnly)) {
        m_op = 0;
        m_controllerOp = 0;
        m_stagingOp = 0;
        m_staging.reset();
        return false;
    }
    m_reconcile.start();
    return true;
}

bool PortableBackupImportAdapter::startImport(quint64 opId,
                                              const QByteArray &encryptedKeys,
                                              const QString &passphrase)
{
    return startCrypto(opId, encryptedKeys, passphrase, false);
}

bool PortableBackupImportAdapter::startAuthenticate(quint64 opId,
                                                    const QByteArray &encryptedKeys,
                                                    const QString &passphrase)
{
    return startCrypto(opId, encryptedKeys, passphrase, true);
}

quint64 PortableBackupImportAdapter::startStandaloneImport(
    const QString &path, const QString &passphrase)
{
    if (path.isEmpty() || m_op != 0 || !m_canStart || !m_canStart()
        || !m_start)
        return 0;
    const quint64 internal = ++m_nextOp;
    m_op = internal;
    m_controllerOp = 0;
    m_authenticateOnly = false;
    m_opGeneration = m_generation;
    m_opHandleGeneration = m_handleGeneration ? m_handleGeneration() : 0;
    m_startingStandalone = true;
    const bool accepted = m_start(internal, path, passphrase, false);
    m_startingStandalone = false;
    if (!accepted) {
        m_op = 0;
        return 0;
    }
    m_reconcile.start();
    return internal;
}

void PortableBackupImportAdapter::retire()
{
    const quint64 retiredOp = m_op;
    if (retiredOp != 0 && m_stagingOp == retiredOp && m_staging) {
        RetiredStaging retired;
        retired.opId = retiredOp;
        retired.handleGeneration = m_opHandleGeneration;
        auto pending = m_pendingReceipts.find(retired.handleGeneration);
        if (pending != m_pendingReceipts.end()) {
            retired.importReceipt = pending.value();
            m_pendingReceipts.erase(pending);
        }
        retired.staging = std::move(m_staging);
        m_retiredStaging.push_back(std::move(retired));
    }
    const quint64 emitOp = m_controllerOp != 0 ? m_controllerOp : retiredOp;
    m_op = 0;
    m_controllerOp = 0;
    m_stagingOp = 0;
    m_opGeneration = 0;
    m_opHandleGeneration = 0;
    m_reconcile.stop();
    ++m_generation;
    if (hasReceiptWaiter())
        m_reconcile.start();
    if (retiredOp != 0)
        Q_EMIT failed(emitOp, QStringLiteral("retired"));
}

void PortableBackupImportAdapter::releaseRetired(quint64 handleGeneration,
                                                bool importJoined,
                                                quint64 importReceipt)
{
    if (handleGeneration == 0)
        return;
    if (!importJoined && importReceipt == 0)
        return;
    bool matched = false;
    for (auto it = m_retiredStaging.begin(); it != m_retiredStaging.end();) {
        if (it->handleGeneration != handleGeneration) {
            ++it;
            continue;
        }
        matched = true;
        if (importJoined) {
            if (it->importReceipt != 0 && m_receiptForget)
                m_receiptForget(it->importReceipt);
            it = m_retiredStaging.erase(it);
            continue;
        }
        it->importReceipt = importReceipt;
        ++it;
    }
    if (!importJoined && !matched)
        m_pendingReceipts.insert(handleGeneration, importReceipt);
    if (hasReceiptWaiter() || !m_pendingReceipts.isEmpty())
        m_reconcile.start();
}

void PortableBackupImportAdapter::releaseCompletedReceipts()
{
    if (!m_receiptProbe)
        return;
    for (auto it = m_pendingReceipts.begin(); it != m_pendingReceipts.end();) {
        if (m_receiptProbe(it.value())) {
            if (m_receiptForget)
                m_receiptForget(it.value());
            it = m_pendingReceipts.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_retiredStaging.begin(); it != m_retiredStaging.end();) {
        if (it->importReceipt != 0 && m_receiptProbe(it->importReceipt)) {
            if (m_receiptForget)
                m_receiptForget(it->importReceipt);
            it = m_retiredStaging.erase(it);
        } else {
            ++it;
        }
    }
}

bool PortableBackupImportAdapter::hasReceiptWaiter() const
{
    if (!m_pendingReceipts.isEmpty())
        return true;
    for (const RetiredStaging &retired : m_retiredStaging) {
        if (retired.importReceipt != 0)
            return true;
    }
    return false;
}

void PortableBackupImportAdapter::cleanupStaging(quint64 opId)
{
    if (m_stagingOp == opId) {
        m_staging.reset();
        m_stagingOp = 0;
    }
    for (auto it = m_retiredStaging.begin(); it != m_retiredStaging.end();) {
        if (it->opId == opId) {
            if (it->importReceipt != 0 && m_receiptForget)
                m_receiptForget(it->importReceipt);
            it = m_retiredStaging.erase(it);
        } else {
            ++it;
        }
    }
}

void PortableBackupImportAdapter::emitTerminal(
    quint64 emitOp, bool ok, bool authentication, int imported, int total,
    int affectedRooms, const QStringList &roomIds, const QString &category)
{
    if (emitOp == 0)
        return;
    if (authentication) {
        if (ok)
            Q_EMIT authenticated(emitOp);
        else
            Q_EMIT authenticationFailed(emitOp, category);
        return;
    }
    if (ok)
        Q_EMIT finished(emitOp, imported, total, affectedRooms, roomIds);
    else
        Q_EMIT failed(emitOp, category);
}

void PortableBackupImportAdapter::settleTerminal(
    quint64 opId, const PortableBackupImportTerminal &terminal)
{
    if (opId == 0)
        return;
    if (m_startingStandalone && opId == m_op) {
        // The caller records the returned operation id after dispatch unwinds.
        QMetaObject::invokeMethod(this, [this, opId, terminal] {
            settleTerminal(opId, terminal);
        }, Qt::QueuedConnection);
        return;
    }
    if (opId != m_op || m_op == 0) {
        // A retired operation's terminal proves its reader has stopped, but it
        // must not touch the current operation.
        for (auto it = m_retiredStaging.begin(); it != m_retiredStaging.end();) {
            if (it->opId == opId) {
                if (it->importReceipt != 0 && m_receiptForget)
                    m_receiptForget(it->importReceipt);
                it = m_retiredStaging.erase(it);
            } else {
                ++it;
            }
        }
        return;
    }
    const quint64 controllerOp = m_controllerOp;
    const quint64 emitOp = controllerOp != 0 ? controllerOp : opId;
    cleanupStaging(opId);
    m_op = 0;
    m_controllerOp = 0;
    m_authenticateOnly = false;
    m_opGeneration = 0;
    if (hasReceiptWaiter())
        m_reconcile.start();
    else
        m_reconcile.stop();
    emitTerminal(emitOp, terminal.ok, terminal.authentication,
                 terminal.imported, terminal.total, terminal.affectedRooms,
                 terminal.roomIds, terminal.category);
}

void PortableBackupImportAdapter::backendStarted(quint64 opId)
{
    if (m_op == 0 || opId != m_op)
        return;
    if (m_startingStandalone) {
        QMetaObject::invokeMethod(this, [this, opId] {
            backendStarted(opId);
        }, Qt::QueuedConnection);
        return;
    }
    const quint64 emitOp = m_controllerOp != 0 ? m_controllerOp : m_op;
    Q_EMIT started(emitOp);
}

void PortableBackupImportAdapter::backendProgress(quint64 opId, int imported,
                                                  int total)
{
    if (m_op == 0 || opId != m_op)
        return;
    if (m_startingStandalone) {
        QMetaObject::invokeMethod(this, [this, opId, imported, total] {
            backendProgress(opId, imported, total);
        }, Qt::QueuedConnection);
        return;
    }
    const quint64 emitOp = m_controllerOp != 0 ? m_controllerOp : m_op;
    Q_EMIT progress(emitOp, imported, total);
}

void PortableBackupImportAdapter::backendFinished(quint64 opId, int imported,
                                                  int total, int affectedRooms,
                                                  const QStringList &roomIds)
{
    PortableBackupImportTerminal terminal;
    terminal.valid = true;
    terminal.ok = true;
    terminal.imported = imported;
    terminal.total = total;
    terminal.affectedRooms = affectedRooms;
    terminal.roomIds = roomIds;
    settleTerminal(opId, terminal);
}

void PortableBackupImportAdapter::backendFailed(quint64 opId,
                                                const QString &category)
{
    PortableBackupImportTerminal terminal;
    terminal.valid = true;
    terminal.ok = false;
    terminal.category = category;
    settleTerminal(opId, terminal);
}

void PortableBackupImportAdapter::backendAuthFinished(quint64 opId)
{
    PortableBackupImportTerminal terminal;
    terminal.valid = true;
    terminal.ok = true;
    terminal.authentication = true;
    settleTerminal(opId, terminal);
}

void PortableBackupImportAdapter::backendAuthFailed(quint64 opId,
                                                    const QString &category)
{
    PortableBackupImportTerminal terminal;
    terminal.valid = true;
    terminal.ok = false;
    terminal.authentication = true;
    terminal.category = category;
    settleTerminal(opId, terminal);
}

void PortableBackupImportAdapter::reconcile()
{
    releaseCompletedReceipts();
    if (m_op == 0) {
        if (!hasReceiptWaiter())
            m_reconcile.stop();
        return;
    }
    if (m_recover) {
        const PortableBackupImportTerminal terminal = m_recover(m_op);
        if (terminal.valid) {
            settleTerminal(m_op, terminal);
            return;
        }
    }
    if (m_active && !m_active()) {
        PortableBackupImportTerminal terminal;
        terminal.valid = true;
        terminal.ok = false;
        terminal.authentication = m_authenticateOnly;
        terminal.category = QStringLiteral("terminal_lost");
        settleTerminal(m_op, terminal);
        return;
    }
    for (auto it = m_retiredStaging.begin(); it != m_retiredStaging.end();) {
        if (!m_recover)
            break;
        const PortableBackupImportTerminal terminal = m_recover(it->opId);
        if (terminal.valid) {
            if (it->importReceipt != 0 && m_receiptForget)
                m_receiptForget(it->importReceipt);
            it = m_retiredStaging.erase(it);
        } else {
            ++it;
        }
    }
}

PortableBackupController::PortableBackupController(QObject *parent)
    : QObject(parent)
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this,
            &PortableBackupController::onTimeout);
}

void PortableBackupController::setImporter(PortableBackupKeyImporter *importer)
{
    if (m_importer == importer)
        return;
    if (m_importer)
        m_importer->disconnect(this);
    m_importer = importer;
    if (m_importer) {
        connect(m_importer, &PortableBackupKeyImporter::started, this,
                &PortableBackupController::onImportStarted);
        connect(m_importer, &PortableBackupKeyImporter::progress, this,
                &PortableBackupController::onImportProgress);
        connect(m_importer, &PortableBackupKeyImporter::finished, this,
                &PortableBackupController::onImportFinished);
        connect(m_importer, &PortableBackupKeyImporter::failed, this,
                &PortableBackupController::onImportFailed);
        connect(m_importer, &PortableBackupKeyImporter::authenticated, this,
                &PortableBackupController::onAuthenticated);
        connect(m_importer, &PortableBackupKeyImporter::authenticationFailed, this,
                &PortableBackupController::onAuthenticationFailed);
    }
}

void PortableBackupController::setSettings(SettingsManager *settings)
{
    m_settings = settings;
}

void PortableBackupController::setSettingsApplier(SettingsApplier applier)
{
    m_settingsApplier = std::move(applier);
}

void PortableBackupController::setKeyPreflight(KeyPreflight preflight)
{
    m_keyPreflight = std::move(preflight);
}

void PortableBackupController::setAccountId(const QString &accountId)
{
    if (m_accountId == accountId)
        return;
    // An accepted SDK import cannot be pointed at the next account, and a
    // preview is only valid for the account that opened it.
    m_timeout.stop();
    ++m_generation;
    m_accountId = accountId;
    resetState();
    Q_EMIT changed();
}

void PortableBackupController::setImportTimeoutMs(int ms)
{
    m_timeout.setInterval(ms > 0 ? ms : kDefaultTimeoutMs);
}

bool PortableBackupController::loadBundle(const QString &path, QString *category)
{
    const QFileInfo info(path);
    if (!info.isFile()) {
        *category = QStringLiteral("read_failed");
        return false;
    }
    if (info.size() > backup::kMaxBundleBytes) {
        *category = QStringLiteral("too_large");
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *category = QStringLiteral("read_failed");
        return false;
    }
    const QByteArray bytes = file.read(backup::kMaxBundleBytes + 1);
    if (file.error() != QFileDevice::NoError) {
        *category = QStringLiteral("read_failed");
        return false;
    }
    if (bytes.size() > backup::kMaxBundleBytes) {
        *category = QStringLiteral("too_large");
        return false;
    }
    return parseBundleZip(bytes, &m_manifest, &m_keyBytes, &m_settingsBytes,
                          category);
}

bool PortableBackupController::preview(const QUrl &fileUrl)
{
    if (busy() || !m_keySettled)
        return false;
    m_timeout.stop();
    resetState();

    if (m_accountId.isEmpty()) {
        setError(QStringLiteral("no_account"));
        return false;
    }
    if (!fileUrl.isValid() || !fileUrl.isLocalFile()) {
        setError(QStringLiteral("read_failed"));
        return false;
    }
    const QString path = fileUrl.toLocalFile();
    if (path.isEmpty()) {
        setError(QStringLiteral("read_failed"));
        return false;
    }

    QString category;
    if (!loadBundle(path, &category)) {
        setError(category);
        return false;
    }
    const bool keysAdmissible = m_keyPreflight
        ? m_keyPreflight(m_keyBytes, &category)
        : preflightKeyExport(m_keyBytes, &category);
    if (!keysAdmissible) {
        setError(category);
        return false;
    }

    if (!m_settingsBytes.isEmpty()) {
        const QVariantMap current = m_settings
            ? settingsport::readSettings(m_settings, settingsport::Export)
            : QVariantMap();
        m_preview = backup::previewSettings(m_settingsBytes, current);
        if (!m_preview.ok) {
            setError(QStringLiteral("settings_invalid"));
            return false;
        }
        if (m_preview.newerVersion) {
            setError(QStringLiteral("settings_unsupported"));
            return false;
        }
        m_changes.clear();
        for (const settingsport::Change &change : m_preview.changes) {
            QVariantMap item;
            item.insert(QStringLiteral("name"), change.name);
            item.insert(QStringLiteral("group"), change.group);
            item.insert(QStringLiteral("from"), change.from);
            item.insert(QStringLiteral("to"), change.to);
            m_changes.append(item);
        }
    }

    m_previewReady = true;
    m_previewAccountId = m_accountId;
    m_previewGeneration = m_generation;
    m_state = QStringLiteral("previewed");
    m_keyState = QStringLiteral("none");
    m_settingsState = QStringLiteral("none");
    m_message = tr("The manifest and portable settings are readable without "
                   "the passphrase; only the room keys are encrypted.");
    Q_EMIT changed();
    return true;
}

bool PortableBackupController::confirm(const QString &passphrase, bool importKeys,
                                       bool applySettings)
{
    if (!m_previewReady) {
        setError(QStringLiteral("no_preview"));
        return false;
    }
    if (!runMatches()) {
        setError(QStringLiteral("account_changed"));
        return false;
    }
    if (busy())
        return false;
    if (!m_keySettled) {
        m_message = tr("A room-key import is already in progress.");
        Q_EMIT changed();
        return false;
    }
    if (!importKeys && !applySettings) {
        m_message = tr("Choose whether to restore room keys, portable settings, "
                       "or both.");
        Q_EMIT changed();
        return false;
    }
    if (applySettings && m_settingsBytes.isEmpty()) {
        m_settingsState = QStringLiteral("unavailable");
        m_settingsMessage =
            tr("This recovery bundle has no portable settings to restore.");
        m_message = m_settingsMessage;
        Q_EMIT changed();
        return false;
    }
    if (applySettings && !importKeys && passphrase.isEmpty()) {
        m_settingsState = QStringLiteral("failed");
        m_settingsMessage =
            tr("Enter the key-file passphrase to authenticate the bundle.");
        m_state = QStringLiteral("failed");
        m_message = m_settingsMessage;
        Q_EMIT changed();
        return false;
    }
    if (importKeys && (!m_importer || !m_importer->canImport())) {
        m_keyState = QStringLiteral("failed");
        m_keyMessage = m_importer ? tr("Room-key import is not available here.")
                                  : tr("Restoring room keys needs the Matrix SDK backend.");
        if (applySettings)
            skipRequestedSettings();
        m_state = QStringLiteral("failed");
        m_message = m_keyMessage;
        Q_EMIT changed();
        return false;
    }

    m_keyOp = ++m_nextOp;
    m_runAccountId = m_accountId;
    m_runGeneration = m_generation;
    m_keySettled = !importKeys;
    m_keyDetached = false;
    m_settingsDetached = false;
    m_keyImported = 0;
    m_keyTotal = 0;
    m_keyAffected = 0;
    m_keyMessage.clear();
    m_settingsMessage.clear();
    m_message.clear();
    m_keyState = importKeys ? QStringLiteral("importing")
                            : QStringLiteral("skipped");
    m_settingsState = applySettings
        ? (importKeys ? QStringLiteral("none") : QStringLiteral("authenticating"))
        : QStringLiteral("skipped");

    if (importKeys) {
        m_state = QStringLiteral("importing");
        m_timeout.start(m_timeout.interval() > 0 ? m_timeout.interval()
                                                 : kDefaultTimeoutMs);
        if (!m_importer->startImport(m_keyOp, m_keyBytes, passphrase)) {
            m_timeout.stop();
            m_keySettled = true;
            m_keyState = QStringLiteral("failed");
            m_keyMessage = tr("A room-key import is already in progress.");
            if (m_settingsState == QLatin1String("none")) {
                m_settingsState = QStringLiteral("skipped");
                m_settingsMessage =
                    tr("The key import failed, so portable settings were not "
                       "changed.");
            }
            m_state = QStringLiteral("failed");
            m_message = m_keyMessage;
            Q_EMIT changed();
            return false;
        }
        Q_EMIT changed();
        return true;
    }

    m_state = QStringLiteral("authenticating");
    m_timeout.start(m_timeout.interval() > 0 ? m_timeout.interval()
                                             : kDefaultTimeoutMs);
    if (!m_importer || !m_importer->startAuthenticate(m_keyOp, m_keyBytes,
                                                       passphrase)) {
        m_timeout.stop();
        m_settingsState = QStringLiteral("skipped");
        m_settingsMessage =
            tr("The key file could not be authenticated, so portable settings "
               "were not changed.");
        m_state = QStringLiteral("failed");
        m_message = m_settingsMessage;
        Q_EMIT changed();
        return false;
    }
    Q_EMIT changed();
    return true;
}

void PortableBackupController::cancel()
{
    if (!m_keySettled) {
        if (m_keyState != QLatin1String("importing"))
            return;
        m_timeout.stop();
        m_keyDetached = true;
        m_keyState = QStringLiteral("indeterminate");
        skipRequestedSettings();
        m_state = QStringLiteral("canceled");
        m_message = tr("Restoring was canceled. The room-key import may still "
                       "finish; it will not be retried and portable settings "
                       "were not changed.");
        Q_EMIT changed();
        return;
    }
    if (m_settingsState == QLatin1String("authenticating")) {
        m_timeout.stop();
        m_settingsDetached = true;
        skipRequestedSettings();
        m_state = QStringLiteral("canceled");
        m_message = tr("Restoring was canceled. Authentication may still "
                       "finish; portable settings were not changed.");
        Q_EMIT changed();
        return;
    }
    clear();
}

void PortableBackupController::clear()
{
    if (busy() || !m_keySettled) {
        cancel();
        return;
    }
    resetState();
    Q_EMIT changed();
}

bool PortableBackupController::runMatches() const
{
    return !m_accountId.isEmpty() && m_accountId == m_previewAccountId
        && m_generation == m_previewGeneration;
}

bool PortableBackupController::applySettingsNow()
{
    if (m_settingsBytes.isEmpty()) {
        m_settingsState = QStringLiteral("unavailable");
        m_settingsMessage =
            tr("This recovery bundle has no portable settings to restore.");
        m_state = QStringLiteral("failed");
        m_message = m_settingsMessage;
        return false;
    }

    const bool noChanges = m_settings
        ? settingsport::diff(
              settingsport::readSettings(m_settings, settingsport::Export),
              m_preview.document.settings).isEmpty()
        : m_preview.changes.isEmpty();
    if (noChanges) {
        m_settingsState = QStringLiteral("unchanged");
        m_settingsMessage =
            tr("Portable settings already match this recovery bundle.");
        if (m_keyState == QLatin1String("success")) {
            m_state = QStringLiteral("success");
            m_message = tr("Room keys were imported; the portable settings "
                           "already matched.");
        } else if (m_keyState == QLatin1String("unchanged")) {
            m_state = QStringLiteral("unchanged");
            m_message = tr("No new room keys were imported and the portable "
                           "settings already matched.");
        } else {
            m_state = QStringLiteral("unchanged");
            m_message = m_settingsMessage;
        }
        return true;
    }

    QStringList failed;
    if (m_settingsApplier) {
        failed = m_settingsApplier(m_preview.document.settings);
    } else if (m_settings) {
        failed = settingsport::writeSettings(m_settings, m_preview.document.settings);
    } else {
        m_settingsState = QStringLiteral("failed");
        m_settingsMessage =
            tr("Portable settings cannot be restored in this build.");
        m_state = QStringLiteral("failed");
        m_message = m_settingsMessage;
        return false;
    }

    if (!failed.isEmpty()) {
        m_settingsState = QStringLiteral("failed");
        m_settingsMessage = tr("Could not apply %1.").arg(failed.first());
        if (m_keyState == QLatin1String("success")) {
            m_state = QStringLiteral("partial");
            m_message = tr("Room keys were imported, but the portable settings "
                           "could not be fully restored.");
        } else {
            m_state = QStringLiteral("failed");
            m_message = m_settingsMessage;
        }
        return false;
    }

    m_settingsState = QStringLiteral("applied");
    m_settingsMessage = tr("Portable settings were restored.");
    if (m_keyState == QLatin1String("success")) {
        m_state = QStringLiteral("success");
        m_message = tr("Room keys and portable settings were restored.");
    } else if (m_keyState == QLatin1String("unchanged")) {
        m_state = QStringLiteral("success");
        m_message = tr("Portable settings were restored; no new room keys were "
                       "imported.");
    } else {
        m_state = QStringLiteral("success");
        m_message = tr("Portable settings were restored.");
    }
    return true;
}

void PortableBackupController::setKeySettled(bool ok, int imported, int total,
                                             int affectedRooms)
{
    m_keySettled = true;
    m_keyDetached = false;
    m_keyImported = imported;
    m_keyTotal = total;
    m_keyAffected = affectedRooms;
    if (!ok) {
        m_keyState = QStringLiteral("failed");
        return;
    }
    m_keyState = imported > 0 ? QStringLiteral("success")
                              : QStringLiteral("unchanged");
    if (imported == 0)
        m_keyMessage = tr("No new room keys were imported.");
}

void PortableBackupController::onImportStarted(quint64 opId)
{
    if (opId != m_keyOp || m_keySettled)
        return;
    Q_EMIT changed();
}

void PortableBackupController::onImportProgress(quint64 opId, int imported,
                                                int total)
{
    if (opId != m_keyOp || m_keySettled)
        return;
    m_keyImported = imported;
    m_keyTotal = total;
    Q_EMIT changed();
}

void PortableBackupController::onImportFinished(quint64 opId, int imported,
                                                int total, int affectedRooms,
                                                const QStringList &roomIds)
{
    Q_UNUSED(roomIds);
    if (opId != m_keyOp || m_keySettled)
        return;
    m_timeout.stop();

    if (m_keyDetached) {
        m_keySettled = true;
        m_keyDetached = false;
        m_keyImported = imported;
        m_keyTotal = total;
        m_keyAffected = affectedRooms;
        m_keyState = imported > 0 ? QStringLiteral("success")
                                  : QStringLiteral("unchanged");
        m_keyMessage = imported > 0
            ? tr("Room keys were imported after the result was no longer being "
                 "waited for; portable settings were not changed.")
            : tr("No new room keys were imported after the result was no longer "
                 "being waited for; portable settings were not changed.");
        Q_EMIT changed();
        return;
    }

    setKeySettled(true, imported, total, affectedRooms);
    if (m_settingsState == QLatin1String("none"))
        applySettingsNow();
    else {
        m_state = m_keyState == QLatin1String("success")
            ? QStringLiteral("success")
            : QStringLiteral("unchanged");
        m_message = m_keyState == QLatin1String("success")
            ? tr("Room keys were imported.")
            : tr("No new room keys were imported.");
    }
    Q_EMIT changed();
}

void PortableBackupController::onImportFailed(quint64 opId,
                                              const QString &category)
{
    if (opId != m_keyOp || m_keySettled)
        return;
    m_timeout.stop();

    m_keySettled = true;
    m_keyState = QStringLiteral("failed");
    m_keyMessage = category == QLatin1String("bad_passphrase")
        ? tr("The passphrase is incorrect or the key export is corrupted.")
        : category == QLatin1String("invalid_file")
            ? tr("The selected file is not a supported encrypted Matrix "
                 "room-key export.")
            : category == QLatin1String("read_failed")
                ? tr("Lightning could not read the room-key file in this bundle.")
                : category == QLatin1String("file_too_large")
                    ? tr("The room-key file in this bundle is too large.")
                    : category == QLatin1String("unsupported_work_factor")
                        ? tr("The room-key file asks for an unsupported amount "
                             "of key-derivation work.")
                        : category == QLatin1String("already_running")
                            ? tr("A room-key import is already in progress.")
                            : category == QLatin1String("not_signed_in")
                                ? tr("Not signed in.")
                                : tr("The room-key import failed.");

    if (m_keyDetached) {
        m_keyDetached = false;
        Q_EMIT changed();
        return;
    }

    if (m_settingsState == QLatin1String("none")) {
        m_settingsState = QStringLiteral("skipped");
        m_settingsMessage = category == QLatin1String("bad_passphrase")
            ? tr("The passphrase is incorrect, so portable settings were not "
                 "changed.")
            : tr("The key import failed, so portable settings were not changed.");
    }
    m_state = QStringLiteral("failed");
    m_message = m_keyMessage;
    Q_EMIT changed();
}

void PortableBackupController::onAuthenticated(quint64 opId)
{
    if (opId != m_keyOp || m_settingsState != QLatin1String("authenticating"))
        return;
    m_timeout.stop();
    if (m_settingsDetached) {
        m_settingsState = QStringLiteral("skipped");
        Q_EMIT changed();
        return;
    }
    m_settingsState = QStringLiteral("none");
    applySettingsNow();
    Q_EMIT changed();
}

void PortableBackupController::onAuthenticationFailed(quint64 opId,
                                                      const QString &category)
{
    if (opId != m_keyOp || m_settingsState != QLatin1String("authenticating"))
        return;
    m_timeout.stop();
    if (m_settingsDetached) {
        m_settingsState = QStringLiteral("skipped");
        Q_EMIT changed();
        return;
    }
    m_settingsState = QStringLiteral("skipped");
    m_settingsMessage = category == QLatin1String("bad_passphrase")
        ? tr("The passphrase is incorrect, so portable settings were not changed.")
        : category == QLatin1String("terminal_lost")
            ? tr("Authentication did not report a result, so portable settings "
                 "were not changed.")
            : tr("The key file could not be authenticated, so portable settings "
                 "were not changed.");
    m_state = QStringLiteral("failed");
    m_message = m_settingsMessage;
    Q_EMIT changed();
}

void PortableBackupController::onTimeout()
{
    if (m_settingsState == QLatin1String("authenticating")) {
        m_settingsDetached = true;
        skipRequestedSettings();
        m_state = QStringLiteral("timed_out");
        m_message = tr("Authentication did not finish in time. Its outcome is "
                       "unknown until it completes; it will not be retried and "
                       "portable settings were not changed.");
        Q_EMIT changed();
        return;
    }
    if (m_keyState != QLatin1String("importing") || m_keySettled)
        return;
    m_keyDetached = true;
    m_keyState = QStringLiteral("indeterminate");
    skipRequestedSettings();
    m_state = QStringLiteral("timed_out");
    m_message = tr("The room-key import did not finish in time. Its outcome is "
                   "unknown until it completes; it will not be retried and "
                   "portable settings were not changed.");
    Q_EMIT changed();
}

void PortableBackupController::skipRequestedSettings()
{
    if (m_settingsState != QLatin1String("none")
        && m_settingsState != QLatin1String("authenticating"))
        return;
    m_settingsState = QStringLiteral("skipped");
    m_settingsMessage = tr("Portable settings were not changed.");
}

void PortableBackupController::resetState()
{
    m_previewReady = false;
    m_manifest = {};
    m_keyBytes.clear();
    m_settingsBytes.clear();
    m_preview = {};
    m_changes.clear();
    m_state = QStringLiteral("idle");
    m_keyState = QStringLiteral("none");
    m_settingsState = QStringLiteral("none");
    m_message.clear();
    m_keyMessage.clear();
    m_settingsMessage.clear();
    m_keyOp = 0;
    m_runAccountId.clear();
    m_runGeneration = 0;
    m_keySettled = true;
    m_keyDetached = false;
    m_settingsDetached = false;
    m_keyImported = 0;
    m_keyTotal = 0;
    m_keyAffected = 0;
}

void PortableBackupController::setError(const QString &category)
{
    m_previewReady = false;
    m_manifest = {};
    m_keyBytes.clear();
    m_settingsBytes.clear();
    m_preview = {};
    m_changes.clear();
    m_keyState = QStringLiteral("none");
    m_settingsState = QStringLiteral("none");
    m_state = QStringLiteral("invalid");
    m_message = category == QLatin1String("too_large")
        ? tr("The recovery bundle is larger than the supported 64 MiB.")
        : category == QLatin1String("read_failed")
            ? tr("Lightning could not read the selected recovery bundle.")
            : category == QLatin1String("unsupported_version")
                ? tr("This recovery bundle uses a newer format that this "
                     "version cannot open.")
                : category == QLatin1String("settings_invalid")
                    ? tr("The portable settings in this bundle are not valid.")
                    : category == QLatin1String("settings_unsupported")
                        ? tr("The portable settings in this bundle come from a "
                             "newer Lightning version.")
                        : category == QLatin1String("invalid_key_file")
                            ? tr("The room-key file in this bundle is not a "
                                 "valid encrypted Matrix export.")
                            : category == QLatin1String("unsupported_work_factor")
                                ? tr("The room-key file asks for an unsupported "
                                     "amount of key-derivation work.")
                                : category == QLatin1String("file_too_large")
                                    ? tr("The room-key file in this bundle is "
                                         "too large.")
                                    : category == QLatin1String("no_account")
                            ? tr("Sign in before restoring a recovery bundle.")
                            : category == QLatin1String("no_preview")
                                ? tr("Open a recovery bundle first.")
                                : category == QLatin1String("account_changed")
                                    ? tr("The account changed. Open the recovery "
                                         "bundle again.")
                                    : category == QLatin1String("nothing_selected")
                                        ? tr("Choose whether to restore room keys, "
                                             "portable settings, or both.")
                                        : tr("The selected file is not a valid "
                                             "Lightning recovery bundle.");
    if (category == QLatin1String("account_changed"))
        m_state = QStringLiteral("invalid");
    Q_EMIT changed();
}
