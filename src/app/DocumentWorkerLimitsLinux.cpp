#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "app/DocumentWorkerLimitsLinux.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcessEnvironment>

#include <sys/resource.h>
#include <sys/types.h>

#include <utility>

namespace lightning::documentworker {

namespace {

quint32 readU32(const QByteArray &bytes, int offset)
{
    return (quint32(quint8(bytes.at(offset))) << 24)
        | (quint32(quint8(bytes.at(offset + 1))) << 16)
        | (quint32(quint8(bytes.at(offset + 2))) << 8)
        | quint32(quint8(bytes.at(offset + 3)));
}

bool processExited(QProcess &process)
{
    return process.state() == QProcess::NotRunning;
}

} // namespace

LinuxWorkerGuard::LinuxWorkerGuard(QString helperPath, LinuxWorkerBudget budget,
                                   QStringList helperArguments)
    : m_helperPath(std::move(helperPath))
    , m_budget(budget)
    , m_helperArguments(std::move(helperArguments))
{
}

LinuxWorkerGuard::~LinuxWorkerGuard()
{
    if (m_processId > 0 && m_process.state() != QProcess::NotRunning)
        terminateAndReap(1000);
}

GuardResult LinuxWorkerGuard::fail(UnavailableReason reason)
{
    m_failure = reason;
    m_ready = false;
    return GuardResult::failed(reason);
}

GuardResult LinuxWorkerGuard::prepare()
{
    if (m_prepared)
        return m_ready ? GuardResult::ready() : GuardResult::failed(m_failure);
    m_prepared = true;

    if (m_budget.addressSpaceBytes == 0 || m_budget.cpuSeconds == 0)
        return fail(UnavailableReason::PlatformGuardFailed);

    const QFileInfo info(m_helperPath);
    if (m_helperPath.isEmpty() || !info.isFile())
        return fail(UnavailableReason::HelperMissing);
    if (!info.isExecutable())
        return fail(UnavailableReason::HelperNotExecutable);

    m_process.setProcessEnvironment(QProcessEnvironment());
    m_process.setProcessChannelMode(QProcess::SeparateChannels);
    m_process.setStandardErrorFile(QProcess::nullDevice());
    m_process.setProgram(m_helperPath);
    m_process.setArguments(m_helperArguments);
    m_process.start();
    if (!m_process.waitForStarted(m_budget.startDeadlineMs)) {
        terminateAndReap();
        return fail(UnavailableReason::PlatformGuardFailed);
    }
    m_processId = m_process.processId();
    if (m_processId <= 0 || !applyLimits()) {
        terminateAndReap();
        return fail(UnavailableReason::PlatformGuardFailed);
    }
    m_ready = true;
    return GuardResult::ready();
}

bool LinuxWorkerGuard::applyLimits()
{
    if (m_budget.addressSpaceBytes == 0 || m_budget.cpuSeconds == 0)
        return false;

    const auto pid = static_cast<pid_t>(m_processId);
    rlimit address {};
    address.rlim_cur = static_cast<rlim_t>(m_budget.addressSpaceBytes);
    address.rlim_max = address.rlim_cur;
    if (::prlimit(pid, RLIMIT_AS, &address, nullptr) != 0)
        return false;

    rlimit cpu {};
    cpu.rlim_cur = static_cast<rlim_t>(m_budget.cpuSeconds);
    cpu.rlim_max = cpu.rlim_cur;
    if (::prlimit(pid, RLIMIT_CPU, &cpu, nullptr) != 0)
        return false;

    rlimit current {};
    if (::prlimit(pid, RLIMIT_AS, nullptr, &current) != 0
        || current.rlim_cur != address.rlim_cur
        || current.rlim_max != address.rlim_max)
        return false;
    m_appliedAddressSpaceBytes = static_cast<quint64>(current.rlim_cur);

    if (::prlimit(pid, RLIMIT_CPU, nullptr, &current) != 0
        || current.rlim_cur != cpu.rlim_cur)
        return false;
    m_appliedCpuSeconds = static_cast<quint32>(current.rlim_cur);
    return true;
}

StartReply LinuxWorkerGuard::exchangeStart()
{
    StartReply reply;
    if (!m_ready || m_started) {
        reply.status = StartReply::Status::Failed;
        return reply;
    }

    if (!writeAll(encodeStartRequest(kProtocolVersion, 0))) {
        reply.status = StartReply::Status::Failed;
        m_failure = UnavailableReason::HelperHandshakeFailed;
        terminateAndReap();
        return reply;
    }

    QByteArray header;
    QByteArray payload;
    if (!readFrame(m_budget.exchangeDeadlineMs, &header, &payload)) {
        reply.status = processExited(m_process) ? StartReply::Status::Failed
                                                : StartReply::Status::TimedOut;
        m_failure = reply.status == StartReply::Status::TimedOut
            ? UnavailableReason::HelperHandshakeTimeout
            : UnavailableReason::HelperHandshakeFailed;
        terminateAndReap();
        return reply;
    }

    reply.status = StartReply::Status::Received;
    reply.generation = 0;
    reply.header = header;
    reply.payload = payload;

    // An invalid start reply is terminal for this process, even though the
    // common admission layer maps the exact reason from the returned frame.
    const HandshakeResult validated =
        validateStartReply(header, payload, kProtocolVersion, 0);
    if (validated.state != GuardState::Ready) {
        m_failure = validated.reason;
        terminateAndReap();
    } else {
        m_started = true;
    }
    return reply;
}

WorkerReply LinuxWorkerGuard::exchange(const QByteArray &header,
                                      const QByteArray &payload)
{
    WorkerReply reply;
    if (!m_ready || !m_started) {
        reply.reason = m_failure == UnavailableReason::None
            ? UnavailableReason::PlatformGuardFailed
            : m_failure;
        return reply;
    }
    if (header.size() > qsizetype(kMaxHeaderBytes)
        || payload.size() > qsizetype(kMaxPayloadBytes)) {
        reply.reason = UnavailableReason::PlatformGuardFailed;
        return reply;
    }

    QByteArray frame;
    appendBigEndian(frame, quint32(header.size()));
    frame.append(header);
    appendBigEndian(frame, quint32(payload.size()));
    frame.append(payload);

    if (!writeAll(frame)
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

bool LinuxWorkerGuard::writeAll(const QByteArray &bytes)
{
    qsizetype written = 0;
    while (written < bytes.size()) {
        const qint64 count =
            m_process.write(bytes.constData() + written, bytes.size() - written);
        if (count <= 0)
            return false;
        written += count;
        if (!m_process.waitForBytesWritten(m_budget.exchangeDeadlineMs))
            return false;
    }
    return true;
}

bool LinuxWorkerGuard::readFrame(int timeoutMs, QByteArray *header,
                                 QByteArray *payload)
{
    QElapsedTimer timer;
    timer.start();
    const auto fill = [&](qsizetype needed) {
        while (m_incoming.size() < needed) {
            const int left = timeoutMs - int(timer.elapsed());
            if (left <= 0)
                return false;
            if (!m_process.waitForReadyRead(left) && processExited(m_process))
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

bool LinuxWorkerGuard::waitForFinished(int timeoutMs)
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

bool LinuxWorkerGuard::terminateAndReap(int timeoutMs)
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

std::unique_ptr<PlatformGuard> createLinuxPlatformGuard(
    QString helperPath, LinuxWorkerBudget budget, QStringList helperArguments)
{
    return std::make_unique<LinuxWorkerGuard>(std::move(helperPath), budget,
                                              std::move(helperArguments));
}

} // namespace lightning::documentworker
