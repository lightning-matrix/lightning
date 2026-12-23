#pragma once

#include <QByteArray>
#include <QList>
#include <QSet>
#include <QSize>
#include <QString>

#include <optional>
#include <utility>

// Clipboard images being encoded on a worker. They are handed on in paste
// order whatever order the workers finish in; a Send pressed meanwhile marks
// them with the target and the turn it took for them.
class PendingPastes
{
public:
    struct Paste {
        quint64 id = 0;
        QString roomId;
        // The tray it was pasted into.
        QString trayKey;
        QString userId;
        QSize size;
        QByteArray bytes;
        bool encoded = false;
        bool sendRequested = false;
        QString threadRootId;
        QString replyToEventId;
        quint64 sendTurn = 0;
        quint64 sendPlace = 0;
    };

    bool isEmpty() const { return m_pastes.isEmpty(); }
    QList<Paste> &all() { return m_pastes; }
    bool awaitsSend(const QString &trayKey) const
    {
        for (const Paste &paste : m_pastes) {
            if (!paste.sendRequested && paste.trayKey == trayKey)
                return true;
        }
        return false;
    }

    bool anySent() const
    {
        for (const Paste &paste : m_pastes) {
            if (paste.sendRequested)
                return true;
        }
        return false;
    }

    void addUnstored(QSet<quint64> &serials) const
    {
        for (const Paste &paste : m_pastes) {
            if (paste.sendRequested)
                serials.insert(paste.sendTurn);
        }
    }

    quint64 add(Paste paste)
    {
        paste.id = ++m_lastId;
        m_pastes.append(std::move(paste));
        return m_lastId;
    }

    // An id that was discarded meanwhile is ignored.
    void encoded(quint64 id, const QByteArray &bytes)
    {
        for (Paste &paste : m_pastes) {
            if (paste.id != id)
                continue;
            paste.encoded = true;
            paste.bytes = bytes;
        }
    }

    std::optional<Paste> takeReady()
    {
        if (m_pastes.isEmpty() || !m_pastes.constFirst().encoded)
            return std::nullopt;
        return m_pastes.takeFirst();
    }

    QList<Paste> takeAll() { return std::exchange(m_pastes, {}); }

private:
    QList<Paste> m_pastes;
    quint64 m_lastId = 0;
};
