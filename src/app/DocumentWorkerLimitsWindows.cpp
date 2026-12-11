#include "app/DocumentWorkerLimitsWindows.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcessEnvironment>

#include <utility>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace lightning::documentworker {

namespace {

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

} // namespace

bool admitsStartReply(const QByteArray &header, const QByteArray &payload,
                      quint64 expectedId, quint64 expectedGeneration)
{
    // The start frame always carries id 0; the shared validator enforces that.
    if (expectedId != 0 || kProtocolVersion == 0)
        return false;
    return validateStartReply(header, payload, kProtocolVersion,
                              expectedGeneration)
        .state == GuardState::Ready;
}

WindowsWorkerGuard::WindowsWorkerGuard(QString helperPath,
                                      WindowsWorkerBudget budget,
                                      QStringList helperArguments)
    : m_helperPath(std::move(helperPath))
    , m_budget(budget)
    , m_helperArguments(std::move(helperArguments))
{
}

WindowsWorkerGuard::~WindowsWorkerGuard()
{
    if (m_job != 0 || m_process.state() != QProcess::NotRunning)
        terminateAndReap(1000);
}

GuardResult WindowsWorkerGuard::fail(UnavailableReason reason)
{
    m_failure = reason;
    m_ready = false;
    return GuardResult::failed(reason);
}

GuardResult WindowsWorkerGuard::prepare()
{
    if (m_prepared) {
#if !defined(Q_OS_WIN)
        return GuardResult::unsupported(m_failure);
#else
        return m_ready ? GuardResult::ready() : GuardResult::failed(m_failure);
#endif
    }
    m_prepared = true;

#if !defined(Q_OS_WIN)
    // Without the job object there is no ceiling to claim; refuse rather than
    // let untrusted payload reach an unconstrained helper.
    m_failure = UnavailableReason::PlatformGuardUnsupported;
    return GuardResult::unsupported(m_failure);
#else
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
#endif
}

bool WindowsWorkerGuard::applyLimits()
{
#if !defined(Q_OS_WIN)
    return false;
#else
    if (m_budget.processMemoryBytes == 0 || m_budget.cpuSeconds == 0)
        return false;

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job)
        return false;
    m_job = reinterpret_cast<quintptr>(job);

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_PROCESS_MEMORY
        | JOB_OBJECT_LIMIT_PROCESS_TIME
        | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
        | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    limits.ProcessMemoryLimit =
        static_cast<SIZE_T>(m_budget.processMemoryBytes);
    limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart =
        static_cast<LONGLONG>(m_budget.cpuSeconds) * 10'000'000LL;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE
                                     | PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, static_cast<DWORD>(m_processId));
    if (!process)
        return false;
    m_processHandle = reinterpret_cast<quintptr>(process);
    if (!AssignProcessToJobObject(job, process))
        return false;

    // A job that silently ignored the ceiling must not be reported Ready.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION applied {};
    if (!QueryInformationJobObject(job, JobObjectExtendedLimitInformation,
                                   &applied, sizeof(applied), nullptr)) {
        return false;
    }
    const DWORD flags = applied.BasicLimitInformation.LimitFlags;
    if (!(flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY)
        || applied.ProcessMemoryLimit != limits.ProcessMemoryLimit) {
        return false;
    }
    if (!(flags & JOB_OBJECT_LIMIT_PROCESS_TIME)
        || applied.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart
            != limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart) {
        return false;
    }
    if (!(flags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE))
        return false;

    m_appliedProcessMemoryBytes = applied.ProcessMemoryLimit;
    m_appliedCpuSeconds = m_budget.cpuSeconds;
    return true;
#endif
}

void WindowsWorkerGuard::closeKernelHandles()
{
#if defined(Q_OS_WIN)
    if (m_processHandle != 0) {
        CloseHandle(reinterpret_cast<HANDLE>(m_processHandle));
        m_processHandle = 0;
    }
    if (m_job != 0) {
        // KILL_ON_JOB_CLOSE: even a helper that outlived the parent handle
        // dies with the last job handle.
        CloseHandle(reinterpret_cast<HANDLE>(m_job));
        m_job = 0;
    }
#endif
}

