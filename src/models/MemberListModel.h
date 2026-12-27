#pragma once

#include "matrix/MemberRoster.h"

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QString>

#include <functional>

// One searched and ordered view of a room's shared member roster. It keeps row
// numbers only; a large roster is searched and sorted on a worker thread.
class MemberListModel : public QAbstractListModel
{
    Q_OBJECT
    // Inactive, the rows stay as they are until the next activation.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QString needle READ needle WRITE setNeedle NOTIFY needleChanged)
    // "joined", "invited", "banned", or "" for everyone.
    Q_PROPERTY(QString membership READ membership WRITE setMembership
                   NOTIFY membershipChanged)
    // "role", "name", or "newest" and "oldest" by join date.
    Q_PROPERTY(QString order READ order WRITE setOrder NOTIFY orderChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool searching READ searching NOTIFY searchingChanged)

public:
    enum Roles {
        // "header" or "member".
        KindRole = Qt::UserRole + 1,
        EntryRole,
    };

    struct Query {
        matrix::MemberRosterPtr roster;
        QHash<QString, QString> personalNames;
        QString needle;
        QString membership;
        QString order;
        qlonglong usersDefault = 0;
        bool grouped = true;
    };
    struct Header {
        qlonglong level = 0;
        int count = 0;
    };
    // A line is a member's index in the roster, or ~i for headers[i].
    struct Lines {
        QList<int> lines;
        QList<Header> headers;
    };
    static Lines run(const Query &query);

    // `grouped` puts a header above each role in the orders that have no dates.
    explicit MemberListModel(bool grouped, QObject *parent = nullptr);

    void setRoleLabels(std::function<QString(qlonglong)> labels);
    void setRoster(const matrix::MemberRosterPtr &roster,
                   const QHash<QString, QString> &personalNames,
                   qlonglong usersDefault);

    bool active() const { return m_active; }
    void setActive(bool active);
    QString needle() const { return m_needle; }
    void setNeedle(const QString &needle);
    QString membership() const { return m_membership; }
    void setMembership(const QString &membership);
    QString order() const { return m_order; }
    void setOrder(const QString &order);
    int count() const { return int(m_shown.lines.size()); }
    bool searching() const { return m_running; }

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Larger rosters are searched off the GUI thread.
    static constexpr int kInlineMembers = 5000;

Q_SIGNALS:
    void activeChanged();
    void needleChanged();
    void membershipChanged();
    void orderChanged();
    void countChanged();
    void searchingChanged();

private:
    struct Source {
        matrix::MemberRosterPtr roster;
        qlonglong usersDefault = 0;
    };

    void queryChanged();
    void recompute();
    void finish(quint64 ticket, const Source &source, const Lines &lines, bool reset);
    void apply(const Source &source, const Lines &lines, bool reset);
    void setRunning(bool running);
    QVariantMap entry(int row) const;

    const bool m_grouped;
    std::function<QString(qlonglong)> m_roleLabels;
    bool m_active = true;
    QString m_needle;
    QString m_membership = QStringLiteral("joined");
    QString m_order = QStringLiteral("role");

    Source m_source;
    QHash<QString, QString> m_personalNames;
    // What the rows show; behind m_source while a search runs.
    Source m_shownSource;
    Lines m_shown;

    quint64 m_ticket = 0;
    bool m_running = false;
    bool m_owed = false;
    bool m_resetOwed = false;
};
