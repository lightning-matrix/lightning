#include "app/DownloadsController.h"

#include "app/FileChooser.h"
#include "app/FileLauncher.h"
#include "app/SandboxEnvironment.h"
#include "app/SaveNaming.h"
#include "app/SettingsManager.h"
#include "media/MediaBridge.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

namespace {
Q_LOGGING_CATEGORY(lcDownloads, "lightning.files.downloads")

constexpr int kMaxFinishedItems = 6;

bool isUnder(const QString &path, const QString &root)
{
    if (root.isEmpty() || path.isEmpty())
        return false;
    const QString r = QDir::cleanPath(root);
    if (r == QLatin1String("/"))
        return path.startsWith(QLatin1Char('/'));
    return path == r || path.startsWith(r + QLatin1Char('/'));
}

QStringList pathForms(const QString &path)
{
    QStringList forms;
    if (path.isEmpty())
        return forms;
    const QString clean = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    forms << clean;
    QString probe = clean;
    QString tail;
    while (!probe.isEmpty()) {
        const QString canonical = QFileInfo(probe).canonicalFilePath();
        if (!canonical.isEmpty()) {
            const QString resolved = tail.isEmpty()
                ? canonical
                : QDir::cleanPath(canonical + QLatin1Char('/') + tail);
            if (!forms.contains(resolved))
                forms << resolved;
            break;
        }
        if (probe == QLatin1String("/"))
            break;
        const qsizetype slash = probe.lastIndexOf(QLatin1Char('/'));
        const QString leaf = probe.mid(slash + 1);
        tail = tail.isEmpty() ? leaf : leaf + QLatin1Char('/') + tail;
        probe = slash <= 0 ? QStringLiteral("/") : probe.left(slash);
    }
    return forms;
}

QString decidingForm(const QString &path)
{
    const QStringList forms = pathForms(path);
    return forms.isEmpty() ? QString() : forms.constLast();
}

bool reservedFromHostGrant(const QString &path)
{
    static const QStringList reserved{
        QStringLiteral("/app"),  QStringLiteral("/usr"),
        QStringLiteral("/proc"), QStringLiteral("/sys"),
        QStringLiteral("/dev"),  QStringLiteral("/tmp"),
        QStringLiteral("/etc"),  QStringLiteral("/root"),
        QStringLiteral("/boot"), QStringLiteral("/bin"),
        QStringLiteral("/sbin")};
    for (const QString &r : reserved) {
        if (isUnder(path, r))
            return true;
    }
    if (path.startsWith(QLatin1String("/lib")))
        return true;
    if (isUnder(path, QStringLiteral("/var"))
        && !isUnder(path, QStringLiteral("/var/home")))
        return true;
    if (isUnder(path, QStringLiteral("/run"))
        && !isUnder(path, QStringLiteral("/run/media")))
        return true;
    return false;
}

bool anyUnder(const QStringList &forms, const QString &root)
{
    if (root.isEmpty())
        return false;
    const QStringList roots = pathForms(root);
    for (const QString &form : forms) {
        for (const QString &r : roots) {
            if (isUnder(form, r))
                return true;
        }
    }
    return false;
}
}

bool DownloadsController::sandboxBlocksDownloads(const Sandbox &sandbox)
{
    if (sandbox.snap)
        return true;
    if (!sandbox.flatpak)
        return false;
    const QStringList entries =
        sandbox.flatpakFilesystems.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    bool writable = false;
    for (QString entry : entries) {
        entry = entry.trimmed();
        if (entry.isEmpty() || entry.startsWith(QLatin1Char('!')))
            continue;
        const QString base = entry.section(QLatin1Char(':'), 0, 0);
        const QString mode = entry.section(QLatin1Char(':'), 1);
        if (mode == QLatin1String("ro"))
            continue;
        if (base == QLatin1String("host") || base == QLatin1String("home")
            || base == QLatin1String("xdg-download"))
            writable = true;
    }
    for (QString entry : entries) {
        entry = entry.trimmed();
        if (entry == QLatin1String("!xdg-download")
            || entry == QLatin1String("!home")
            || entry == QLatin1String("!host"))
            writable = false;
    }
    return !writable;
}

