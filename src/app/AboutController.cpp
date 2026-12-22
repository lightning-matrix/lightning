#include "app/AboutController.h"

#include "matrix/MatrixClient.h"
#include "models/MessageSearchController.h"

#include <QDateTime>
#include <QGuiApplication>
#include <QLocale>
#include <QClipboard>
#include <QCryptographicHash>
#include <QSettings>
#include <QSysInfo>

namespace {

QString shortCommit()
{
    const QString sha = QStringLiteral(LIGHTNING_SOURCE_SHA).trimmed();
    return sha.isEmpty() ? QStringLiteral("unknown") : sha.left(12);
}

QString categoryText(const QString &category)
{
    if (category == QLatin1String("network"))
        return AboutController::tr("The homeserver could not be reached.");
    if (category == QLatin1String("forbidden"))
        return AboutController::tr("The homeserver refused the request.");
    if (category == QLatin1String("too_large"))
        return AboutController::tr("The answer was too large to show.");
    return AboutController::tr("The homeserver did not give a usable answer.");
}

// Built per call: the strings follow the current language.
QVariantList featureCatalog()
{
    return {
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("saved-messages") },
            { QStringLiteral("task"), QStringLiteral("save") },
            { QStringLiteral("title"), AboutController::tr("Keep a message for later") },
            { QStringLiteral("body"),
              AboutController::tr("Save any message to find it again without "
                                  "scrolling back. Saved messages stay on your "
                                  "account and are not a separate chat.") },
            { QStringLiteral("where"), AboutController::tr("Right-click a message, then Save") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("threads") },
            { QStringLiteral("task"), QStringLiteral("threads") },
            { QStringLiteral("title"), AboutController::tr("Follow one conversation inside a room") },
            { QStringLiteral("body"),
              AboutController::tr("Reply in a thread to keep side discussions out "
                                  "of the main timeline. Threads activity lists "
                                  "the ones you take part in.") },
            { QStringLiteral("where"), AboutController::tr("Open a message's menu, then Reply in thread") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("search") },
            { QStringLiteral("task"), QStringLiteral("search") },
            { QStringLiteral("title"), AboutController::tr("Search everything you can read") },
            { QStringLiteral("body"),
              AboutController::tr("Search covers encrypted rooms too, because "
                                  "Lightning indexes them on this device. The "
                                  "index takes a moment to build after sign-in.") },
            { QStringLiteral("where"), AboutController::tr("Search message history in the room list") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("privacy") },
            { QStringLiteral("task"), QStringLiteral("privacy") },
            { QStringLiteral("title"), AboutController::tr("Decide what leaves this computer") },
            { QStringLiteral("body"),
              AboutController::tr("Privacy and security settings control read "
                                  "receipts, typing notices, link previews and "
                                  "notification text. They stay on this device "
                                  "and are never synced.") },
            { QStringLiteral("where"), AboutController::tr("Settings, Privacy & security") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("shortcuts") },
            { QStringLiteral("task"), QStringLiteral("shortcuts") },
            { QStringLiteral("title"), AboutController::tr("Learn the keys you actually use") },
            { QStringLiteral("body"),
              AboutController::tr("Keyboard shortcuts can be changed and "
                                  "practised without sending or deleting "
                                  "anything. The quick switcher shows the key "
                                  "for each command.") },
            { QStringLiteral("where"), AboutController::tr("Settings, Keyboard shortcuts") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("support") },
            { QStringLiteral("task"), QStringLiteral("support") },
            { QStringLiteral("title"), AboutController::tr("Share a problem without sharing secrets") },
            { QStringLiteral("body"),
              AboutController::tr("The troubleshooting bundle removes "
                                  "messages, passwords and keys, and you can "
                                  "read every file before you export it.") },
            { QStringLiteral("where"), AboutController::tr("Settings, Troubleshooting") },
        },
        QVariantMap{
            { QStringLiteral("id"), QStringLiteral("settings-sync") },
            { QStringLiteral("task"), QStringLiteral("settings-sync") },
            { QStringLiteral("title"), AboutController::tr("Keep simple choices the same everywhere") },
            { QStringLiteral("body"),
              AboutController::tr("Settings sync is opt-in and leaves window "
                                  "size, zoom, volumes, hardware devices and "
                                  "privacy switches on each computer.") },
            { QStringLiteral("where"), AboutController::tr("Settings, Account") },
        },
    };
}

