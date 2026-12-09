#pragma once

#include <QString>
#include <QtGlobal>

namespace lightning::calls {

/// Generation-scoped state of a live camera replacement. One request may
/// complete or fail, and only if it still belongs to the current call.
class CameraSwitchState
{
public:
    enum class Phase { Idle, Switching, Active, Failed };

    quint64 begin(quint64 callGeneration, const QString &requestedId)
    {
        m_generation = callGeneration;
        m_requestedId = requestedId;
        m_appliedId.clear();
        m_failure.clear();
        m_phase = Phase::Switching;
        m_serial = ++m_nextSerial;
        return m_serial;
    }

    bool complete(quint64 serial, quint64 callGeneration,
                  const QString &appliedId)
    {
        if (!current(serial, callGeneration))
            return false;
        m_appliedId = appliedId;
        m_failure.clear();
        m_phase = Phase::Active;
        return true;
    }

    bool fail(quint64 serial, quint64 callGeneration,
              const QString &category)
    {
        // An applied camera may still fail later; only its own serial and
        // generation can clear it.
        if (serial == 0 || serial != m_serial
            || callGeneration != m_generation)
            return false;
        if (m_phase != Phase::Switching && m_phase != Phase::Active)
            return false;
        m_appliedId.clear();
        m_failure = normalisedFailure(category);
        m_phase = Phase::Failed;
        return true;
    }

    void reset(quint64 newGeneration)
    {
        m_generation = newGeneration;
        m_requestedId.clear();
        m_appliedId.clear();
        m_failure.clear();
        m_serial = 0;
        m_phase = Phase::Idle;
    }

    Phase phase() const { return m_phase; }
    QString requestedId() const { return m_requestedId; }
    QString appliedId() const { return m_appliedId; }
    QString failure() const { return m_failure; }
    quint64 callGeneration() const { return m_generation; }
    quint64 serial() const { return m_serial; }
    bool requestedSystemDefault() const
    {
        return m_phase != Phase::Idle && m_requestedId.isEmpty();
    }

private:
    bool current(quint64 serial, quint64 callGeneration) const
    {
        return m_phase == Phase::Switching && serial != 0
            && serial == m_serial && callGeneration == m_generation;
    }

    QString normalisedFailure(const QString &category) const
    {
        if (category == QLatin1String("denied")
            || category == QLatin1String("busy")
            || category == QLatin1String("timeout")
            || category == QLatin1String("start_failed"))
            return category;
        if (category == QLatin1String("unplugged")
            && !m_requestedId.isEmpty())
            return category;
        return QStringLiteral("start_failed");
    }

    quint64 m_nextSerial = 0;
    quint64 m_serial = 0;
    quint64 m_generation = 0;
    QString m_requestedId;
    QString m_appliedId;
    QString m_failure;
    Phase m_phase = Phase::Idle;
};

}
