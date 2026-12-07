#include "models/OfflinePackController.h"

#include "matrix/MatrixClient.h"
#include "storage/AppDataPaths.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>

Q_LOGGING_CATEGORY(lcOfflinePack, "lightning.offlinepack")

OfflinePackController::OfflinePackController(QObject *parent)
    : QObject(parent)
{
}

void OfflinePackController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    m_packs.clear();
    if (m_client) {
        connect(m_client, &MatrixClient::roomSearchCoverageReceived, this,
                [this](quint64 opId, const QString &roomId,
                       const QVariantMap &coverage) {
                    onCoverage(opId, roomId, coverage);
                });
        connect(m_client, &MatrixClient::searchIndexDeepened, this,
                [this](quint64, bool ok, const QString &roomId, int,
                       bool reachedStart, int written, qint64,
                       const QString &category) {
                    onDeepened(roomId, ok, reachedStart, written, category);
                });
        connect(m_client, &MatrixClient::loggedOut, this, [this] {
            m_packs.clear();
            Q_EMIT packsChanged();
            Q_EMIT availableChanged();
        });
        connect(m_client, &MatrixClient::loginSucceeded, this, [this] {
            load();
            Q_EMIT availableChanged();
        });
    }
    load();
    Q_EMIT availableChanged();
    Q_EMIT packsChanged();
}

bool OfflinePackController::available() const
{
    return m_client && m_client->supportsLocalSearch();
}

QVariantList OfflinePackController::packs() const
{
    QVariantList out;
    out.reserve(m_packs.size());
    for (const Pack &pack : m_packs) {
        QVariantMap row;
        row.insert(QStringLiteral("roomId"), pack.roomId);
        row.insert(QStringLiteral("roomName"),
                   pack.roomName.isEmpty() ? pack.roomId : pack.roomName);
        row.insert(QStringLiteral("addedMs"), pack.addedMs);
        row.insert(QStringLiteral("scanning"), pack.scanning);
        row.insert(QStringLiteral("failure"), pack.failure);
        row.insert(QStringLiteral("state"),
                   pack.coverage.value(QStringLiteral("state")).toString());
        row.insert(QStringLiteral("messages"),
                   pack.coverage.value(QStringLiteral("messages"), -1).toInt());
        row.insert(QStringLiteral("undecryptable"),
                   pack.coverage.value(QStringLiteral("undecryptable"))
                       .toInt());
        row.insert(QStringLiteral("oldestMs"),
                   pack.coverage.value(QStringLiteral("oldest_ms"))
                       .toLongLong());
        row.insert(QStringLiteral("reachedStart"),
                   pack.coverage.value(QStringLiteral("reached_start"))
                       .toBool());
        out.append(row);
    }
    return out;
}

bool OfflinePackController::isPacked(const QString &roomId) const
{
    return find(roomId) != nullptr;
}

void OfflinePackController::addPack(const QString &roomId,
                                    const QString &roomName)
{
    if (roomId.isEmpty() || !m_client)
        return;
    Pack *existing = find(roomId);
    if (existing) {
        if (!roomName.isEmpty())
            existing->roomName = roomName;
        return;
    }
    if (m_packs.size() >= kMaxPacks)
        m_packs.removeFirst();
    Pack pack;
    pack.roomId = roomId;
    pack.roomName = roomName;
    pack.addedMs = QDateTime::currentMSecsSinceEpoch();
    m_packs.append(pack);
    Pack &added = m_packs.last();
    save();
    qCInfo(lcOfflinePack) << "offline pack added packs=" << m_packs.size();
    if (m_client->supportsLocalSearch()) {
        added.deepenOp = m_client->deepenSearchIndex(roomId);
        added.scanning = added.deepenOp != 0;
    }
    requestCoverage(added);
    Q_EMIT packsChanged();
}

