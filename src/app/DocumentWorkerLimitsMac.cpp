#include "app/DocumentWorkerLimitsMac.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QList>
#include <QProcessEnvironment>

#include <sys/resource.h>
#include <unistd.h>

#include <utility>

#if defined(Q_OS_MACOS)
#include <libproc.h>
#elif defined(Q_OS_LINUX)
#include <ctime>
#endif

namespace lightning::documentworker {

namespace {

constexpr quint32 kMaxHeaderBytes = 16 * 1024;
constexpr quint32 kMaxPayloadBytes = 64 * 1024;
constexpr quint64 kNanosecondsPerSecond = 1000000000ull;

quint32 readU32(const QByteArray &bytes, int offset)
{
    return (quint32(quint8(bytes.at(offset))) << 24)
        | (quint32(quint8(bytes.at(offset + 1))) << 16)
        | (quint32(quint8(bytes.at(offset + 2))) << 8)
        | quint32(quint8(bytes.at(offset + 3)));
}

void appendU32(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xff));
    out.append(char((value >> 16) & 0xff));
    out.append(char((value >> 8) & 0xff));
    out.append(char(value & 0xff));
}

#if defined(Q_OS_MACOS)
MacWorkerMeasurement measureMacProcess(qint64 pid)
{
    MacWorkerMeasurement measurement;
    rusage_info_current info {};
    if (::proc_pid_rusage(int(pid), RUSAGE_INFO_CURRENT,
                          reinterpret_cast<rusage_info_t *>(&info)) != 0)
        return measurement;
    measurement.footprintBytes = qint64(info.ri_phys_footprint);
    measurement.cpuNanoseconds = qint64(info.ri_user_time + info.ri_system_time);
    return measurement;
}
#elif defined(Q_OS_LINUX)
MacWorkerMeasurement measureLinuxProcess(qint64 pid)
{
    MacWorkerMeasurement measurement;
    QFile statm(QStringLiteral("/proc/%1/statm").arg(pid));
    if (statm.open(QIODevice::ReadOnly)) {
        const QList<QByteArray> fields = statm.readAll().simplified().split(' ');
        bool ok = false;
        if (fields.size() >= 2) {
            const qint64 residentPages = fields.at(1).toLongLong(&ok);
            if (ok && residentPages >= 0)
                measurement.footprintBytes =
                    residentPages * qint64(::sysconf(_SC_PAGESIZE));
        }
    }
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (stat.open(QIODevice::ReadOnly)) {
        const QByteArray data = stat.readAll();
        const int close = data.lastIndexOf(')');
        if (close > 0) {
            const QList<QByteArray> fields =
                data.mid(close + 2).simplified().split(' ');
            bool userOk = false;
            bool systemOk = false;
            if (fields.size() >= 13) {
                const qint64 user = fields.at(11).toLongLong(&userOk);
                const qint64 system = fields.at(12).toLongLong(&systemOk);
                const long clockTicks = ::sysconf(_SC_CLK_TCK);
                if (userOk && systemOk && clockTicks > 0)
                    measurement.cpuNanoseconds = (user + system)
                        * (qint64(kNanosecondsPerSecond) / clockTicks);
            }
        }
    }
    return measurement;
}
#endif

MacWorkerMeter defaultMacWorkerMeter()
{
#if defined(Q_OS_MACOS)
    return measureMacProcess;
#elif defined(Q_OS_LINUX)
    // Only the CI host uses this reader; the shipped macOS build selects the
    // proc_pid_rusage meter above.
    return measureLinuxProcess;
#else
    return {};
#endif
}

} // namespace

MacWorkerGuard::MacWorkerGuard(QString helperPath, MacWorkerBudget budget,
                               QStringList helperArguments, MacWorkerMeter meter,
                               MacWorkerEnforcement enforcement)
    : m_helperPath(std::move(helperPath))
    , m_budget(budget)
    , m_helperArguments(std::move(helperArguments))
    , m_meter(std::move(meter))
    , m_enforcement(enforcement)
{
}

MacWorkerGuard::~MacWorkerGuard()
{
    if (m_processId > 0 && m_process.state() != QProcess::NotRunning)
        terminateAndReap(1000);
}

GuardResult MacWorkerGuard::fail(UnavailableReason reason)
{
    m_failure = reason;
    m_ready = false;
    return reason == UnavailableReason::PlatformGuardUnsupported
        ? GuardResult::unsupported(reason)
        : GuardResult::failed(reason);
}