bool DownloadsController::pathReachesHost(const Sandbox &sandbox,
                                          const QString &path)
{
    if (path.isEmpty())
        return false;
    if (!sandbox.flatpak)
        return true;
    const QString canonical = decidingForm(path);
    const QStringList forms{canonical};
    if (savenaming::isDocumentPortalPath(canonical))
        return true;
    if (!sandbox.appId.isEmpty() && !sandbox.home.isEmpty()
        && anyUnder(forms, sandbox.home + QStringLiteral("/.var/app/")
                               + sandbox.appId))
        return true;

    const QStringList entries =
        sandbox.flatpakFilesystems.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    QStringList negated;
    for (QString entry : entries) {
        entry = entry.trimmed();
        if (entry.startsWith(QLatin1Char('!')))
            negated << entry.mid(1).section(QLatin1Char(':'), 0, 0);
    }
    for (QString entry : entries) {
        entry = entry.trimmed();
        if (entry.isEmpty() || entry.startsWith(QLatin1Char('!')))
            continue;
        const QString base = entry.section(QLatin1Char(':'), 0, 0);
        const QString mode = entry.section(QLatin1Char(':'), 1);
        if (mode == QLatin1String("ro") || negated.contains(base))
            continue;
        QString root;
        if (base == QLatin1String("host")) {
            if (!reservedFromHostGrant(canonical))
                return true;
            continue;
        } else if (base == QLatin1String("home") || base == QLatin1String("~")) {
            root = sandbox.home;
        } else if (base.startsWith(QLatin1String("xdg-"))) {
            const QString name = base.section(QLatin1Char('/'), 0, 0);
            const QString sub = base.section(QLatin1Char('/'), 1);
            const QString dir = sandbox.xdgDirs.value(name);
            if (dir.isEmpty())
                continue;
            root = sub.isEmpty() ? dir : dir + QLatin1Char('/') + sub;
        } else if (base.startsWith(QLatin1String("~/"))) {
            if (sandbox.home.isEmpty())
                continue;
            root = sandbox.home + base.mid(1);
        } else if (base.startsWith(QLatin1Char('/'))) {
            root = base;
        } else {
            continue;
        }
        if (anyUnder(forms, root))
            return true;
    }
    return false;
}

DownloadsController::Sandbox DownloadsController::hostSandbox()
{
    return hostSandbox(sandboxenv::flatpakInfoPath());
}

DownloadsController::Sandbox DownloadsController::hostSandbox(
    const QString &flatpakInfoPath)
{
    Sandbox sandbox;
#if defined(Q_OS_LINUX)
    // For this decision the CONTENTS of /.flatpak-info are authoritative and
    // the environment only a hint: a $FLATPAK_ID leaked into a native process
    // must not refuse its every save. The file is opened, never stat-gated
    // (SandboxEnvironment.h: Qt reports the unlinked bind mount as absent).
    const QByteArray info = sandboxenv::readFileUngated(flatpakInfoPath);
    const sandboxenv::Environment env = sandboxenv::processEnvironment();
    const sandboxenv::Detection detected =
        sandboxenv::detect(sandboxenv::Environment{}, info);
    sandbox.flatpak = detected.flatpak;
    sandbox.flatpakFilesystems = detected.flatpakFilesystems;
    sandbox.appId = detected.appId;
    if (!sandbox.flatpak
        && (!env.flatpakId.isEmpty()
            || env.container == QLatin1String("flatpak"))) {
        qCWarning(lcDownloads)
            << "the environment says Flatpak but no sandbox description is "
               "readable; saving as an unsandboxed process";
    }
    sandbox.snap = !sandbox.flatpak && !env.snap.isEmpty()
        && !env.snapName.isEmpty();
    sandbox.home = QDir::homePath();
    const auto location = [](QStandardPaths::StandardLocation which) {
        return QStandardPaths::writableLocation(which);
    };
    sandbox.xdgDirs = {
        {QStringLiteral("xdg-download"), location(QStandardPaths::DownloadLocation)},
        {QStringLiteral("xdg-documents"), location(QStandardPaths::DocumentsLocation)},
        {QStringLiteral("xdg-desktop"), location(QStandardPaths::DesktopLocation)},
        {QStringLiteral("xdg-music"), location(QStandardPaths::MusicLocation)},
        {QStringLiteral("xdg-pictures"), location(QStandardPaths::PicturesLocation)},
        {QStringLiteral("xdg-videos"), location(QStandardPaths::MoviesLocation)},
    };
    if (sandbox.flatpak) {
        qCInfo(lcDownloads) << "flatpak sandbox; downloads folder writable:"
                            << !sandboxBlocksDownloads(sandbox);
    }
#else
    Q_UNUSED(flatpakInfoPath);
#endif
    return sandbox;
}