QString featureStoreKey(const QString &account)
{
    const QString scope = account.isEmpty()
        ? QStringLiteral("anonymous")
        : QString::fromLatin1(
              QCryptographicHash::hash(account.toUtf8(), QCryptographicHash::Sha256)
                  .toHex()
                  .left(16));
    return QStringLiteral("featureDiscovery/%1/dismissed").arg(scope);
}

}

AboutController::AboutController(QObject *parent)
    : QObject(parent)
{
    m_resetWatchdog.setSingleShot(true);
    m_resetWatchdog.setInterval(kResetWaitMs);
    connect(&m_resetWatchdog, &QTimer::timeout, this,
            [this] { finishReset(true); });
    // AppController raises versionSummaryChanged on a language change.
    connect(this, &AboutController::versionSummaryChanged, this,
            &AboutController::featureTipsChanged);
    m_compactionWatchdog.setSingleShot(true);
    m_compactionWatchdog.setInterval(kCompactionWaitMs);
    connect(&m_compactionWatchdog, &QTimer::timeout, this, [this] {
        for (Compaction *c : {&m_eventCompaction, &m_mediaCompaction}) {
            if (c->expected && !c->got)
                c->gaveUp = true;
        }
        refreshSummary();
    });
}

void AboutController::setWaitsForTest(int resetMs, int compactionMs)
{
    m_resetWatchdog.setInterval(resetMs);
    m_compactionWatchdog.setInterval(compactionMs);
}

void AboutController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    if (m_client) {
        connect(m_client, &MatrixClient::homeserverInfoReceived, this,
                &AboutController::onHomeserverInfo);
        connect(m_client, &MatrixClient::accountDataListed, this,
                &AboutController::onAccountData);
        connect(m_client, &MatrixClient::userClientsListed, this,
                &AboutController::onUserClients);
        connect(m_client, &MatrixClient::storedMediaCleared, this,
                [this](quint64 opId, bool ok, qint64, qint64 keptBytes,
                       const QString &outcome) {
                    if (opId != 0 && opId == m_mediaOp && ok)
                        m_keptFilesFreed += keptBytes;
                    onMediaCleared(opId, ok, outcome);
                });
        connect(m_client, &MatrixClient::cacheCompacted, this,
                &AboutController::onCacheCompacted);
        connect(m_client, &MatrixClient::eventCacheCleared, this,
                &AboutController::onEventCacheCleared);
        connect(m_client, &MatrixClient::loggedOut, this,
                &AboutController::onLoggedOut);
    }
    onLoggedOut();
    m_loadedFeatureScope.clear();
    m_shownTipsThisSession.clear();
    Q_EMIT featureTipsChanged();
}

void AboutController::setPackageKind(const QString &label)
{
    if (m_packageKind == label)
        return;
    m_packageKind = label;
    Q_EMIT versionSummaryChanged();
}

QVariantList AboutController::featureTips()
{
    ensureFeatureState();
    QVariantList out;
    for (const QVariant &v : featureCatalog()) {
        QVariantMap row = v.toMap();
        row.insert(QStringLiteral("dismissed"),
                   m_dismissedTips.contains(row.value(QStringLiteral("id")).toString()));
        out.append(row);
    }
    return out;
}

QStringList AboutController::dismissedTips()
{
    ensureFeatureState();
    return m_dismissedTips;
}

QString AboutController::featureAccountKey() const
{
    if (!m_featureAccountKeyOverride.isEmpty())
        return m_featureAccountKeyOverride;
    return m_client ? m_client->currentUserId() : QString();
}

void AboutController::ensureFeatureState()
{
    const QString scope = m_featureStorePath + QLatin1Char('\n')
        + featureAccountKey();
    if (scope == m_loadedFeatureScope)
        return;
    m_loadedFeatureScope = scope;
    m_dismissedTips = loadDismissedTips();
    m_shownTipsThisSession.clear();
}

QStringList AboutController::loadDismissedTips() const
{
    const QString key = featureStoreKey(featureAccountKey());
    if (!m_featureStorePath.isEmpty()) {
        QSettings store(m_featureStorePath, QSettings::IniFormat);
        return store.value(key).toStringList();
    }
    QSettings store;
    return store.value(key).toStringList();
}

