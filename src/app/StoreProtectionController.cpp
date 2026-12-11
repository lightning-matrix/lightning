#include "app/StoreProtectionController.h"

#include "storage/AppDataPaths.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

namespace {

bool isActivatedPhase(const QString &phase)
{
    return phase == QLatin1String("activated") || phase == QLatin1String("cleanup_pending")
        || phase == QLatin1String("complete");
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
    m_op = 0;
    m_blocker.clear();
    readJournal();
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
    m_requiredBytes = 0;
    if (m_storeRootDir.isEmpty())
        return;
    m_requiredBytes = treeBytes(m_storeRootDir);
    const QString journalPath = matrix::app_data::migrationJournalFile(m_storeRootDir);
    QFile journalFile(journalPath);
    if (journalFile.open(QIODevice::ReadOnly) && journalFile.size() <= 64 * 1024) {
        const QJsonDocument doc = QJsonDocument::fromJson(journalFile.readAll());
        if (doc.isObject()) {
            const QJsonObject journal = doc.object();
            const QString phase = journal.value(QStringLiteral("phase")).toString();
            const QString from = journal.value(QStringLiteral("from_generation")).toString();
            const QString to = journal.value(QStringLiteral("to_generation")).toString();
            if (phase == QLatin1String("planned") || phase == QLatin1String("copied")
                || phase == QLatin1String("verified")
                || phase == QLatin1String("activated")
                || phase == QLatin1String("cleanup_pending")
                || phase == QLatin1String("complete")) {
                m_phase = phase;
                m_authoritativeGeneration = isActivatedPhase(phase) ? to : from;
                if (isActivatedPhase(phase) && phase != QLatin1String("complete")) {
                    m_residualPlaintextCopy =
                        QFileInfo::exists(QDir(m_storeRootDir)
                                              .filePath(QStringLiteral("matrix-sdk-state.sqlite3")))
                        || QFileInfo::exists(QDir(m_storeRootDir).filePath(
                               QStringLiteral("matrix-sdk-crypto.sqlite3")));
                }
            }
        }
    }
    if (m_phase == QLatin1String("none")) {
        const QString dir = matrix::app_data::resolveActiveGenerationDir(m_storeRootDir);
        if (!dir.isEmpty())
            m_authoritativeGeneration =
                dir == m_storeRootDir ? QStringLiteral("gen-1") : QFileInfo(dir).fileName();
    }
}

void StoreProtectionController::refresh()
{
    readJournal();
    Q_EMIT stateChanged();
}

void StoreProtectionController::complete(quint64 token, bool ok, const QString &blocker)
{
    if (token == 0 || token != m_op)
        return;
    m_op = 0;
    m_blocker = ok ? QString() : blocker;
    readJournal();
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
    if (canCleanup() || isActivatedPhase(m_phase)) {
        m_blocker = QStringLiteral("already_activated");
        Q_EMIT stateChanged();
        return 0;
    }
    const quint64 token = ++m_nextToken;
    m_op = token;
    m_blocker.clear();
    Q_EMIT stateChanged();
    m_backend->startMigration(token, [this](quint64 t, bool ok, const QString &b) {
        complete(t, ok, b);
    });
    return token;
}

void StoreProtectionController::cancelMigration()
{
    if (m_op != 0 || !available())
        return;
    if (!canCancel()) {
        m_blocker = isActivatedPhase(m_phase) ? QStringLiteral("already_activated")
                                              : QStringLiteral("nothing_to_cancel");
        Q_EMIT stateChanged();
        return;
    }
    const quint64 token = ++m_nextToken;
    m_op = token;
    m_backend->cancelMigration(token, [this](quint64 t, bool ok, const QString &b) {
        complete(t, ok, b);
    });
    Q_EMIT stateChanged();
}

void StoreProtectionController::finishCleanup()
{
    if (m_op != 0 || !available())
        return;
    if (!canCleanup()) {
        m_blocker = QStringLiteral("nothing_to_clean_up");
        Q_EMIT stateChanged();
        return;
    }
    const quint64 token = ++m_nextToken;
    m_op = token;
    m_backend->finishCleanup(token, [this](quint64 t, bool ok, const QString &b) {
        complete(t, ok, b);
    });
    Q_EMIT stateChanged();
}