DownloadsController::DownloadsController(MediaBridge *bridge,
                                         FileChooser *chooser,
                                         FileLauncher *launcher,
                                         QObject *parent)
    : DownloadsController(bridge, chooser, launcher, hostSandbox(), parent)
{
}

DownloadsController::DownloadsController(MediaBridge *bridge,
                                         FileChooser *chooser,
                                         FileLauncher *launcher,
                                         const Sandbox &sandbox,
                                         QObject *parent)
    : QObject(parent)
    , m_bridge(bridge)
    , m_chooser(chooser)
    , m_launcher(launcher)
    , m_sandbox(sandbox)
    , m_sandboxBlocks(sandboxBlocksDownloads(sandbox))
{
    m_defaultFolder = [] {
        QString dir =
            QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        if (dir.isEmpty())
            dir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
        return dir;
    };
    if (m_bridge) {
        connect(m_bridge, &MediaBridge::saveRequestFinished, this,
                &DownloadsController::onSaveRequestFinished);
        connect(m_bridge, &MediaBridge::activeSavesChanged, this, [this] {
            QTimer::singleShot(0, this, [this] {
                if (!m_bridge)
                    return;
                const qsizetype before = m_items.size();
                m_items.removeIf([&](const Item &item) {
                    return item.state == State::Saving
                        && !m_bridge->isSaving(item.saveId);
                });
                if (m_items.size() != before) {
                    m_batchSettled += int(before - m_items.size());
                    persistPending();
                    Q_EMIT itemsChanged();
                }
            });
        });
    }
    // Batch counters are updated before each itemsChanged, so it can carry the aggregate.
    connect(this, &DownloadsController::itemsChanged, this, [this] {
        Q_EMIT downloadProgressChanged();
    });
}

void DownloadsController::setSettings(SettingsManager *settings)
{
    if (m_settings)
        disconnect(m_settings, nullptr, this, nullptr);
    m_settings = settings;
    m_restored = false;
    m_accountKey = m_settings ? m_settings->activeAccountUserId() : QString();
    m_sessionGeneration = 0;
    if (m_settings) {
        connect(m_settings, &SettingsManager::alwaysAskWhereToSaveChanged,
                this, &DownloadsController::configurationChanged);
        connect(m_settings, &SettingsManager::downloadFolderChanged, this,
                &DownloadsController::configurationChanged);
        connect(m_settings, &SettingsManager::sessionChanged, this, [this] {
            ++m_sessionGeneration;
            m_accountKey =
                m_settings ? m_settings->activeAccountUserId() : QString();
        });
    }
    restorePending();
    Q_EMIT configurationChanged();
}

