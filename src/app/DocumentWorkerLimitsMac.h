#pragma once

#include "app/DocumentWorkerLimits.h"

#include <QByteArray>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

namespace lightning::documentworker {

// Selected engineering limits from the document contract (§3.3), not measured
// hardware budgets.
inline constexpr quint64 kMacWorkerMemoryCeilingBytes = 256ull * 1024 * 1024;
inline constexpr quint32 kMacWorkerCpuSeconds = 30;

struct MacWorkerMeasurement {
    qint64 footprintBytes = -1;
    qint64 cpuNanoseconds = -1;
};

// Darwin accepts RLIMIT_AS/RLIMIT_DATA and then does not apply them, and has no
// public per-task memory limiter on desktop; the parent measures the helper and
// kills it at the ceiling instead.
using MacWorkerMeter = std::function<MacWorkerMeasurement(qint64 pid)>;

// Native means the platform has no proven hard ceiling (Darwin: setrlimit
// memory limits are not enforced, and jetsam limits are iOS-only). Proven is
// set only after a native artifact measurement established the controls.
enum class MacWorkerEnforcement {
    Native,
    Proven,
};

struct MacWorkerBudget {
    quint64 memoryCeilingBytes = kMacWorkerMemoryCeilingBytes;
    quint32 cpuSeconds = kMacWorkerCpuSeconds;
    int pollIntervalMs = 25;
    int startDeadlineMs = 2000;
    int exchangeDeadlineMs = 2000;
};

struct MacWorkerReply {
    bool ok = false;
    QByteArray header;
    QByteArray payload;
    UnavailableReason reason = UnavailableReason::None;
};

// Owns one helper process. prepare() spawns it, reads its measured footprint
// and arms the parent-side ceiling before any frame is written; the coordinator
// must not send the start frame or document bytes unless the result is Ready.
class MacWorkerGuard final : public PlatformGuard
{
public:
    explicit MacWorkerGuard(QString helperPath, MacWorkerBudget budget = {},
                            QStringList helperArguments = {},
                            MacWorkerMeter meter = {},
                            MacWorkerEnforcement enforcement =
                                MacWorkerEnforcement::Native);
    ~MacWorkerGuard() override;

    MacWorkerGuard(const MacWorkerGuard &) = delete;
    MacWorkerGuard &operator=(const MacWorkerGuard &) = delete;

    GuardResult prepare() override;

    bool ready() const { return m_ready; }
    qint64 processId() const { return m_processId; }
    bool reaped() const { return m_reaped; }
    QString helperPath() const { return m_helperPath; }

    MacWorkerReply start(quint64 generation = 0);
    MacWorkerReply exchange(const QByteArray &header, const QByteArray &payload);
    bool waitForFinished(int timeoutMs);
    bool terminateAndReap(int timeoutMs = 2000);

private:
    GuardResult fail(UnavailableReason reason);
    MacWorkerReply transact(const QByteArray &header, const QByteArray &payload);
    bool acceptsStart(const MacWorkerReply &reply, quint64 generation) const;
    enum class Watch { Ok, Exceeded, Unknown };
    Watch checkCeiling();
    bool writeAll(const QByteArray &bytes, int timeoutMs);
    bool readFrame(int timeoutMs, QByteArray *header, QByteArray *payload);

    QString m_helperPath;
    MacWorkerBudget m_budget;
    QStringList m_helperArguments;
    MacWorkerMeter m_meter;
    MacWorkerEnforcement m_enforcement = MacWorkerEnforcement::Native;
    QProcess m_process;
    QByteArray m_incoming;
    qint64 m_processId = 0;
    bool m_prepared = false;
    bool m_ready = false;
    bool m_started = false;
    bool m_reaped = false;
    UnavailableReason m_failure = UnavailableReason::None;
};

std::unique_ptr<PlatformGuard> createMacPlatformGuard(
    QString helperPath, MacWorkerBudget budget = {}, QStringList helperArguments = {},
    MacWorkerMeter meter = {},
    MacWorkerEnforcement enforcement = MacWorkerEnforcement::Native);

} // namespace lightning::documentworker
