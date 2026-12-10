#include "models/WidgetController.h"

#include <QJsonDocument>
#include <QUuid>

#include "app/UrlLauncher.h"
#include "matrix/MatrixClient.h"

#include <QUrl>

namespace {
QString stableKey(const QVariantMap &row)
{
    const QString key = row.value(QStringLiteral("stateKey")).toString();
    return key.isEmpty() ? row.value(QStringLiteral("id")).toString() : key;
}

bool canOpenUrl(const QUrl &url)
{
    return url.isValid() && url.scheme() == QLatin1String("https")
        && lightning::urls::isOpenableExternally(url);
}

QString originOf(const QUrl &url)
{
    if (!url.isValid() || url.host().isEmpty())
        return {};
    QString host = url.host();
    if (host.contains(QLatin1Char(':')))
        host = QLatin1Char('[') + host + QLatin1Char(']');
    QString origin = url.scheme().toLower() + QStringLiteral("://") + host;
    if (url.port() != -1)
        origin += QLatin1Char(':') + QString::number(url.port());
    return origin;
}
}

WidgetController::WidgetController(QObject *parent)
    : QAbstractListModel(parent)
    , m_opener(&lightning::urls::openExternally)
{
    m_readDeadline.setSingleShot(true);
    m_readDeadline.setTimerType(Qt::PreciseTimer);
    connect(&m_readDeadline, &QTimer::timeout, this,
            &WidgetController::checkReadDeadline);
}

void WidgetController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    retireReads(true);
    clear();
    if (!m_client) {
        Q_EMIT stateChanged();
        return;
    }
    const quint64 bridge = m_reads.bridge();
    connect(m_client, &MatrixClient::roomWidgetsReceived, this,
            [this, bridge](quint64 opId, const QString &roomId, bool ok,
                   bool canManage, const QVariantList &widgets) {
        if (bridge != m_reads.bridge() || m_pendingOp == 0
            || opId != m_pendingOp || roomId != m_roomId)
            return;
        const auto settled = m_reads.settle(
            m_reads.bridge(), opId, m_lifecycle,
            ok ? matrix::operations::Outcome::Succeeded
               : matrix::operations::Outcome::Failed);
        if (settled.verdict != matrix::pending::Settlement::Won
            && settled.verdict != matrix::pending::Settlement::Late)
            return;
        if (settled.context.roomId != m_roomId)
            return;
        m_readDeadline.stop();
        m_pendingOp = 0;
        if (!ok) {
            setState(QStringLiteral("error"));
            return;
        }
        m_canManage = canManage;
        beginResetModel();
        m_rows.clear();
        for (const QVariant &value : widgets)
            m_rows.append(value.toMap());
        endResetModel();
        notePendingAgainstSnapshot();
        setState(QStringLiteral("ready"));
    });
    connect(m_client, &MatrixClient::roomWidgetWritten, this,
            [this, bridge](quint64 opId, const QString &roomId, bool ok,
                   const QString &category) {
        if (bridge != m_reads.bridge() || opId == 0 || opId != m_writeOp)
            return;
        m_writeOp = 0;
        if (roomId != m_roomId) {
            Q_EMIT stateChanged();
            return;
        }
        if (ok) {
            if (m_pendingOp != 0) {
                m_readDeadline.stop();
                m_reads.supersedeRead(m_pendingOp);
                m_pendingOp = 0;
            }
            refresh();
        }
        const QString error = ok ? QString() : category;
        if (error != m_lastWriteError) {
            m_lastWriteError = error;
            Q_EMIT lastWriteErrorChanged();
        }
        Q_EMIT stateChanged();
        Q_EMIT writeFinished(ok, category);
    });
    connect(m_client, &MatrixClient::loggedOut, this, [this, bridge] {
        if (bridge == m_reads.bridge())
            clear();
    });
    Q_EMIT stateChanged();
}

void WidgetController::setPresentation(const QString &themeName,
                                       const QString &language)
{
    m_themeName = themeName;
    m_language = language;
}

bool WidgetController::supported() const
{
    return m_client && m_client->supportsWidgets();
}