void DownloadsController::persistPending()
{
    if (!m_settings)
        return;
    const auto serialized = [](const QJsonArray &entries) {
        return entries.isEmpty()
            ? QString()
            : QString::fromUtf8(
                  QJsonDocument(entries).toJson(QJsonDocument::Compact));
    };
    const auto entryFor = [](const Item &item) {
        QJsonObject entry;
        entry.insert(QStringLiteral("mediaKey"), item.mediaKey);
        entry.insert(QStringLiteral("account"), item.accountKey);
        entry.insert(QStringLiteral("rawName"), item.rawName);
        entry.insert(QStringLiteral("mime"), item.mime);
        entry.insert(QStringLiteral("msgtype"), item.msgtype);
        entry.insert(QStringLiteral("asked"), item.asked);
        entry.insert(QStringLiteral("fileName"), item.fileName);
        entry.insert(QStringLiteral("state"),
                     item.state == State::Saving ? QStringLiteral("saving")
                                                 : QStringLiteral("failed"));
        entry.insert(QStringLiteral("message"), item.message);
        return entry;
    };
    QJsonArray current;
    QHash<QString, QJsonArray> previous;
    for (const Item &item : m_items) {
        if (item.state == State::Done)
            continue;
        if (item.accountKey == m_accountKey)
            current.append(entryFor(item));
        else
            previous[item.accountKey].append(entryFor(item));
    }
    // A switched-away account's list stays under that account; the new
    // account's slot is never cleared with another account's items.
    for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
        if (it.key().isEmpty() || !m_settings->hasSavedAccount(it.key()))
            continue;
        m_settings->setAccountScopedValueFor(it.key(), kPendingDownloadsKey,
                                             serialized(it.value()));
    }
    if (previous.isEmpty() || !current.isEmpty())
        m_settings->setAccountScopedValueFor(m_accountKey, kPendingDownloadsKey,
                                             serialized(current));
}

void DownloadsController::restoreForCurrentAccount()
{
    m_restored = false;
    restorePending();
}

void DownloadsController::restorePending()
{
    if (!m_settings || m_restored || !m_items.isEmpty())
        return;
    if (!m_accountKey.isEmpty()
        && (!m_settings->hasSavedAccount(m_accountKey)
            || m_settings->activeAccountUserId() != m_accountKey))
        return;
    m_restored = true;
    const QString json =
        m_settings->accountScopedValueFor(m_accountKey, kPendingDownloadsKey,
                                          QString())
            .toString();
    if (json.isEmpty())
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isArray())
        return;
    const QJsonArray entries = doc.array();
    for (const QJsonValue &value : entries) {
        if (!value.isObject())
            continue;
        const QJsonObject entry = value.toObject();
        const QString mediaKey =
            entry.value(QStringLiteral("mediaKey")).toString();
        if (mediaKey.isEmpty())
            continue;
        Item item;
        item.id = m_nextId++;
        item.mediaKey = mediaKey;
        item.rawName = entry.value(QStringLiteral("rawName")).toString();
        item.mime = entry.value(QStringLiteral("mime")).toString();
        item.msgtype = entry.value(QStringLiteral("msgtype")).toString();
        const QString account =
            entry.value(QStringLiteral("account")).toString();
        if (!account.isEmpty() && account != m_accountKey)
            continue;
        item.asked = entry.value(QStringLiteral("asked")).toBool();
        item.fileName = entry.value(QStringLiteral("fileName")).toString();
        item.accountKey = m_accountKey;
        item.state = State::Failed;
        const bool wasSaving =
            entry.value(QStringLiteral("state")).toString()
            == QLatin1String("saving");
        item.message = wasSaving
            ? tr("Interrupted when Lightning closed. Retrying starts the "
                 "download from the beginning.")
            : entry.value(QStringLiteral("message")).toString();
        m_items.append(item);
        if (m_items.size() >= 20)
            break;
    }
    if (!m_items.isEmpty())
        Q_EMIT itemsChanged();
}

