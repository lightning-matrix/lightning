#pragma once

#include "app/DocumentWorkerLimits.h"

#include <QByteArray>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <memory>
#include <utility>

namespace lightning::documentworker {

// Selected engineering limits from the document contract (§3.3), not measured
// hardware budgets.
inline constexpr quint64 kLinuxWorkerAddressSpaceBytes = 256ull * 1024 * 1024;
inline constexpr quint32 kLinuxWorkerCpuSeconds = 30;

struct LinuxWorkerBudget {
    quint64 addressSpaceBytes = kLinuxWorkerAddressSpaceBytes;
    quint32 cpuSeconds = kLinuxWorkerCpuSeconds;
    int startDeadlineMs = 2000;
    int exchangeDeadlineMs = 2000;
};

struct WorkerReply {
    bool ok = false;
    QByteArray header;
    QByteArray payload;
    UnavailableReason reason = UnavailableReason::None;
};

// Owns one helper process. prepare() spawns it and puts RLIMIT_AS/RLIMIT_CPU
// in force before any frame is written; exchangeStart() runs the payload-free
// handshake on that same process, and exchange() is the document channel.
class LinuxWorkerGuard final : public PlatformGuard, public HelperHandshake
{
public:
    explicit LinuxWorkerGuard(QString helperPath, LinuxWorkerBudget budget = {},
                              QStringList helperArguments = {});
    ~LinuxWorkerGuard() override;

    LinuxWorkerGuard(const LinuxWorkerGuard &) = delete;
    LinuxWorkerGuard &operator=(const LinuxWorkerGuard &) = delete;

    GuardResult prepare() override;
    StartReply exchangeStart() override;

    bool ready() const { return m_ready; }
    qint64 processId() const { return m_processId; }
    quint64 appliedAddressSpaceBytes() const { return m_appliedAddressSpaceBytes; }
    quint32 appliedCpuSeconds() const { return m_appliedCpuSeconds; }
    bool reaped() const { return m_reaped; }
    QString helperPath() const { return m_helperPath; }

    WorkerReply exchange(const QByteArray &header, const QByteArray &payload);
    bool waitForFinished(int timeoutMs);
    bool terminateAndReap(int timeoutMs = 2000);

private:
    GuardResult fail(UnavailableReason reason);
    bool applyLimits();
    bool writeAll(const QByteArray &bytes);
    bool readFrame(int timeoutMs, QByteArray *header, QByteArray *payload);

    QString m_helperPath;
    LinuxWorkerBudget m_budget;
    QStringList m_helperArguments;
    QProcess m_process;
    QByteArray m_incoming;
    qint64 m_processId = 0;
    quint64 m_appliedAddressSpaceBytes = 0;
    quint32 m_appliedCpuSeconds = 0;
    bool m_prepared = false;
    bool m_ready = false;
    bool m_started = false;
    bool m_reaped = false;
    UnavailableReason m_failure = UnavailableReason::None;
};

std::unique_ptr<PlatformGuard> createLinuxPlatformGuard(
    QString helperPath, LinuxWorkerBudget budget = {},
    QStringList helperArguments = {});

} // namespace lightning::documentworker