MacWorkerGuard::Watch MacWorkerGuard::checkCeiling()
{
    if (!m_meter || m_processId <= 0)
        return Watch::Unknown;
    const MacWorkerMeasurement measurement = m_meter(m_processId);
    if (measurement.footprintBytes < 0)
        return Watch::Unknown;
    if (quint64(measurement.footprintBytes) > m_budget.memoryCeilingBytes)
        return Watch::Exceeded;
    if (measurement.cpuNanoseconds >= 0
        && quint64(measurement.cpuNanoseconds)
            >= quint64(m_budget.cpuSeconds) * kNanosecondsPerSecond)
        return Watch::Exceeded;
    return Watch::Ok;
}

GuardResult MacWorkerGuard::prepare()
{
    if (m_prepared)
        return m_ready ? GuardResult::ready() : fail(m_failure);
    m_prepared = true;

    const QFileInfo info(m_helperPath);
    if (m_helperPath.isEmpty() || !info.isFile())
        return fail(UnavailableReason::HelperMissing);
    if (!info.isExecutable())
        return fail(UnavailableReason::HelperNotExecutable);
    // Darwin has no public hard ceiling; only an artifact-measured build may
    // proceed.
    if (m_enforcement != MacWorkerEnforcement::Proven)
        return fail(UnavailableReason::PlatformGuardUnsupported);
    if (m_budget.memoryCeilingBytes == 0 || m_budget.cpuSeconds == 0)
        return fail(UnavailableReason::PlatformGuardFailed);
    if (!m_meter)
        m_meter = defaultMacWorkerMeter();
    if (!m_meter)
        return fail(UnavailableReason::PlatformGuardUnsupported);

    m_process.setProcessEnvironment(QProcessEnvironment());
    m_process.setProcessChannelMode(QProcess::SeparateChannels);
    m_process.setStandardErrorFile(QProcess::nullDevice());
    m_process.setProgram(m_helperPath);
    m_process.setArguments(m_helperArguments);
#if defined(Q_OS_UNIX)
    const quint32 cpuSeconds = m_budget.cpuSeconds;
    m_process.setChildProcessModifier([cpuSeconds] {
        rlimit limit {};
        limit.rlim_cur = cpuSeconds;
        limit.rlim_max = cpuSeconds;
        ::setrlimit(RLIMIT_CPU, &limit);
    });
#endif
    m_process.start();
    if (!m_process.waitForStarted(m_budget.startDeadlineMs)) {
        terminateAndReap();
        return fail(UnavailableReason::PlatformGuardFailed);
    }
    m_processId = m_process.processId();
    if (m_processId <= 0)
        return fail(UnavailableReason::PlatformGuardFailed);

    const Watch watch = checkCeiling();
    if (watch != Watch::Ok) {
        terminateAndReap();
        return fail(watch == Watch::Unknown
                ? UnavailableReason::PlatformGuardUnsupported
                : UnavailableReason::PlatformGuardFailed);
    }
    m_ready = true;
    return GuardResult::ready();
}

MacWorkerReply MacWorkerGuard::start(quint64 generation)
{
    MacWorkerReply reply;
    if (!m_ready || m_started) {
        reply.reason = m_failure == UnavailableReason::None
            ? UnavailableReason::PlatformGuardFailed
            : m_failure;
        return reply;
    }
    const QByteArray header =
        "{\"v\":" + QByteArray::number(kProtocolVersion)
        + ",\"id\":0,\"generation\":" + QByteArray::number(generation)
        + ",\"op\":\"start\"}";
    reply = transact(header, QByteArray());
    if (!reply.ok)
        return reply;
    if (!acceptsStart(reply, generation)) {
        reply.ok = false;
        reply.reason = UnavailableReason::PlatformGuardFailed;
        m_failure = reply.reason;
        terminateAndReap();
        return reply;
    }
    m_started = true;
    return reply;
}