void AboutController::saveDismissedTips(const QStringList &ids)
{
    const QString key = featureStoreKey(featureAccountKey());
    if (!m_featureStorePath.isEmpty()) {
        QSettings store(m_featureStorePath, QSettings::IniFormat);
        store.setValue(key, ids);
        store.sync();
        return;
    }
    QSettings store;
    store.setValue(key, ids);
    store.sync();
}

QVariantMap AboutController::tipForTask(const QString &task)
{
    ensureFeatureState();
    for (const QVariant &v : featureCatalog()) {
        const QVariantMap row = v.toMap();
        const QString id = row.value(QStringLiteral("id")).toString();
        if (row.value(QStringLiteral("task")).toString() != task
            || m_dismissedTips.contains(id)
            || m_shownTipsThisSession.contains(id))
            continue;
        m_shownTipsThisSession.insert(id);
        QVariantMap out = row;
        out.insert(QStringLiteral("dismissed"), false);
        return out;
    }
    return {};
}

void AboutController::dismissTip(const QString &id)
{
    ensureFeatureState();
    bool known = false;
    for (const QVariant &v : featureCatalog()) {
        if (v.toMap().value(QStringLiteral("id")).toString() == id) {
            known = true;
            break;
        }
    }
    if (!known || m_dismissedTips.contains(id))
        return;
    m_dismissedTips.append(id);
    m_dismissedTips.sort();
    saveDismissedTips(m_dismissedTips);
    Q_EMIT featureTipsChanged();
}

void AboutController::resetTips()
{
    ensureFeatureState();
    m_dismissedTips.clear();
    m_shownTipsThisSession.clear();
    saveDismissedTips(m_dismissedTips);
    Q_EMIT featureTipsChanged();
}

void AboutController::setFeatureStorePathForTesting(const QString &path)
{
    m_featureStorePath = path;
    m_loadedFeatureScope.clear();
    Q_EMIT featureTipsChanged();
}

void AboutController::setFeatureAccountKeyForTesting(const QString &key)
{
    m_featureAccountKeyOverride = key;
    m_loadedFeatureScope.clear();
    Q_EMIT featureTipsChanged();
}

QString AboutController::versionSummary() const
{
    const QString platform = QStringLiteral("%1 (%2)")
        .arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture());
    const QString kind = !m_packageKind.isEmpty()
        ? m_packageKind
        : QStringLiteral(LIGHTNING_ARTIFACT_KIND);
    return QStringLiteral("Lightning %1\n%2: %3\n%4: %5\n%6: %7")
        .arg(QStringLiteral(APP_VERSION), tr("Commit"), shortCommit(),
             tr("Platform"), platform, tr("Package"), kind);
}

QString AboutController::reportIssueUrl() const
{
    return QStringLiteral("https://github.com/lightning-matrix/lightning/issues");
}

void AboutController::copyVersion()
{
    if (QClipboard *clipboard = QGuiApplication::clipboard())
        clipboard->setText(versionSummary());
    Q_EMIT clipboardCopied();
}

void AboutController::refreshHomeserver()
{
    m_homeserverOp = m_client ? m_client->requestHomeserverInfo() : 0;
    m_homeserver.clear();
    m_homeserverState = m_homeserverOp != 0 ? QStringLiteral("loading")
                                            : QStringLiteral("unsupported");
    Q_EMIT homeserverChanged();
}

void AboutController::onHomeserverInfo(quint64 opId, const QVariantMap &info)
{
    if (opId == 0 || opId != m_homeserverOp)
        return;
    m_homeserverOp = 0;
    m_homeserver = info;
    m_homeserverState = info.value(QStringLiteral("ok")).toBool()
        ? QStringLiteral("ready") : QStringLiteral("failed");
    if (m_homeserverState == QLatin1String("failed"))
        m_homeserver.insert(QStringLiteral("error"),
            categoryText(info.value(QStringLiteral("category")).toString()));
    Q_EMIT homeserverChanged();
}