void WidgetController::setRoomId(const QString &roomId)
{
    if (m_roomId == roomId)
        return;
    m_roomId = roomId;
    retireReads(false);
    invalidatePending();
    m_lastReviewKey.clear();
    ++m_generation;
    m_pendingOp = 0;
    m_writeOp = 0;
    m_canManage = false;
    if (!m_lastWriteError.isEmpty()) {
        m_lastWriteError.clear();
        Q_EMIT lastWriteErrorChanged();
    }
    beginResetModel();
    m_rows.clear();
    endResetModel();
    Q_EMIT roomIdChanged();
    setState(QStringLiteral("idle"));
    Q_EMIT stateChanged();
}

bool WidgetController::urlIsAcceptable(const QString &text) const
{
    const QUrl url(text.trimmed(), QUrl::StrictMode);
    return url.isValid() && url.scheme().toLower() == QLatin1String("https")
        && !url.host().isEmpty() && url.userInfo().isEmpty()
        && !lightning::urls::isCredentialBearingMatrixUrl(url);
}

QJsonObject WidgetController::widgetContent(const QString &kind,
                                            const QString &name,
                                            const QString &url,
                                            const QString &creatorUserId)
{
    QJsonObject content{
        { QStringLiteral("type"), kind },
        { QStringLiteral("url"), url.trimmed() },
        { QStringLiteral("name"), name.trimmed() },
        { QStringLiteral("creatorUserId"), creatorUserId },
        { QStringLiteral("waitForIframeLoad"), true },
    };
    QJsonObject data;
    if (kind == QLatin1String("m.jitsi")) {
        const QUrl u(url.trimmed());
        const QString conference =
            u.path().section(QLatin1Char('/'), 0, 0, QString::SectionSkipEmpty);
        data.insert(QStringLiteral("domain"), u.host());
        data.insert(QStringLiteral("conferenceId"), conference);
        data.insert(QStringLiteral("isAudioOnly"), false);
    }
    content.insert(QStringLiteral("data"), data);
    return content;
}

void WidgetController::addWidget(const QString &kind, const QString &name,
                                 const QString &url)
{
    if (!supported() || m_roomId.isEmpty() || m_writeOp != 0 || !m_canManage)
        return;
    static const QStringList kKinds{
        QStringLiteral("m.custom"), QStringLiteral("m.etherpad"),
        QStringLiteral("m.jitsi"), QStringLiteral("m.video"),
        QStringLiteral("m.image"), QStringLiteral("m.grafana"),
    };
    if (!kKinds.contains(kind) || !urlIsAcceptable(url))
        return;
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QJsonObject content = widgetContent(
        kind, name.isEmpty() ? kind : name, url, m_client->currentUserId());
    const quint64 op = m_client->writeRoomWidget(
        m_roomId, id,
        QString::fromUtf8(QJsonDocument(content).toJson(QJsonDocument::Compact)));
    if (op == 0) {
        Q_EMIT writeFinished(false, QStringLiteral("rejected"));
        return;
    }
    m_writeOp = op;
    Q_EMIT stateChanged();
}

void WidgetController::removeWidget(int row)
{
    if (!supported() || m_roomId.isEmpty() || m_writeOp != 0 || !m_canManage)
        return;
    if (row < 0 || row >= m_rows.size())
        return;
    const QVariantMap &target = m_rows.at(row);
    if (target.value(QStringLiteral("removable"), true).toBool() == false)
        return;
    const QString id = target.value(QStringLiteral("stateKey"),
                                    target.value(QStringLiteral("id"))).toString();
    if (id.isEmpty())
        return;
    const quint64 op = m_client->writeRoomWidget(m_roomId, id,
                                                 QStringLiteral("{}"));
    if (op == 0) {
        Q_EMIT writeFinished(false, QStringLiteral("rejected"));
        return;
    }
    m_writeOp = op;
    Q_EMIT stateChanged();
}

void WidgetController::clear()
{
    retireReads(false);
    invalidatePending();
    m_lastReviewKey.clear();
    ++m_generation;
    m_pendingOp = 0;
    m_writeOp = 0;
    m_canManage = false;
    beginResetModel();
    m_rows.clear();
    endResetModel();
    setState(QStringLiteral("idle"));
}