void OfflinePackController::removePack(const QString &roomId)
{
    Pack *pack = find(roomId);
    if (!pack)
        return;
    if (m_client) {
        if (pack->coverageOp != 0)
            m_client->cancelRoomSearchIndex(pack->coverageOp);
        if (pack->deepenOp != 0)
            m_client->cancelRoomSearchIndex(pack->deepenOp);
    }
    for (int i = 0; i < m_packs.size(); ++i) {
        if (m_packs.at(i).roomId == roomId) {
            m_packs.removeAt(i);
            break;
        }
    }
    save();
    qCInfo(lcOfflinePack) << "offline pack removed packs=" << m_packs.size();
    Q_EMIT packsChanged();
}

void OfflinePackController::refreshCoverage()
{
    if (!m_client)
        return;
    for (Pack &pack : m_packs)
        requestCoverage(pack);
}

void OfflinePackController::requestCoverage(Pack &pack)
{
    if (!m_client || pack.roomId.isEmpty())
        return;
    if (pack.coverageOp != 0)
        return; // an answer is already in flight
    pack.coverageOp = m_client->requestRoomSearchCoverage(pack.roomId);
}

void OfflinePackController::onCoverage(quint64 opId, const QString &roomId,
                                       const QVariantMap &coverage)
{
    Pack *pack = find(roomId);
    if (!pack || opId == 0 || opId != pack->coverageOp)
        return;
    pack->coverageOp = 0;
    pack->coverage = coverage;
    Q_EMIT packsChanged();
}

void OfflinePackController::onDeepened(const QString &roomId, bool ok,
                                       bool, int, const QString &category)
{
    Pack *pack = find(roomId);
    if (!pack)
        return;
    pack->scanning = false;
    pack->deepenOp = 0;
    pack->failure = ok ? QString() : category;
    if (ok)
        requestCoverage(*pack);
    Q_EMIT packsChanged();
}

QString OfflinePackController::listPath() const
{
    if (!m_client)
        return {};
    const QString account = m_client->currentUserId();
    if (account.isEmpty())
        return {};
    const QString root = matrix::app_data::accountRoot(account);
    if (root.isEmpty())
        return {};
    return root + QStringLiteral("/offline-packs.json");
}

void OfflinePackController::load()
{
    m_packs.clear();
    const QString path = listPath();
    if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
            const QJsonArray entries = doc.object()
                .value(QStringLiteral("packs")).toArray();
            for (const QJsonValue &value : entries) {
                const QJsonObject o = value.toObject();
                Pack pack;
                pack.roomId = o.value(QStringLiteral("roomId")).toString();
                pack.roomName = o.value(QStringLiteral("roomName")).toString();
                pack.addedMs =
                    qint64(o.value(QStringLiteral("addedMs")).toDouble());
                if (!pack.isValid() || find(pack.roomId))
                    continue;
                if (m_packs.size() >= kMaxPacks)
                    break;
                m_packs.append(pack);
            }
        }
    }
    Q_EMIT packsChanged();
}

void OfflinePackController::save()
{
    const QString path = listPath();
    if (path.isEmpty())
        return;
    if (m_packs.isEmpty()) {
        QFile::remove(path);
        return;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonArray entries;
    for (const Pack &pack : std::as_const(m_packs)) {
        QJsonObject o;
        o.insert(QStringLiteral("roomId"), pack.roomId);
        o.insert(QStringLiteral("roomName"), pack.roomName);
        o.insert(QStringLiteral("addedMs"), double(pack.addedMs));
        entries.append(o);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("packs"), entries);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit())
        return;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

OfflinePackController::Pack *
OfflinePackController::find(const QString &roomId)
{
    if (roomId.isEmpty())
        return nullptr;
    for (Pack &pack : m_packs) {
        if (pack.roomId == roomId)
            return &pack;
    }
    return nullptr;
}

const OfflinePackController::Pack *
OfflinePackController::find(const QString &roomId) const
{
    if (roomId.isEmpty())
        return nullptr;
    for (const Pack &pack : m_packs) {
        if (pack.roomId == roomId)
            return &pack;
    }
    return nullptr;
}