void DownloadsController::setDefaultFolderProvider(
    std::function<QString()> provider)
{
    m_defaultFolder = std::move(provider);
    Q_EMIT configurationChanged();
}

bool DownloadsController::asksWhereToSave() const
{
    return m_sandboxBlocks || (m_settings && m_settings->alwaysAskWhereToSave());
}

QString DownloadsController::downloadFolder() const
{
    const QString chosen = m_settings ? m_settings->downloadFolder() : QString();
    if (!chosen.isEmpty() && QFileInfo(chosen).isDir())
        return QFileInfo(chosen).absoluteFilePath();
    return m_defaultFolder ? m_defaultFolder() : QString();
}

bool DownloadsController::customFolder() const
{
    return m_settings && !m_settings->downloadFolder().isEmpty();
}

QString DownloadsController::folderDisplay() const
{
    QString folder = QDir::toNativeSeparators(downloadFolder());
#if !defined(Q_OS_WIN)
    const QString home = QDir::homePath();
    if (!home.isEmpty() && (folder == home || folder.startsWith(home + QLatin1Char('/'))))
        folder = QLatin1Char('~') + folder.mid(home.size());
#endif
    return folder;
}

void DownloadsController::download(const QString &mediaKey,
                                   const QString &rawName, const QString &mime,
                                   const QString &msgtype,
                                   const QString &paneId)
{
    if (mediaKey.isEmpty())
        return;
    if (asksWhereToSave())
        startAsking(mediaKey, rawName, mime, msgtype, nullptr, paneId);
    else
        startDirect(mediaKey, rawName, mime, msgtype, paneId);
}

void DownloadsController::saveAs(const QString &mediaKey,
                                 const QString &rawName, const QString &mime,
                                 const QString &msgtype, QObject *inAppHost,
                                 const QString &paneId)
{
    if (mediaKey.isEmpty())
        return;
    startAsking(mediaKey, rawName, mime, msgtype, inAppHost, paneId);
}

void DownloadsController::startDirect(const QString &mediaKey,
                                      const QString &rawName,
                                      const QString &mime,
                                      const QString &msgtype,
                                      const QString &paneId)
{
    const QString folder = downloadFolder();
    if (folder.isEmpty() || !m_bridge || !pathReachesHost(m_sandbox, folder)
        || !QDir().mkpath(folder)) {
        startAsking(mediaKey, rawName, mime, msgtype, nullptr, paneId);
        return;
    }
    const QString leaf = savenaming::suggestedFileName(rawName, mime, msgtype);
    const quint64 saveId = m_bridge->reserveSaveId();
    addItem(mediaKey, rawName, mime, msgtype, false, leaf, saveId, paneId);
    MediaBridge::SaveHints hints;
    hints.hasSenderMetadata = true;
    hints.useSenderName = true;
    hints.rawName = rawName;
    hints.mime = mime;
    hints.msgtype = msgtype;
    m_bridge->saveIntoTracked(saveId, mediaKey, folder, leaf, hints);
    Q_EMIT itemsChanged();
}

