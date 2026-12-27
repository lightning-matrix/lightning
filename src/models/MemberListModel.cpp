#include "models/MemberListModel.h"

#include <QFutureWatcher>
#include <QPromise>
#include <QThreadPool>

#include <algorithm>
#include <utility>

namespace {

using matrix::RosterMember;

qlonglong levelOf(const RosterMember &member, qlonglong usersDefault)
{
    return member.powerKnown ? member.powerLevel : usersDefault;
}

// Above this many changed rows a view is better off starting over.
constexpr int kMaxPatchedRows = 200;

}

MemberListModel::MemberListModel(bool grouped, QObject *parent)
    : QAbstractListModel(parent)
    , m_grouped(grouped)
{
}

MemberListModel::Lines MemberListModel::run(const Query &query)
{
    Lines out;
    if (!query.roster)
        return out;
    const QList<RosterMember> &members = query.roster->members;
    const QString needle = query.needle.trimmed();
    const bool everyone = query.membership.isEmpty();
    const RosterMember::State wanted = matrix::rosterState(query.membership);
    const bool byDate = query.order == QLatin1String("newest")
        || query.order == QLatin1String("oldest");
    const bool newest = query.order == QLatin1String("newest");
    const bool byName = query.order == QLatin1String("name");

    struct Item {
        int index;
        qlonglong level;
        QString key;
    };
    QList<Item> kept;
    kept.reserve(members.size());
    for (int i = 0; i < members.size(); ++i) {
        const RosterMember &member = members.at(i);
        if (!everyone && member.state != wanted)
            continue;
        const QString own = query.personalNames.isEmpty()
            ? QString() : query.personalNames.value(member.userId);
        if (!needle.isEmpty()
            && !member.displayName.contains(needle, Qt::CaseInsensitive)
            && !member.userId.contains(needle, Qt::CaseInsensitive)
            && !own.contains(needle, Qt::CaseInsensitive))
            continue;
        kept.append(Item{ i, levelOf(member, query.usersDefault),
                          !own.isEmpty() ? own
                          : member.displayName.isEmpty() ? member.userId
                                                         : member.displayName });
    }

    // Equal rows fall back to the index, which is the user id order.
    if (byDate) {
        std::sort(kept.begin(), kept.end(), [&](const Item &a, const Item &b) {
            const qint64 left = members.at(a.index).joinedAtMs;
            const qint64 right = members.at(b.index).joinedAtMs;
            if ((left > 0) != (right > 0))
                return left > 0;
            if (left > 0 && left != right)
                return newest ? left > right : left < right;
            return a.index < b.index;
        });
    } else {
        std::sort(kept.begin(), kept.end(), [&](const Item &a, const Item &b) {
            if (a.level != b.level)
                return a.level > b.level;
            if (!byName) {
                const auto left = members.at(a.index).state;
                const auto right = members.at(b.index).state;
                if (left != right)
                    return left < right;
            }
            const int order = a.key.compare(b.key, Qt::CaseInsensitive);
            return order != 0 ? order < 0 : a.index < b.index;
        });
    }

    out.lines.reserve(kept.size() + 8);
    for (const Item &item : std::as_const(kept)) {
        if (query.grouped && !byDate) {
            if (out.headers.isEmpty() || out.headers.constLast().level != item.level) {
                out.headers.append(Header{ item.level, 0 });
                out.lines.append(~int(out.headers.size() - 1));
            }
            ++out.headers.last().count;
        }
        out.lines.append(item.index);
    }
    return out;
}

void MemberListModel::setRoleLabels(std::function<QString(qlonglong)> labels)
{
    m_roleLabels = std::move(labels);
}

void MemberListModel::setRoster(const matrix::MemberRosterPtr &roster,
                                const QHash<QString, QString> &personalNames,
                                qlonglong usersDefault)
{
    ++m_ticket;
    m_source = Source{ roster, usersDefault };
    m_personalNames = personalNames;
    // Another room's people must not stay on screen while a search runs.
    if (!roster)
        apply(m_source, Lines{}, true);
    recompute();
}

void MemberListModel::setActive(bool active)
{
    if (m_active == active)
        return;
    m_active = active;
    Q_EMIT activeChanged();
    if (m_active && m_owed)
        recompute();
}

void MemberListModel::setNeedle(const QString &needle)
{
    if (m_needle == needle)
        return;
    m_needle = needle;
    Q_EMIT needleChanged();
    queryChanged();
}

void MemberListModel::setMembership(const QString &membership)
{
    if (m_membership == membership)
        return;
    m_membership = membership;
    Q_EMIT membershipChanged();
    queryChanged();
}

void MemberListModel::setOrder(const QString &order)
{
    if (m_order == order)
        return;
    m_order = order;
    Q_EMIT orderChanged();
    queryChanged();
}

void MemberListModel::queryChanged()
{
    ++m_ticket;
    m_resetOwed = true;
    recompute();
}