void WidgetController::retireReads(bool newBridge)
{
    m_readDeadline.stop();
    if (newBridge) {
        m_reads.retireBridge();
        m_lifecycle = 1;
    } else {
        m_reads.retireLifecycle(m_lifecycle);
        ++m_lifecycle;
    }
    m_pendingOp = 0;
}

void WidgetController::checkReadDeadline()
{
    const QList<matrix::pending::Expired> expired = m_reads.expire();
    for (const auto &entry : expired) {
        if (entry.opId == m_pendingOp)
            setState(QStringLiteral("no_answer"));
    }
}

void WidgetController::setReadDeadlineMs(int ms)
{
    const int next = ms > 0 ? ms : int(matrix::pending::kReadDefaultMs);
    if (m_readDeadlineMs == next)
        return;
    m_readDeadlineMs = next;
    Q_EMIT stateChanged();
}

void WidgetController::setState(const QString &state)
{
    if (m_state == state)
        return;
    m_state = state;
    Q_EMIT stateChanged();
}

void WidgetController::refresh()
{
    if (!supported() || m_roomId.isEmpty())
        return;
    if (m_pendingOp != 0) {
        const matrix::pending::State tracked = m_reads.stateOf(m_pendingOp);
        if (tracked == matrix::pending::State::Tentative
            || tracked == matrix::pending::State::Pending
            || tracked == matrix::pending::State::CancelRequested)
            return;
        // A retry takes a new identity; the old ticket stays tombstoned so its
        // late answer is recognised and dropped.
        m_readDeadline.stop();
        m_reads.supersedeRead(m_pendingOp);
        m_pendingOp = 0;
    }
    const QString language = m_language;
    const QString theme = m_themeName;
    const quint64 op = m_client->roomWidgets(m_roomId, theme, language);
    if (op == 0) {
        setState(QStringLiteral("error"));
        return;
    }
    const matrix::pending::Timing timing{ matrix::pending::Timing::Mode::Read,
                                          m_readDeadlineMs };
    const matrix::operations::Context context{
        QStringLiteral("room_widgets"), m_roomId
    };
    if (m_reads.begin(op, m_lifecycle, timing, context)
            != matrix::pending::Admission::Accepted
        || !m_reads.accept(op)) {
        setState(QStringLiteral("error"));
        return;
    }
    m_pendingOp = op;
    m_readDeadline.start(m_readDeadlineMs + 1);
    setState(QStringLiteral("loading"));
}

