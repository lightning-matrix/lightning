#pragma once

#include <QObject>
#include <QString>
#include <QUrl>
#include <QVariantList>
#include <QVector>

#include <functional>

// Local-first meeting notes for a room: the agenda and follow-up actions for
// the call happening in it. The file under the account's recorded root holds
// the text, its author and a time. Nothing here holds a client or any send
// path: nothing is recorded, published, or distributed unless the user
// exports the plain text themselves.
class MeetingNotesController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    Q_PROPERTY(QString currentRoomId READ currentRoomId WRITE setCurrentRoomId
                   NOTIFY currentRoomIdChanged)
    Q_PROPERTY(QVariantList items READ items NOTIFY changed)
public:
    static constexpr int kMaxEntries = 500;
    static constexpr int kMaxTextLength = 2000;
    static constexpr int kMaxAuthorLength = 256;

    struct Item {
        QString roomId;
        QString id;
        QString kind;
        QString text;
        QString author;
        bool done = false;
        qint64 atMs = 0;
    };

    explicit MeetingNotesController(QObject *parent = nullptr);
    void setAuthorSource(std::function<QString()> author)
    { m_author = std::move(author); }
    void setRoomNameSource(std::function<QString(const QString &)> nameOf)
    { m_nameOf = std::move(nameOf); }
    void setClock(std::function<qint64()> now) { m_now = std::move(now); }

    void openFor(const QString &filePath);
    void close();
    QString filePath() const { return m_path; }

    int revision() const { return m_revision; }
    QString currentRoomId() const { return m_currentRoomId; }
    void setCurrentRoomId(const QString &roomId);
    // The current room's items, agenda and follow-ups in insertion order.
    QVariantList items() const;
    QVector<Item> entries() const { return m_items; }

    // Returns the new item's id, or "" when refused.
    Q_INVOKABLE QString add(const QString &roomId, const QString &kind,
                            const QString &text);
    Q_INVOKABLE void setText(const QString &roomId, const QString &id,
                             const QString &text);
    Q_INVOKABLE void setDone(const QString &roomId, const QString &id,
                             bool done);
    Q_INVOKABLE void remove(const QString &roomId, const QString &id);
    Q_INVOKABLE void clearDone(const QString &roomId);
    Q_INVOKABLE QString exportText(const QString &roomId) const;
    Q_INVOKABLE void exportTo(const QUrl &file, const QString &roomId);
    Q_INVOKABLE QString exportFileName(const QString &roomId) const;

Q_SIGNALS:
    void changed();
    void currentRoomIdChanged();
    void exportFinished(bool ok, const QString &message);

private:
    static bool validRoomId(const QString &roomId);
    qint64 nowMs() const;
    void load();
    void write();
    void bump();

    std::function<QString()> m_author;
    std::function<QString(const QString &)> m_nameOf;
    std::function<qint64()> m_now;
    QString m_path;
    QString m_currentRoomId;
    QVector<Item> m_items;
    int m_nextId = 1;
    int m_revision = 0;
};
