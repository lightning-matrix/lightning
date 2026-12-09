#include "app/StorageController.h"

#include "storage/AppDataPaths.h"
#include "storage/PortableMode.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>

namespace {

constexpr auto kUpdatesDir = "updates";
constexpr auto kLogsDir = "logs";

// The updater stages its own downloads and the log sink owns the open rolling
// log; neither may be deleted under its owner.
const QStringList &cacheSkipNames()
{
    static const QStringList names = {QStringLiteral("updates"),
                                      QStringLiteral("logs")};
    return names;
}

// The shared temp directory is not ours to size; count only directories the
// app itself creates under mediaScratchRoot(), the same families the stale
// sweep owns.
bool ownsScratchName(const QString &name)
{
    return name.startsWith(QLatin1String("lightning-"))
        || name.startsWith(QLatin1String("review-"));
}

qint64 treeBytes(const QFileInfo &info, const QStringList &skipChildren)
{
    if (info.isSymLink())
        return 0;
    if (info.isFile())
        return info.size();
    if (!info.isDir())
        return 0;
    qint64 total = 0;
    const QDir dir(info.absoluteFilePath());
    const auto entries = dir.entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    for (const QFileInfo &entry : entries) {
        if (skipChildren.contains(entry.fileName()) && entry.isDir()
            && !entry.isSymLink())
            continue;
        total += treeBytes(entry, skipChildren);
    }
    return total;
}

qint64 scratchBytes(const QString &root)
{
    const QFileInfo top(root);
    if (root.isEmpty() || top.isSymLink() || !top.isDir())
        return 0;
    qint64 total = 0;
    const QDir dir(root);
    const auto entries = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &entry : entries) {
        if (entry.isSymLink() || !ownsScratchName(entry.fileName()))
            continue;
        total += treeBytes(entry, QStringList{});
    }
    return total;
}

void clearCacheEntries(const QString &cacheRoot)
{
    const QDir dir(cacheRoot);
    const auto entries = dir.entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    const QStringList &skip = cacheSkipNames();
    for (const QFileInfo &entry : entries) {
        if (skip.contains(entry.fileName()) && entry.isDir()
            && !entry.isSymLink())
            continue;
        if (entry.isSymLink()) {
            QFile::remove(entry.absoluteFilePath());
            continue;
        }
        if (entry.isDir())
            QDir(entry.absoluteFilePath()).removeRecursively();
        else
            QFile::remove(entry.absoluteFilePath());
    }
}

}

StorageController::StorageController(QObject *parent)
    : QObject(parent)
{
}

void StorageController::setAccountProvider(std::function<QString()> provider)
{
    m_accountProvider = std::move(provider);
}

void StorageController::setDownloadsProvider(std::function<QString()> provider)
{
    m_downloadsProvider = std::move(provider);
}

void StorageController::scan()
{
    if (m_scanning)
        return;
    const QString accountPath = m_accountProvider ? m_accountProvider() : QString();
    const QString downloadsPath = m_downloadsProvider ? m_downloadsProvider() : QString();
    const QString scratchRoot = lightning::portable::mediaScratchRoot();
    const QString cacheRoot = matrix::app_data::cacheRoot();
    m_scanning = true;
    Q_EMIT scanningChanged();
    QPointer<StorageController> self(this);
    QThreadPool::globalInstance()->start([self, accountPath, downloadsPath,
                                          scratchRoot, cacheRoot] {
        QVariantList categories;
        const auto add = [&categories](const QString &key, qint64 bytes,
                                       bool cleanable) {
            categories.append(QVariantMap{
                {QStringLiteral("key"), key},
                {QStringLiteral("bytes"), bytes},
                {QStringLiteral("cleanable"), cleanable},
            });
        };
        add(QStringLiteral("scratch"), scratchBytes(scratchRoot),
            true);
        add(QStringLiteral("cache"),
            treeBytes(QFileInfo(cacheRoot), cacheSkipNames()), true);
        add(QStringLiteral("updates"),
            treeBytes(QFileInfo(cacheRoot + QLatin1Char('/') + kUpdatesDir),
                      QStringList{}),
            false);
        add(QStringLiteral("logs"),
            treeBytes(QFileInfo(cacheRoot + QLatin1Char('/') + kLogsDir),
                      QStringList{}),
            false);
        add(QStringLiteral("account"), treeBytes(QFileInfo(accountPath), QStringList{}),
            false);
        add(QStringLiteral("downloads"),
            treeBytes(QFileInfo(downloadsPath), QStringList{}), false);
        QMetaObject::invokeMethod(QCoreApplication::instance(),
                                  [self, categories] {
                                      if (!self)
                                          return;
                                      self->m_categories = categories;
                                      Q_EMIT self->categoriesChanged();
                                      self->m_scanning = false;
                                      Q_EMIT self->scanningChanged();
                                  },
                                  Qt::QueuedConnection);
    });
}

void StorageController::cleanup(const QString &key)
{
    if (m_scanning)
        return;
    if (key != QLatin1String("scratch") && key != QLatin1String("cache")) {
        // Account data and downloads are locally unique; staged updates have
        // their own owner. Nothing here is ever deleted for them.
        Q_EMIT cleaned(key, 0, QStringLiteral("not_cleanable"));
        return;
    }
    const QString scratchRoot = lightning::portable::mediaScratchRoot();
    const QString cacheRoot = matrix::app_data::cacheRoot();
    const bool isScratch = key == QLatin1String("scratch");
    m_scanning = true;
    Q_EMIT scanningChanged();
    QPointer<StorageController> self(this);
    QThreadPool::globalInstance()->start([self, isScratch, scratchRoot, cacheRoot] {
        const auto measure = [&] {
            return isScratch ? scratchBytes(scratchRoot)
                             : treeBytes(QFileInfo(cacheRoot), cacheSkipNames());
        };
        const qint64 before = measure();
        if (isScratch) {
            // The sweep keeps directories a live process holds and unmarked
            // ones younger than an hour.
            lightning::portable::cleanStaleTempDirs();
        } else {
            clearCacheEntries(cacheRoot);
        }
        const qint64 after = measure();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, isScratch, freed = qMax<qint64>(0, before - after)] {
                if (!self)
                    return;
                Q_EMIT self->cleaned(isScratch ? QStringLiteral("scratch")
                                               : QStringLiteral("cache"),
                                     freed, QString());
                self->m_scanning = false;
                Q_EMIT self->scanningChanged();
                self->scan();
            },
            Qt::QueuedConnection);
    });
}