void AboutController::resetLocalCache()
{
    if (m_resetState == QLatin1String("running"))
        return;
    m_resetFailed.clear();
    m_resetDone.clear();
    m_resetSummary.clear();
    m_eventCompaction = {};
    m_mediaCompaction = {};
    m_keptFilesFreed = 0;
    m_mediaOutcome.clear();
    m_clearSummary.clear();
    m_compactionWatchdog.stop();
    if (!m_client) {
        m_resetState = QStringLiteral("failed");
        m_resetSummary = tr("Nothing was cleared: you are not signed in.");
        Q_EMIT resetChanged();
        return;
    }
    m_resetState = QStringLiteral("running");
    m_resetPending = 0;
    // A step whose request was refused (op id 0) removed nothing: it is a
    // failure, never a silent success (CLAUDE.md section 6).
    m_mediaOp = m_client->clearStoredMedia();
    if (m_mediaOp != 0)
        ++m_resetPending;
    else
        m_resetFailed.append(tr("media cache"));
    m_eventCacheOp = m_client->clearEventCache();
    if (m_eventCacheOp != 0)
        ++m_resetPending;
    else
        m_resetFailed.append(tr("event cache"));
    if (m_search && m_search->clearIndex())
        m_resetDone.append(tr("search index"));
    else
        m_resetFailed.append(tr("search index"));
    Q_EMIT resetChanged();
    if (m_resetPending == 0)
        finishReset(false);
    else
        m_resetWatchdog.start();
}

void AboutController::onMediaCleared(quint64 opId, bool ok,
                                     const QString &outcome)
{
    if (opId == 0 || opId != m_mediaOp)
        return;
    if (ok && m_client && m_client->reportsCacheCompaction())
        m_mediaCompaction = {m_mediaOp, true, false, {}, 0, 0};
    m_mediaOp = 0;
    m_mediaOutcome = outcome;
    stepFinished(tr("media cache"), ok);
}

void AboutController::onCacheCompacted(quint64 opId, const QString &store,
                                       const QString &outcome,
                                       qint64 bytesBefore, qint64 bytesAfter)
{
    Compaction *c = store == QLatin1String("event_cache") ? &m_eventCompaction
        : store == QLatin1String("media_store")           ? &m_mediaCompaction
                                                           : nullptr;
    if (!c || opId == 0 || !c->expected || c->got || c->op != opId)
        return;
    c->got = true;
    c->outcome = outcome;
    c->before = qMax<qint64>(0, bytesBefore);
    c->after = qMax<qint64>(0, bytesAfter);
    refreshSummary();
}

QString AboutController::reclaimSummary() const
{
    qint64 before = m_keptFilesFreed;
    qint64 after = 0;
    bool measured = m_keptFilesFreed > 0;
    QStringList failed;
    QStringList unfinished;
    QStringList silent;
    const struct { const Compaction &c; QString name; } stores[] = {
        {m_eventCompaction, tr("event cache")},
        {m_mediaCompaction, tr("media cache")},
    };
    for (const auto &entry : stores) {
        const Compaction &c = entry.c;
        if (!c.expected)
            continue;
        if (!c.got && c.gaveUp) {
            silent.append(entry.name);
        } else if (!c.got || c.outcome == QLatin1String("timed_out")) {
            unfinished.append(entry.name);
        } else if (c.outcome == QLatin1String("compacted")
                   || c.outcome == QLatin1String("unchanged")
                   || c.outcome == QLatin1String("failed")) {
            before += c.before;
            after += c.after;
            measured = true;
            if (c.outcome == QLatin1String("failed"))
                failed.append(entry.name);
        }
    }
    QStringList sentences;
    const QLocale locale;
    if (measured && (before > 0 || after > 0))
        sentences.append(tr("Disk use of those caches went from %1 to %2.")
                             .arg(locale.formattedDataSize(before),
                                  locale.formattedDataSize(after)));
    if (!failed.isEmpty())
        sentences.append(tr("Could not be compacted: %1.")
                             .arg(failed.join(QStringLiteral(", "))));
    if (!unfinished.isEmpty())
        sentences.append(tr("Still being compacted: %1. The space is returned "
                            "when that finishes.")
                             .arg(unfinished.join(QStringLiteral(", "))));
    if (!silent.isEmpty())
        sentences.append(tr("Compaction did not report back: %1.")
                             .arg(silent.join(QStringLiteral(", "))));
    return sentences.join(QLatin1Char(' '));
}