int WidgetController::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant WidgetController::data(const QModelIndex &index, int role) const
{
    if (index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const QVariantMap &row = m_rows.at(index.row());
    switch (role) {
    case WidgetIdRole:  return row.value(QStringLiteral("id"));
    case CreatorRole:   return row.value(QStringLiteral("creator"));
    case KindRole:      return row.value(QStringLiteral("kind"));
    case NameRole:      return row.value(QStringLiteral("name"));
    case RefusalRole:   return row.value(QStringLiteral("refusal"));
    case DisclosesRole: return row.value(QStringLiteral("discloses"));
    case OpenableRole:
        return !row.value(QStringLiteral("url")).toString().isEmpty();
    case StateKeyRole:  return row.value(QStringLiteral("stateKey"));
    // Absent (mock rows, older payloads) reads as removable, like
    // removeWidget().
    case RemovableRole: return row.value(QStringLiteral("removable"), true);
    case AdaptedRole:   return row.value(QStringLiteral("adapted"), false);
    case OriginalOriginRole:
        return row.value(QStringLiteral("originalOrigin"));
    default: return {};
    }
}

QHash<int, QByteArray> WidgetController::roleNames() const
{
    return {
        { WidgetIdRole,  "widgetId" },
        { CreatorRole,   "creator" },
        { KindRole,      "kind" },
        { NameRole,      "name" },
        { RefusalRole,   "refusal" },
        { DisclosesRole, "discloses" },
        { OpenableRole,  "openable" },
        { StateKeyRole,  "stateKey" },
        { RemovableRole, "removable" },
        { AdaptedRole,   "adapted" },
        { OriginalOriginRole, "originalOrigin" },
    };
}

void WidgetController::invalidatePending()
{
    m_pending = PendingOpen{};
}

void WidgetController::setOpenerForTest(Opener opener)
{
    m_opener = opener ? opener : Opener(&lightning::urls::openExternally);
}

QVariantMap WidgetController::buildReview(int row, bool armTicket,
                                          bool requireOpenable)
{
    if (row < 0 || row >= m_rows.size())
        return {};
    const QVariantMap &target = m_rows.at(row);
    const QString address = target.value(QStringLiteral("url")).toString();
    const QString key = stableKey(target);
    const QStringList discloses =
        target.value(QStringLiteral("discloses")).toStringList();
    const QUrl url(address);
    const QString refusal = target.value(QStringLiteral("refusal")).toString();
    const bool adapted = target.value(QStringLiteral("adapted"), false).toBool();
    const QString origin = originOf(url);
    const bool openable =
        !address.isEmpty() && !key.isEmpty() && refusal.isEmpty()
        && canOpenUrl(url);
    const bool armed = armTicket && !key.isEmpty() && !address.isEmpty()
        && (openable || !requireOpenable);
    if (armed) {
        m_pending.ticket = m_nextTicket++;
        m_pending.roomId = m_roomId;
        m_pending.generation = m_generation;
        m_pending.stateKey = key;
        m_pending.url = address;
        m_pending.discloses = discloses;
    }
    return {
        { QStringLiteral("ticket"),
          armed ? QString::number(m_pending.ticket) : QString() },
        { QStringLiteral("name"), target.value(QStringLiteral("name")) },
        { QStringLiteral("creator"), target.value(QStringLiteral("creator")) },
        { QStringLiteral("origin"), origin },
        { QStringLiteral("discloses"), discloses },
        { QStringLiteral("openable"), openable },
        { QStringLiteral("refusal"), refusal },
        { QStringLiteral("adapted"), adapted },
        { QStringLiteral("originalOrigin"),
          target.value(QStringLiteral("originalOrigin")) },
        { QStringLiteral("adaptedNotice"),
          adapted ? tr("Opens the Jitsi meeting directly at %1").arg(origin)
                  : QString() },
    };
}

QVariantMap WidgetController::prepareOpen(int row)
{
    invalidatePending();
    if (row < 0 || row >= m_rows.size()) {
        m_lastReviewKey.clear();
        return {};
    }
    const QVariantMap &target = m_rows.at(row);
    m_lastReviewKey = stableKey(target);
    m_lastReviewRoomId = m_roomId;
    m_lastReviewGeneration = m_generation;
    return buildReview(row, true, false);
}

QVariantMap WidgetController::previewOpen()
{
    if (m_lastReviewKey.isEmpty() || m_lastReviewRoomId != m_roomId
        || m_lastReviewGeneration != m_generation)
        return {};
    for (int row = 0; row < m_rows.size(); ++row) {
        if (stableKey(m_rows.at(row)) == m_lastReviewKey)
            return buildReview(row, false, false);
    }
    return {};
}

QVariantMap WidgetController::reprepareOpen()
{
    invalidatePending();
    if (m_lastReviewKey.isEmpty() || m_lastReviewRoomId != m_roomId
        || m_lastReviewGeneration != m_generation)
        return {};
    for (int row = 0; row < m_rows.size(); ++row) {
        if (stableKey(m_rows.at(row)) == m_lastReviewKey)
            return buildReview(row, true, true);
    }
    return {};
}

void WidgetController::notePendingAgainstSnapshot()
{
    if (m_pending.ticket == 0 || !m_pending.terminal.isEmpty()
        || m_pending.roomId != m_roomId
        || m_pending.generation != m_generation)
        return;
    for (const QVariantMap &row : m_rows) {
        if (stableKey(row) != m_pending.stateKey)
            continue;
        if (row.value(QStringLiteral("url")).toString() != m_pending.url
            || row.value(QStringLiteral("discloses")).toStringList()
                   != m_pending.discloses)
            m_pending.terminal = QStringLiteral("changed");
        return;
    }
    m_pending.terminal = QStringLiteral("gone");
}

QString WidgetController::confirmOpen(const QString &ticket)
{
    if (m_pending.ticket == 0 || ticket != QString::number(m_pending.ticket))
        return QStringLiteral("stale");
    const PendingOpen pending = m_pending;
    m_pending = PendingOpen{};
    if (!pending.terminal.isEmpty())
        return pending.terminal;
    if (pending.roomId != m_roomId || pending.generation != m_generation)
        return QStringLiteral("stale");
    QVariantMap current;
    bool found = false;
    for (const QVariantMap &row : m_rows) {
        if (stableKey(row) == pending.stateKey) {
            current = row;
            found = true;
            break;
        }
    }
    if (!found)
        return QStringLiteral("gone");
    if (current.value(QStringLiteral("url")).toString() != pending.url
        || current.value(QStringLiteral("discloses")).toStringList()
               != pending.discloses)
        return QStringLiteral("changed");
    if (!current.value(QStringLiteral("refusal")).toString().isEmpty())
        return QStringLiteral("refused");
    const QUrl url(pending.url);
    if (!canOpenUrl(url))
        return QStringLiteral("refused");
    return m_opener(url) ? QStringLiteral("opened")
                         : QStringLiteral("launch_failed");
}

void WidgetController::cancelOpen()
{
    invalidatePending();
}

QString WidgetController::openOutcomeText(const QString &category) const
{
    if (category == QLatin1String("stale"))
        return tr("The widget list changed while this was open. Review the "
                  "widget again before Lightning opens it.");
    if (category == QLatin1String("changed"))
        return tr("This widget is not the one you reviewed. Check the new "
                  "address and details before opening it.");
    if (category == QLatin1String("gone"))
        return tr("This widget is no longer in the room.");
    if (category == QLatin1String("refused"))
        return tr("Lightning will not open this widget's address.");
    if (category == QLatin1String("launch_failed"))
        return tr("Lightning could not start your browser.");
    return {};
}

QVariantMap WidgetController::rowAt(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return {};
    return m_rows.at(row);
}

QString WidgetController::disclosureText(const QString &key) const
{
    if (key == QLatin1String("user_id"))
        return tr("Your full Matrix ID");
    if (key == QLatin1String("display_name"))
        return tr("Your display name");
    if (key == QLatin1String("avatar_url"))
        return tr("A link to your profile picture");
    if (key == QLatin1String("device_id"))
        return tr("This device's ID");
    if (key == QLatin1String("room_id"))
        return tr("Which room you opened it from");
    if (key == QLatin1String("theme"))
        return tr("Which theme you use");
    if (key == QLatin1String("language"))
        return tr("Which language you use");
    if (key == QLatin1String("homeserver"))
        return tr("Your homeserver's address");
    if (key == QLatin1String("connection"))
        return tr("Your IP address, and anything your browser normally sends");
    return tr("Something this build does not recognise (%1)").arg(key);
}

QString WidgetController::refusalText(const QString &reason) const
{
    if (reason == QLatin1String("not_https"))
        return tr("This widget's address is not HTTPS, so Lightning will not "
                  "open it.");
    if (reason == QLatin1String("has_userinfo"))
        return tr("This widget's address hides its real site behind a name "
                  "before the @, so Lightning will not open it.");
    if (reason == QLatin1String("credential_bearing"))
        return tr("This widget's address carries a Matrix access token or "
                  "points at Matrix media, so Lightning will not open it.");
    if (reason == QLatin1String("templated_authority"))
        return tr("This widget builds its own address out of your profile, "
                  "which could send your details anywhere. Lightning will not "
                  "open it.");
    if (reason == QLatin1String("no_host"))
        return tr("This widget's address names no site.");
    if (reason == QLatin1String("not_a_url"))
        return tr("This widget's address is not a valid web address.");
    if (reason == QLatin1String("jitsi_wrapper_unsupported"))
        return tr("This Jitsi widget only works inside Element. Ask for a "
                  "direct meeting link, or add one with Add widget.");
    return tr("Lightning cannot open this widget.");
}