bool MacWorkerGuard::acceptsStart(const MacWorkerReply &reply,
                                  quint64 generation) const
{
    if (!reply.ok || !reply.payload.isEmpty())
        return false;
    QJsonParseError error {};
    const QJsonDocument document = QJsonDocument::fromJson(reply.header, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;
    const QJsonObject object = document.object();
    return object.value(QStringLiteral("v")).toInteger(-1)
            == qint64(kProtocolVersion)
        && object.value(QStringLiteral("id")).toInteger(-1) == 0
        && object.value(QStringLiteral("generation")).toInteger(-1)
            == qint64(generation)
        && object.value(QStringLiteral("kind")).toString()
            == QStringLiteral("state")
        && object.value(QStringLiteral("state")).toString()
            == QStringLiteral("started");
}

MacWorkerReply MacWorkerGuard::exchange(const QByteArray &header,
                                        const QByteArray &payload)
{
    MacWorkerReply reply;
    if (!m_ready || !m_started) {
        reply.reason = m_failure == UnavailableReason::None
            ? UnavailableReason::PlatformGuardFailed
            : m_failure;
        return reply;
    }
    return transact(header, payload);
}

MacWorkerReply MacWorkerGuard::transact(const QByteArray &header,
                                        const QByteArray &payload)
{
    MacWorkerReply reply;
    if (header.size() > qsizetype(kMaxHeaderBytes)
        || payload.size() > qsizetype(kMaxPayloadBytes)) {
        reply.reason = UnavailableReason::PlatformGuardFailed;
        return reply;
    }

    QByteArray frame;
    appendU32(frame, quint32(header.size()));
    frame.append(header);
    appendU32(frame, quint32(payload.size()));
    frame.append(payload);

    if (!writeAll(frame, m_budget.exchangeDeadlineMs)
        || !readFrame(m_budget.exchangeDeadlineMs, &reply.header, &reply.payload)) {
        reply.reason = UnavailableReason::PlatformGuardFailed;
        m_failure = reply.reason;
        terminateAndReap();
        return reply;
    }
    reply.ok = true;
    reply.reason = UnavailableReason::None;
    return reply;
}

bool MacWorkerGuard::writeAll(const QByteArray &bytes, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    qsizetype written = 0;
    while (written < bytes.size()) {
        const int left = timeoutMs - int(timer.elapsed());
        if (left <= 0)
            return false;
        if (checkCeiling() != Watch::Ok)
            return false;
        const qint64 count =
            m_process.write(bytes.constData() + written, bytes.size() - written);
        if (count <= 0)
            return false;
        written += count;
        if (!m_process.waitForBytesWritten(qMin(left, m_budget.pollIntervalMs)))
            return false;
    }
    return true;
}

bool MacWorkerGuard::readFrame(int timeoutMs, QByteArray *header,
                               QByteArray *payload)
{
    QElapsedTimer timer;
    timer.start();
    const auto fill = [&](qsizetype needed) {
        while (m_incoming.size() < needed) {
            const int left = timeoutMs - int(timer.elapsed());
            if (left <= 0)
                return false;
            if (checkCeiling() != Watch::Ok)
                return false;
            if (!m_process.waitForReadyRead(qMin(left, m_budget.pollIntervalMs))
                && m_process.state() == QProcess::NotRunning)
                return false;
            m_incoming += m_process.readAllStandardOutput();
        }
        return true;
    };

    if (!fill(4))
        return false;
    const quint32 headerLen = readU32(m_incoming, 0);
    if (headerLen > kMaxHeaderBytes)
        return false;
    const qsizetype headerEnd = 4 + qsizetype(headerLen);
    if (!fill(headerEnd + 4))
        return false;
    const quint32 payloadLen = readU32(m_incoming, int(headerEnd));
    if (payloadLen > kMaxPayloadBytes)
        return false;
    const qsizetype total = headerEnd + 4 + qsizetype(payloadLen);
    if (!fill(total))
        return false;

    *header = m_incoming.mid(4, headerLen);
    *payload = m_incoming.mid(headerEnd + 4, payloadLen);
    m_incoming.remove(0, total);
    return true;
}

bool MacWorkerGuard::waitForFinished(int timeoutMs)
{
    if (m_processId <= 0)
        return false;
    if (m_process.state() == QProcess::NotRunning) {
        m_process.waitForFinished(0);
        m_reaped = true;
        return true;
    }
    if (!m_process.waitForFinished(timeoutMs))
        return false;
    m_reaped = true;
    return true;
}

bool MacWorkerGuard::terminateAndReap(int timeoutMs)
{
    m_ready = false;
    m_started = false;
    if (m_processId <= 0)
        return false;
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        if (!m_process.waitForFinished(timeoutMs))
            return false;
    } else {
        m_process.waitForFinished(0);
    }
    m_reaped = true;
    return true;
}

std::unique_ptr<PlatformGuard> createMacPlatformGuard(
    QString helperPath, MacWorkerBudget budget, QStringList helperArguments,
    MacWorkerMeter meter, MacWorkerEnforcement enforcement)
{
    return std::make_unique<MacWorkerGuard>(std::move(helperPath), budget,
                                            std::move(helperArguments),
                                            std::move(meter), enforcement);
}

} // namespace lightning::documentworker