void MemberListModel::recompute()
{
    if (!m_active || m_running) {
        m_owed = true;
        return;
    }
    m_owed = false;
    const bool reset = std::exchange(m_resetOwed, false);
    if (!m_source.roster)
        return;
    const Query query{ m_source.roster, m_personalNames, m_needle, m_membership,
                       m_order, m_source.usersDefault, m_grouped };
    if (m_source.roster->members.size() <= kInlineMembers) {
        apply(m_source, run(query), reset);
        return;
    }
    setRunning(true);
    auto *watcher = new QFutureWatcher<Lines>(this);
    connect(watcher, &QFutureWatcher<Lines>::finished, this,
            [this, watcher, source = m_source, ticket = m_ticket, reset] {
        watcher->deleteLater();
        finish(ticket, source, watcher->result(), reset);
    });
    QPromise<Lines> promise;
    watcher->setFuture(promise.future());
    QThreadPool::globalInstance()->start(
        [query, promise = std::move(promise)]() mutable {
            promise.start();
            promise.addResult(run(query));
            promise.finish();
        });
}

void MemberListModel::finish(quint64 ticket, const Source &source,
                             const Lines &lines, bool reset)
{
    m_running = false;
    if (ticket == m_ticket && m_active) {
        apply(source, lines, reset);
    } else {
        m_resetOwed = m_resetOwed || reset;
        m_owed = true;
    }
    if (m_owed)
        recompute();
    if (!m_running)
        Q_EMIT searchingChanged();
}

void MemberListModel::setRunning(bool running)
{
    if (m_running == running)
        return;
    m_running = running;
    Q_EMIT searchingChanged();
}

void MemberListModel::apply(const Source &source, const Lines &next, bool reset)
{
    const int before = count();
    const int after = int(next.lines.size());
    const auto sameRow = [&](int oldRow, int newRow) {
        const int a = m_shown.lines.at(oldRow);
        const int b = next.lines.at(newRow);
        if (a < 0 || b < 0) {
            return a < 0 && b < 0
                && m_shown.headers.at(~a).level == next.headers.at(~b).level;
        }
        return m_shownSource.roster->members.at(a).userId
            == source.roster->members.at(b).userId;
    };

    int head = 0;
    int tail = 0;
    if (!reset) {
        const int shared = qMin(before, after);
        while (head < shared && sameRow(head, head))
            ++head;
        while (tail < shared - head && sameRow(before - 1 - tail, after - 1 - tail))
            ++tail;
        reset = head + tail == 0 || before - head - tail > kMaxPatchedRows;
    }

    if (reset) {
        if (before == 0 && after == 0) {
            m_shownSource = source;
            m_shown = next;
            return;
        }
        beginResetModel();
        m_shownSource = source;
        m_shown = next;
        endResetModel();
    } else {
        // The rows both sides share keep their delegates and the scroll position.
        if (before > head + tail) {
            beginRemoveRows({}, head, before - tail - 1);
            m_shown.lines.remove(head, before - head - tail);
            endRemoveRows();
        }
        m_shownSource = source;
        m_shown.headers = next.headers;
        m_shown.lines = next.lines.mid(0, head) + next.lines.mid(after - tail);
        if (after > head + tail) {
            beginInsertRows({}, head, after - tail - 1);
            m_shown.lines = next.lines;
            endInsertRows();
        }
        Q_EMIT dataChanged(index(0), index(after - 1));
    }
    if (before != after)
        Q_EMIT countChanged();
}

int MemberListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariantMap MemberListModel::entry(int row) const
{
    const auto label = [this](qlonglong level) {
        return m_roleLabels ? m_roleLabels(level) : QString::number(level);
    };
    const int line = m_shown.lines.at(row);
    if (line < 0) {
        const Header &header = m_shown.headers.at(~line);
        return {
            { QStringLiteral("kind"), QStringLiteral("header") },
            { QStringLiteral("label"), label(header.level) },
            { QStringLiteral("level"), header.level },
            { QStringLiteral("count"), header.count },
        };
    }
    const RosterMember &member = m_shownSource.roster->members.at(line);
    const qlonglong level = levelOf(member, m_shownSource.usersDefault);
    QVariantMap out = matrix::rosterRow(member);
    out.insert(QStringLiteral("kind"), QStringLiteral("member"));
    out.insert(QStringLiteral("powerLevel"), level);
    out.insert(QStringLiteral("roleLabel"), label(level));
    return out;
}

QVariant MemberListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= count())
        return {};
    if (role == KindRole)
        return m_shown.lines.at(index.row()) < 0 ? QStringLiteral("header")
                                                 : QStringLiteral("member");
    if (role == EntryRole)
        return entry(index.row());
    return {};
}

QHash<int, QByteArray> MemberListModel::roleNames() const
{
    return { { KindRole, "kind" }, { EntryRole, "entry" } };
}