void AboutController::refreshSummary()
{
    if (m_resetState != QLatin1String("done"))
        return;
    QString text = m_clearSummary;
    const QString reclaimed = reclaimSummary();
    if (!reclaimed.isEmpty())
        text += QLatin1Char(' ') + reclaimed;
    if (text == m_resetSummary)
        return;
    m_resetSummary = text;
    Q_EMIT resetChanged();
}

void AboutController::onEventCacheCleared(quint64 opId, bool ok)
{
    if (opId == 0 || opId != m_eventCacheOp)
        return;
    if (ok && m_client && m_client->reportsCacheCompaction())
        m_eventCompaction = {m_eventCacheOp, true, false, {}, 0, 0};
    m_eventCacheOp = 0;
    stepFinished(tr("event cache"), ok);
}

void AboutController::stepFinished(const QString &what, bool ok)
{
    if (m_resetState != QLatin1String("running"))
        return;
    if (ok)
        m_resetDone.append(what);
    else
        m_resetFailed.append(what);
    if (--m_resetPending <= 0)
        finishReset(false);
}

void AboutController::finishReset(bool timedOut)
{
    m_resetWatchdog.stop();
    m_mediaOp = 0;
    m_eventCacheOp = 0;
    if (timedOut) {
        m_resetState = QStringLiteral("failed");
        m_resetSummary = tr("Clearing did not finish. Some of the cache may "
                            "still be on disk; you can try again.");
    } else if (m_resetFailed.isEmpty() && !m_resetDone.isEmpty()) {
        m_resetState = QStringLiteral("done");
        if (m_mediaOutcome == QLatin1String("nothing_to_clean")) {
            m_clearSummary = tr("Cleared the event cache and the search index; "
                                "the media cache had nothing to remove. Your "
                                "sign-in and encryption keys were not touched.");
        } else if (m_mediaOutcome == QLatin1String("clean_unverified")) {
            m_clearSummary = tr("Cleared the event cache and the search index. "
                                "The media cache clear could not be verified. "
                                "Your sign-in and encryption keys were not "
                                "touched.");
        } else {
            m_clearSummary = tr("Cleared the event cache, the media cache and "
                                "the search index. Your sign-in and encryption "
                                "keys were not touched.");
        }
        m_resetSummary = m_clearSummary;
        const QString reclaimed = reclaimSummary();
        if (!reclaimed.isEmpty())
            m_resetSummary += QLatin1Char(' ') + reclaimed;
        if ((m_eventCompaction.expected && !m_eventCompaction.got)
            || (m_mediaCompaction.expected && !m_mediaCompaction.got))
            m_compactionWatchdog.start();
    } else if (m_resetDone.isEmpty()) {
        m_resetState = QStringLiteral("failed");
        m_resetSummary = tr("Nothing was cleared (%1). Your sign-in and "
                            "encryption keys were not touched.")
                             .arg(m_resetFailed.join(QStringLiteral(", ")));
    } else {
        m_resetState = QStringLiteral("failed");
        m_resetSummary = tr("Cleared: %1. Could not clear: %2. Your sign-in "
                            "and encryption keys were not touched.")
                             .arg(m_resetDone.join(QStringLiteral(", ")),
                                  m_resetFailed.join(QStringLiteral(", ")));
    }
    Q_EMIT resetChanged();
    if (m_resetDone.contains(tr("event cache")))
        Q_EMIT eventCacheWasCleared();
}

void AboutController::loadAccountData(const QString &roomId)
{
    m_entries.clear();
    m_truncated = false;
    m_accountDataError.clear();
    m_accountDataRoom = roomId;
    m_accountDataOp = m_client ? m_client->requestAccountDataListing(roomId) : 0;
    m_accountDataState = m_accountDataOp != 0 ? QStringLiteral("loading")
                                              : QStringLiteral("unsupported");
    Q_EMIT accountDataChanged();
}

void AboutController::onAccountData(quint64 opId, const QVariantMap &listing)
{
    if (opId == 0 || opId != m_accountDataOp)
        return;
    m_accountDataOp = 0;
    if (listing.value(QStringLiteral("ok")).toBool()) {
        m_entries = listing.value(QStringLiteral("entries")).toList();
        m_truncated = listing.value(QStringLiteral("truncated")).toBool();
        m_accountDataState = QStringLiteral("ready");
    } else {
        m_entries.clear();
        m_accountDataState = QStringLiteral("failed");
        m_accountDataError =
            categoryText(listing.value(QStringLiteral("category")).toString());
    }
    Q_EMIT accountDataChanged();
}

