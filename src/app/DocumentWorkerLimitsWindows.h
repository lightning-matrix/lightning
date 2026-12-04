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
inline constexpr quint64 kWindowsWorkerProcessMemoryBytes = 256ull * 1024 * 1024;
inline constexpr quint32 kWindowsWorkerCpuSeconds = 30;

struct WindowsWorkerBudget {
    quint64 processMemoryBytes = kWindowsWorkerProcessMemoryBytes;
    quint32 cpuSeconds = kWindowsWorkerCpuSeconds;
    int startDeadlineMs = 2000;
    int exchangeDeadlineMs = 2000;
};

struct WindowsWorkerReply {
    bool ok = false;
    QByteArray header;
    QByteArray payload;
    UnavailableReason reason = UnavailableReason::None;
};

// A start reply may unlock document bytes only when it is the payload-free
// answer to this start frame: the configured protocol, id and generation, and
// the helper-reported started state.
bool admitsStartReply(const QByteArray &header, const QByteArray &payload,
                      quint64 expectedId, quint64 expectedGeneration);

// Owns one helper process. prepare() spawns it, assigns it to a job object
// carrying the memory/CPU ceilings and checks the kernel reported them; only a
// Ready result may be followed by the start frame or document bytes. The helper
// waits for the start frame, so no input is parsed before the assignment.
class WindowsWorkerGuard final : public PlatformGuard, public HelperHandshake
{
public:
    explicit WindowsWorkerGuard(QString helperPath,
                                WindowsWorkerBudget budget = {},
                                QStringList helperArguments = {});
    ~WindowsWorkerGuard() override;

    WindowsWorkerGuard(const WindowsWorkerGuard &) = delete;
    WindowsWorkerGuard &operator=(const WindowsWorkerGuard &) = delete;

    GuardResult prepare() override;
    // Sends the payload-free start frame; m_started is set only on an acknowledged reply.
    StartReply exchangeStart() override;

    bool ready() const { return m_ready; }
    bool started() const { return m_started; }
    qint64 processId() const { return m_processId; }
    quint64 appliedProcessMemoryBytes() const { return m_appliedProcessMemoryBytes; }
    quint32 appliedCpuSeconds() const { return m_appliedCpuSeconds; }
    bool reaped() const { return m_reaped; }
    QString helperPath() const { return m_helperPath; }

    WindowsWorkerReply start(quint64 generation = 0);
    WindowsWorkerReply exchange(const QByteArray &header, const QByteArray &payload);
    bool waitForFinished(int timeoutMs);
    bool terminateAndReap(int timeoutMs = 2000);

private:
    GuardResult fail(UnavailableReason reason);
    bool applyLimits();
    WindowsWorkerReply transact(const QByteArray &header, const QByteArray &payload);
    bool writeAll(const QByteArray &bytes);
    bool readFrame(int timeoutMs, QByteArray *header, QByteArray *payload);
    void closeKernelHandles();

    QString m_helperPath;
    WindowsWorkerBudget m_budget;
    QStringList m_helperArguments;
    QProcess m_process;
    QByteArray m_incoming;
    qint64 m_processId = 0;
    quint64 m_appliedProcessMemoryBytes = 0;
    quint32 m_appliedCpuSeconds = 0;
    quint64 m_startGeneration = 0;
    // Job and process handles, kept as integers so this header stays
    // platform-neutral; the Windows translation unit casts them to HANDLE.
    quintptr m_job = 0;
    quintptr m_processHandle = 0;
    bool m_prepared = false;
    bool m_ready = false;
    bool m_started = false;
    bool m_reaped = false;
    UnavailableReason m_failure = UnavailableReason::None;
};

std::unique_ptr<PlatformGuard> createWindowsPlatformGuard(
    QString helperPath, WindowsWorkerBudget budget = {},
    QStringList helperArguments = {});

} // namespace lightning::documentworker