void DownloadsController::startAsking(const QString &mediaKey,
                                      const QString &rawName,
                                      const QString &mime,
                                      const QString &msgtype,
                                      QObject *inAppHost,
                                      const QString &paneId)
{
    if (!m_chooser || !m_bridge)
        return;
    const QString leaf = savenaming::suggestedFileName(rawName, mime, msgtype);
    const QString extension = savenaming::extensionOf(leaf);
    FileChooser::Request request;
    request.mode = FileChooser::Mode::SaveFile;
    request.title = tr("Save file");
    request.currentName = leaf;
    request.nameFilters = savenaming::saveDialogFilters(leaf);
    request.selectedNameFilter = request.nameFilters.value(0);
    request.purpose = QStringLiteral("save");
    request.inAppHost = inAppHost;
    request.hasInAppHost = inAppHost != nullptr;
    const QString folder = downloadFolder();
    if (!folder.isEmpty() && QFileInfo(folder).isDir())
        request.folder = QUrl::fromLocalFile(folder);
    QPointer<DownloadsController> self(this);
    const QString account = m_accountKey;
    const quint64 generation = m_sessionGeneration;
    m_chooser->open(request, [self, mediaKey, rawName, mime, msgtype,
                              extension, account, generation, paneId](
                                 bool accepted, const QList<QUrl> &urls,
                                 const QString &) {
        // The dialog outlived a session or account change: the request belongs
        // to the previous account and must not reach this one.
        if (!self || !accepted || urls.isEmpty() || !self->m_bridge
            || self->m_sessionGeneration != generation
            || self->m_accountKey != account)
            return;
        const QUrl chosen = urls.constFirst();
        if (!chosen.isLocalFile()) {
            qCWarning(lcDownloads) << "save dialog returned a non-local url";
            return;
        }
        QString local = chosen.toLocalFile();
        const QFileInfo info(local);
        const QString leaf = info.fileName();
        const QString fixed = savenaming::ensureExtension(leaf, extension);
        if (fixed != leaf && !savenaming::isDocumentPortalPath(local)) {
            const QString dir = info.absolutePath();
            local = QDir(dir).filePath(savenaming::uniqueFileName(dir, fixed));
        }
        // A sandbox with no portal shows Qt's own dialog INSIDE the sandbox,
        // whose home is a private tmpfs: a file saved there is lost at exit.
        // Refused and said, never written and called saved.
        if (!pathReachesHost(self->m_sandbox, local)) {
            const bool viaPortal = self->m_chooser
                && self->m_chooser->lastUsedRoute()
                    == FileChooser::Route::Portal;
            qCWarning(lcDownloads)
                << "save refused: the chosen location exists only inside the "
                   "sandbox; portal:"
                << viaPortal;
            self->refuseSandboxOnlySave(mediaKey, rawName, mime, msgtype,
                                        true, QFileInfo(local).fileName(),
                                        paneId);
            return;
        }
        const quint64 saveId = self->m_bridge->reserveSaveId();
        self->addItem(mediaKey, rawName, mime, msgtype, true,
                      QFileInfo(local).fileName(), saveId, paneId);
        MediaBridge::SaveHints hints;
        hints.hasSenderMetadata = true;
        hints.rawName = rawName;
        hints.mime = mime;
        hints.msgtype = msgtype;
        self->m_bridge->saveAsTracked(saveId, mediaKey, QUrl::fromLocalFile(local), hints);
        if (self)
            Q_EMIT self->itemsChanged();
    });
}

int DownloadsController::addItem(const QString &mediaKey, const QString &rawName,
                                 const QString &mime, const QString &msgtype,
                                 bool asked, const QString &fileName,
                                 quint64 saveId, const QString &paneId)
{
    Item item;
    item.id = m_nextId++;
    item.saveId = saveId;
    item.mediaKey = mediaKey;
    item.rawName = rawName;
    item.mime = mime;
    item.msgtype = msgtype;
    item.asked = asked;
    item.fileName = fileName;
    item.accountKey = m_accountKey;
    item.paneId = paneId;
    if (!hasActiveDownloads()) {
        m_batchStarted = 0;
        m_batchSettled = 0;
    }
    ++m_batchStarted;
    m_items.append(item);
    persistPending();
    if (saveId == 0)
        Q_EMIT itemsChanged();
    return item.id;
}

QString DownloadsController::sandboxOnlyMessage()
{
    return tr("Lightning can't save outside its sandbox here. Install "
              "xdg-desktop-portal, or allow Lightning to access your "
              "Downloads folder.");
}