WindowsWorkerReply WindowsWorkerGuard::start(quint64 generation)
{
    m_startGeneration = generation;
    const StartReply started = exchangeStart();
    WindowsWorkerReply reply;
    reply.ok = started.status == StartReply::Status::Received;
    reply.header = started.header;
    reply.payload = started.payload;
    reply.reason = reply.ok ? UnavailableReason::None
        : (m_failure == UnavailableReason::None
               ? UnavailableReason::PlatformGuardFailed
               : m_failure);
    return reply;
}

StartReply WindowsWorkerGuard::exchangeStart()
{
    StartReply reply;
    reply.generation = m_startGeneration;
    if (!m_ready || m_started)
        return reply;

    const QByteArray header =
        "{\"v\":" + QByteArray::number(kProtocolVersion)
        + ",\"id\":0,\"generation\":" + QByteArray::number(m_startGeneration)
        + ",\"op\":\"start\"}";
    const WindowsWorkerReply exchanged = transact(header, QByteArray());
    if (!exchanged.ok)
        return reply;

    const HandshakeResult verdict =
        validateStartReply(exchanged.header, exchanged.payload, kProtocolVersion,
                           m_startGeneration);
    if (verdict.state != GuardState::Ready) {
        m_failure = verdict.reason == UnavailableReason::None
            ? UnavailableReason::PlatformGuardFailed
            : verdict.reason;
        terminateAndReap();
        return reply;
    }
    m_started = true;
    reply.status = StartReply::Status::Received;
    reply.header = exchanged.header;
    reply.payload = exchanged.payload;
    return reply;
}

WindowsWorkerReply WindowsWorkerGuard::exchange(const QByteArray &header,
                                                const QByteArray &payload)
{
    WindowsWorkerReply reply;
    if (!m_ready || !m_started) {
        reply.reason = m_failure == UnavailableReason::None
            ? UnavailableReason::PlatformGuardFailed
            : m_failure;
        return reply;
    }
    return transact(header, payload);
}

WindowsWorkerReply WindowsWorkerGuard::transact(const QByteArray &header,
                                                const QByteArray &payload)
{
    WindowsWorkerReply reply;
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

    if (!writeAll(frame)
        || !readFrame(m_budget.exchangeDeadlineMs, &reply.header,
                      &reply.payload)) {
        reply.reason = UnavailableReason::PlatformGuardFailed;
        m_failure = reply.reason;
        terminateAndReap();
        return reply;
    }
    reply.ok = true;
    reply.reason = UnavailableReason::None;
    return reply;
}

bool WindowsWorkerGuard::writeAll(const QByteArray &bytes)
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

bool WindowsWorkerGuard::readFrame(int timeoutMs, QByteArray *header,
                                   QByteArray *payload)
{
    QElapsedTimer timer;
    timer.start();
    const auto fill = [&](qsizetype needed) {
        while (m_incoming.size() < needed) {
            const int left = timeoutMs - int(timer.elapsed());
            if (left <= 0)
                return false;
            if (!m_process.waitForReadyRead(left)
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

bool WindowsWorkerGuard::waitForFinished(int timeoutMs)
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

bool WindowsWorkerGuard::terminateAndReap(int timeoutMs)
{
    m_ready = false;
    m_started = false;
    if (m_processId <= 0) {
        closeKernelHandles();
        return false;
    }

    bool finished = m_process.state() == QProcess::NotRunning;
#if defined(Q_OS_WIN)
    if (!finished && m_job != 0)
        TerminateJobObject(reinterpret_cast<HANDLE>(m_job), 1);
#endif
    if (!finished) {
        if (m_process.waitForFinished(timeoutMs)) {
            finished = true;
        } else {
            m_process.kill();
            finished = m_process.waitForFinished(timeoutMs);
        }
    }
    closeKernelHandles();
    if (finished)
        m_reaped = true;
    return finished;
}

std::unique_ptr<PlatformGuard> createWindowsPlatformGuard(
    QString helperPath, WindowsWorkerBudget budget, QStringList helperArguments)
{
    return std::make_unique<WindowsWorkerGuard>(std::move(helperPath), budget,
                                                std::move(helperArguments));
}

} // namespace lightning::documentworker