void AboutController::clearAccountData()
{
    m_accountDataOp = 0;
    m_entries.clear();
    m_truncated = false;
    m_accountDataRoom.clear();
    m_accountDataError.clear();
    m_accountDataState = QStringLiteral("idle");
    Q_EMIT accountDataChanged();
}

void AboutController::requestUserClients(const QString &userId)
{
    if (!m_client || userId.isEmpty())
        return;
    const auto known = m_userClients.constFind(userId);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool refresh = false;
    if (known != m_userClients.cend()) {
        const QString state = known->value(QStringLiteral("state")).toString();
        if (state == QLatin1String("loading"))
            return;
        if (state != QLatin1String("failed")) {
            if (now - m_userClientAskedMs.value(userId, 0) < m_clientsRefreshMs)
                return;
            refresh = true;
        }
    }
    const quint64 op = m_client->requestUserClients(userId);
    m_userClientAskedMs.insert(userId, now);
    if (refresh) {
        if (op != 0) {
            m_userClientOps.insert(op, userId);
            m_userClientRefreshOps.insert(op);
        }
        return;
    }
    QVariantMap row{{QStringLiteral("devices"), QVariantList{}}};
    row.insert(QStringLiteral("state"), op != 0 ? QStringLiteral("loading")
                                                : QStringLiteral("failed"));
    m_userClients.insert(userId, row);
    if (op != 0)
        m_userClientOps.insert(op, userId);
    ++m_clientsRevision;
    Q_EMIT userClientsChanged();
}

QVariantMap AboutController::userClients(const QString &userId) const
{
    const auto it = m_userClients.constFind(userId);
    if (it != m_userClients.constEnd())
        return *it;
    return QVariantMap{{QStringLiteral("state"), QStringLiteral("idle")},
                       {QStringLiteral("devices"), QVariantList{}}};
}

void AboutController::onUserClients(quint64 opId, const QVariantMap &result)
{
    const auto op = m_userClientOps.find(opId);
    if (op == m_userClientOps.end())
        return;
    const QString userId = op.value();
    m_userClientOps.erase(op);
    const bool wasRefresh = m_userClientRefreshOps.remove(opId);
    if (wasRefresh && !result.value(QStringLiteral("ok")).toBool()
        && m_userClients.contains(userId))
        return;
    m_userClients.insert(
        userId, QVariantMap{
            {QStringLiteral("state"), result.value(QStringLiteral("ok")).toBool()
                 ? QStringLiteral("ready") : QStringLiteral("failed")},
            {QStringLiteral("devices"), result.value(QStringLiteral("devices"))},
            {QStringLiteral("identity"), result.value(QStringLiteral("identity"))},
            {QStringLiteral("isOwnUser"), result.value(QStringLiteral("isOwnUser"))},
            {QStringLiteral("accountUserId"),
             result.value(QStringLiteral("accountUserId"))},
            {QStringLiteral("identityQuery"),
             result.value(QStringLiteral("identityQuery"))}});
    ++m_clientsRevision;
    Q_EMIT userClientsChanged();
}

void AboutController::clearUserClients()
{
    if (m_userClients.isEmpty() && m_userClientOps.isEmpty())
        return;
    m_userClients.clear();
    m_userClientOps.clear();
    m_userClientRefreshOps.clear();
    m_userClientAskedMs.clear();
    ++m_clientsRevision;
    Q_EMIT userClientsChanged();
}

void AboutController::onLoggedOut()
{
    clearUserClients();
    m_homeserverOp = 0;
    m_homeserver.clear();
    m_homeserverState = QStringLiteral("idle");
    m_resetWatchdog.stop();
    m_compactionWatchdog.stop();
    m_eventCompaction = {};
    m_mediaCompaction = {};
    m_mediaOp = 0;
    m_mediaOutcome.clear();
    m_eventCacheOp = 0;
    m_resetState = QStringLiteral("idle");
    m_resetSummary.clear();
    clearAccountData();
    Q_EMIT homeserverChanged();
    Q_EMIT resetChanged();
}