void DownloadsController::refuseSandboxOnlySave(const QString &mediaKey,
                                                const QString &rawName,
                                                const QString &mime,
                                                const QString &msgtype, bool asked,
                                                const QString &fileName,
                                                const QString &paneId)
{
    const int id = addItem(mediaKey, rawName, mime, msgtype, asked, fileName,
                           0, paneId);
    if (Item *item = itemById(id)) {
        item->state = State::Failed;
        item->message = sandboxOnlyMessage();
        ++m_batchSettled;
    }
    trim();
    persistPending();
    Q_EMIT itemsChanged();
}

DownloadsController::Item *DownloadsController::itemById(int id)
{
    for (Item &item : m_items) {
        if (item.id == id)
            return &item;
    }
    return nullptr;
}

const DownloadsController::Item *DownloadsController::itemById(int id) const
{
    for (const Item &item : m_items) {
        if (item.id == id)
            return &item;
    }
    return nullptr;
}

void DownloadsController::onSaveRequestFinished(quint64 saveId, bool ok,
                                                bool cancelled,
                                                const QString &message,
                                                const QString &path)
{
    for (qsizetype i = 0; i < m_items.size(); ++i) {
        Item &item = m_items[i];
        if (item.state != State::Saving || item.saveId != saveId)
            continue;
        if (cancelled) {
            ++m_batchSettled;
            m_items.removeAt(i);
            persistPending();
            Q_EMIT itemsChanged();
            return;
        }
        item.state = ok && !path.isEmpty() ? State::Done : State::Failed;
        item.message = message;
        const int id = item.id;
        if (item.state == State::Done) {
            item.path = path;
            item.fileName = QFileInfo(path).fileName();
            item.hostPath.clear();
        }
        ++m_batchSettled;
        trim();
        persistPending();
        QPointer<DownloadsController> self(this);
        Q_EMIT itemsChanged();
        if (!self || !m_launcher || !ok || !savenaming::isDocumentPortalPath(path))
            return;
        m_launcher->resolveHostPath(path, [self, id, path](const QString &host) {
            if (!self || host.isEmpty())
                return;
            Item *resolved = self->itemById(id);
            if (!resolved || resolved->path != path)
                return;
            resolved->hostPath = host;
            Q_EMIT self->itemsChanged();
        });
        return;
    }
}

void DownloadsController::trim()
{
    int finished = 0;
    for (const Item &item : m_items)
        finished += item.state != State::Saving ? 1 : 0;
    for (int i = 0; i < m_items.size() && finished > kMaxFinishedItems;) {
        if (m_items.at(i).state != State::Saving) {
            m_items.removeAt(i);
            --finished;
        } else {
            ++i;
        }
    }
}

bool DownloadsController::canOpen(const Item &item) const
{
    return item.state == State::Done && !item.path.isEmpty()
        && !savenaming::isRiskyToOpen(item.fileName, item.mime)
        && QFileInfo(item.path).isFile();
}

bool DownloadsController::hasActiveDownloads() const
{
    for (const Item &item : m_items) {
        if (item.state == State::Saving)
            return true;
    }
    return false;
}

qreal DownloadsController::downloadProgress() const
{
    if (m_batchStarted <= 0)
        return 0;
    return qreal(qMin(m_batchSettled, m_batchStarted)) / m_batchStarted;
}

QVariantList DownloadsController::items() const
{
    QVariantList out;
    const QString folder = downloadFolder();
    for (const Item &item : m_items) {
        QString state;
        switch (item.state) {
        case State::Saving: state = QStringLiteral("saving"); break;
        case State::Done: state = QStringLiteral("done"); break;
        case State::Failed: state = QStringLiteral("failed"); break;
        }
        const QString folderName = !item.path.isEmpty()
            ? savenaming::savedFolderName(item.path, item.hostPath)
            : (item.asked || folder.isEmpty() ? QString()
                                              : QFileInfo(folder).fileName());
        out.append(QVariantMap{
            {QStringLiteral("id"), item.id},
            {QStringLiteral("mediaKey"), item.mediaKey},
            {QStringLiteral("paneId"), item.paneId},
            {QStringLiteral("fileName"), item.fileName},
            {QStringLiteral("folderName"), folderName},
            {QStringLiteral("state"), state},
            {QStringLiteral("asked"), item.asked},
            {QStringLiteral("message"), item.message},
            {QStringLiteral("risky"),
             savenaming::isRiskyToOpen(item.fileName, item.mime)},
            {QStringLiteral("canOpen"), canOpen(item)},
            {QStringLiteral("revealFailed"), item.revealFailed},
        });
    }
    return out;
}

bool DownloadsController::open(int id)
{
    const Item *item = itemById(id);
    if (!item || !canOpen(*item) || !m_launcher)
        return false;
    return m_launcher->openFile(item->path);
}

bool DownloadsController::showInFolder(int id)
{
    Item *item = itemById(id);
    if (!item || item->state != State::Done || item->path.isEmpty()
        || !m_launcher)
        return false;
    const QString path = item->path;
    if (item->revealFailed) {
        item->revealFailed = false;
        Q_EMIT itemsChanged();
    }
    QPointer<DownloadsController> self(this);
    return m_launcher->showInFolder(
        path, [self, id](const QString &how) {
            if (!self || how != QLatin1String("failed"))
                return;
            if (Item *shown = self->itemById(id)) {
                shown->revealFailed = true;
                Q_EMIT self->itemsChanged();
            }
        });
}

void DownloadsController::cancel(int id)
{
    const Item *item = itemById(id);
    if (!item || item->state != State::Saving || !m_bridge)
        return;
    m_bridge->cancelSaveRequest(item->saveId);
}

void DownloadsController::retry(int id)
{
    const Item *item = itemById(id);
    if (!item || item->state != State::Failed)
        return;
    const Item copy = *item;
    dismiss(id);
    if (copy.asked)
        startAsking(copy.mediaKey, copy.rawName, copy.mime, copy.msgtype,
                    nullptr, copy.paneId);
    else
        startDirect(copy.mediaKey, copy.rawName, copy.mime, copy.msgtype,
                    copy.paneId);
}

void DownloadsController::dismiss(int id)
{
    const qsizetype before = m_items.size();
    m_items.removeIf([id](const Item &item) {
        return item.id == id && item.state != State::Saving;
    });
    if (m_items.size() != before) {
        persistPending();
        Q_EMIT itemsChanged();
    }
}

void DownloadsController::clear()
{
    m_restored = false;
    if (m_items.isEmpty())
        return;
    m_items.clear();
    m_batchStarted = 0;
    m_batchSettled = 0;
    Q_EMIT itemsChanged();
}

void DownloadsController::chooseFolder()
{
    if (!m_chooser || !m_settings)
        return;
    FileChooser::Request request;
    request.mode = FileChooser::Mode::Folder;
    request.title = tr("Choose a downloads folder");
    request.folder = QUrl::fromLocalFile(downloadFolder());
    QPointer<DownloadsController> self(this);
    m_chooser->open(request, [self](bool accepted, const QList<QUrl> &urls,
                                    const QString &) {
        if (!self || !accepted || urls.isEmpty() || !self->m_settings)
            return;
        const QString local = urls.constFirst().toLocalFile();
        if (local.isEmpty() || !QFileInfo(local).isDir())
            return;
        self->m_settings->setDownloadFolder(QFileInfo(local).absoluteFilePath());
    });
}

void DownloadsController::resetFolder()
{
    if (m_settings)
        m_settings->setDownloadFolder(QString());
}

void DownloadsController::setSandboxForTest(const Sandbox &sandbox)
{
    m_sandbox = sandbox;
    m_sandboxBlocks = sandboxBlocksDownloads(sandbox);
    Q_EMIT configurationChanged();
}

QString DownloadsController::pathForTest(int id) const
{
    const Item *item = itemById(id);
    return item ? item->path : QString();
}
