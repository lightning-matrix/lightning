#if !defined(LIGHTNING_LIVE_SCENARIO_MAIN) && !defined(LIGHTNING_LIVE_HARNESS_TEST)

#include "app/SettingsManager.h"
#include "calls/CallController.h"
#include "calls/GstCallMediaBackend.h"
#include "matrix/RustSdkMatrixClient.h"

#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QTimer>

#include <cstdio>
#include <unistd.h>

#endif

#include <QString>

namespace live_peer {
// An outbound session has no invite sender: CallController accepts an answer
// only from the invitee it was given, so that invitee is the verified remote
// participant. An inbound session has the real invite sender.
inline QString remoteParticipant(bool outbound, const QString &inviteSender,
                                 const QString &invitee)
{
    return outbound ? invitee : inviteSender;
}
} // namespace live_peer

#if defined(LIGHTNING_LIVE_SCENARIO_MAIN) || defined(LIGHTNING_LIVE_HARNESS_TEST)

#include <QByteArray>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>

#if defined(Q_OS_UNIX)
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace {

// Exit code for a run whose live prerequisites are not present.
constexpr int kHarnessSkip = 77;

// CallController::EndReason::RemoteHangup, as the peer reports it in JSON.
constexpr int kRemoteHangup = 2;

constexpr qint64 kMaxEnvFileBytes = 64 * 1024;

// Values may be credentials: nothing here is ever printed.
struct ScenarioConfig {
    QString programA;
    QString programB;
    QStringList argsA;
    QStringList argsB;
    QProcessEnvironment baseEnv;

    QString room;
    QString homeserver;
    QString userA;
    QString passwordA;
    QString storeA;
    QString userB;
    QString passwordB;
    QString storeB;
    bool video = false;
    int holdMs = 5000;
    int totalMs = 120000;
};

struct ScenarioOutcome {
    int code = 1;
    QString error;
    QJsonObject summary;
    qint64 elapsedMs = 0;
    int exitA = -1;
    int exitB = -1;
};

class Child
{
public:
    explicit Child(QString label) : m_label(std::move(label)) {}

    ~Child() { stop(); }

    bool start(const QString &program, const QStringList &args,
               const QProcessEnvironment &env, int timeoutMs, QString *error)
    {
        m_proc.setProcessEnvironment(env);
        m_proc.setProcessChannelMode(QProcess::SeparateChannels);
        m_proc.start(program, args);
        if (!m_proc.waitForStarted(timeoutMs)) {
            *error = m_label + QStringLiteral(": helper did not start");
            return false;
        }
        return true;
    }

    bool send(const QString &command)
    {
        if (m_proc.state() == QProcess::NotRunning)
            return false;
        m_proc.write(command.toUtf8() + '\n');
        m_proc.waitForBytesWritten(500);
        return m_proc.state() != QProcess::NotRunning;
    }

    // 1 = lines consumed, 0 = nothing yet, -1 = exited, -2 = malformed line.
    int pump(int waitMs, QString *error)
    {
        if (m_proc.state() != QProcess::NotRunning)
            m_proc.waitForReadyRead(waitMs);
        m_buffer.append(m_proc.readAllStandardOutput());
        // The helper logs to stderr; drain it so a full pipe cannot block it.
        m_proc.readAllStandardError();

        int lines = 0;
        for (;;) {
            const int nl = m_buffer.indexOf('\n');
            if (nl < 0)
                break;
            const QByteArray raw = m_buffer.left(nl);
            m_buffer.remove(0, nl + 1);
            const QByteArray line = raw.trimmed();
            if (line.isEmpty())
                continue;
            QJsonParseError parse{};
            const QJsonDocument doc = QJsonDocument::fromJson(line, &parse);
            if (parse.error != QJsonParseError::NoError || !doc.isObject()) {
                *error = m_label + QStringLiteral(": malformed output");
                return -2;
            }
            apply(doc.object());
            ++lines;
        }
        if (lines == 0 && m_proc.state() == QProcess::NotRunning)
            return -1;
        return lines;
    }

    bool waitFor(const std::function<bool()> &done, QDeadlineTimer *deadline,
                 QString *error)
    {
        while (!done()) {
            if (deadline->hasExpired()) {
                *error = m_label + QStringLiteral(": timeout");
                return false;
            }
            const int got =
                pump(int(std::clamp<qint64>(deadline->remainingTime(), 0, 200)),
                     error);
            if (got == -2)
                return false;
            if (got == -1) {
                *error = m_label + QStringLiteral(": helper exited");
                return false;
            }
        }
        return true;
    }

    bool waitExited(int timeoutMs)
    {
        return m_proc.state() == QProcess::NotRunning
            || m_proc.waitForFinished(timeoutMs);
    }

    bool cleanExit() const
    {
        return m_proc.state() == QProcess::NotRunning
            && m_proc.exitStatus() == QProcess::NormalExit
            && m_proc.exitCode() == 0;
    }

    bool exited() const { return m_proc.state() == QProcess::NotRunning; }
    bool exitedWith(int code) const
    {
        return exited() && m_proc.exitStatus() == QProcess::NormalExit
            && m_proc.exitCode() == code;
    }
    int exitCode() const { return m_proc.exitCode(); }
    int state() const { return m_state; }
    bool saw(const QString &event) const { return m_events.contains(event); }
    int number(const QString &key) const
    {
        return int(m_numbers.value(key, 0.0));
    }
    QString text(const QString &key) const { return m_strings.value(key); }
    double peak() const { return m_numbers.value(QStringLiteral("peak"), 0.0); }
    QString label() const { return m_label; }

    QJsonObject summary() const
    {
        QJsonObject out;
        out.insert(QStringLiteral("state"), m_state);
        out.insert(QStringLiteral("audioPackets"),
                   number(QStringLiteral("audioPackets")));
        out.insert(QStringLiteral("peak"), peak());
        out.insert(QStringLiteral("videoFrames"),
                   number(QStringLiteral("videoFrames")));
        out.insert(QStringLiteral("sentFrames"),
                   number(QStringLiteral("sentFrames")));
        return out;
    }

    void stop()
    {
        if (m_proc.state() == QProcess::NotRunning)
            return;
        m_proc.write("quit\n");
        m_proc.waitForBytesWritten(300);
        if (!m_proc.waitForFinished(800)) {
            m_proc.terminate();
            if (!m_proc.waitForFinished(800)) {
                m_proc.kill();
                m_proc.waitForFinished(800);
            }
        }
    }

private:
    void apply(const QJsonObject &object)
    {
        const QString event = object.value(QStringLiteral("event")).toString();
        if (!event.isEmpty())
            m_events.insert(event);
        if (object.contains(QStringLiteral("state")))
            m_state = object.value(QStringLiteral("state")).toInt(m_state);
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (it.value().isDouble())
                m_numbers.insert(it.key(), it.value().toDouble());
            else if (it.value().isString())
                m_strings.insert(it.key(), it.value().toString());
        }
    }

    QString m_label;
    QProcess m_proc;
    QByteArray m_buffer;
    QSet<QString> m_events;
    QHash<QString, double> m_numbers;
    QHash<QString, QString> m_strings;
    int m_state = -1;
};

QProcessEnvironment childEnvironment(const ScenarioConfig &config, bool second)
{
    QProcessEnvironment env = config.baseEnv;
    const QStringList keys = env.keys();
    for (const QString &key : keys) {
        if (key.startsWith(QLatin1String("LIGHTNING_LIVE_")))
            env.remove(key);
    }
    env.insert(QStringLiteral("LIGHTNING_LIVE_STORE"),
               second ? config.storeB : config.storeA);
    env.insert(QStringLiteral("XDG_CACHE_HOME"),
               second ? config.storeB : config.storeA);
    env.insert(QStringLiteral("LIGHTNING_LIVE_ROOM"), config.room);
    env.insert(QStringLiteral("LIGHTNING_LIVE_HOMESERVER"), config.homeserver);
    env.insert(QStringLiteral("LIGHTNING_LIVE_USER"),
               second ? config.userB : config.userA);
    env.insert(QStringLiteral("LIGHTNING_LIVE_PASSWORD"),
               second ? config.passwordB : config.passwordA);
    // The caller invites the other account; the callee only answers.
    env.insert(QStringLiteral("LIGHTNING_LIVE_PEER"),
               second ? config.userA : config.userB);
    return env;
}

void parseEnvBytes(const QByteArray &data, QHash<QString, QString> *values)
{
    for (const QByteArray &raw : data.split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        if (key.startsWith(QLatin1String("LIGHTNING_LIVE_")))
            values->insert(key, line.mid(eq + 1).trimmed());
    }
}

#if defined(Q_OS_UNIX)
// Checks the descriptor, not the pathname: a replacement between open and
// validation must not redirect what is read. At most the limit plus one byte.
bool readEnvDescriptor(int fd, QByteArray *data, QString *error)
{
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        *error = QStringLiteral("env file is not readable");
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        *error = QStringLiteral("env file is not a regular file");
        return false;
    }
    const mode_t risky = S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
    if ((st.st_mode & risky) != 0) {
        *error = QStringLiteral("env file is group/world accessible");
        return false;
    }
    if (st.st_size < 0 || st.st_size > kMaxEnvFileBytes) {
        *error = QStringLiteral("env file is too large");
        return false;
    }
    data->clear();
    while (data->size() <= kMaxEnvFileBytes) {
        char buffer[4096];
        const qint64 room = kMaxEnvFileBytes + 1 - data->size();
        const ssize_t got = ::read(
            fd, buffer,
            std::size_t(std::min<qint64>(room, qint64(sizeof buffer))));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            *error = QStringLiteral("env file is not readable");
            return false;
        }
        if (got == 0)
            return true;
        data->append(buffer, int(got));
    }
    *error = QStringLiteral("env file is too large");
    return false;
}
#endif

bool readEnvFile(const QString &path, QHash<QString, QString> *values,
                 QString *error)
{
    QByteArray data;
#if defined(Q_OS_UNIX)
    const QByteArray encoded = QFile::encodeName(path);
    // O_NONBLOCK keeps a FIFO from blocking before the descriptor is checked;
    // O_CLOEXEC keeps the credentials out of the helper processes.
    const int fd =
        ::open(encoded.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *error = QStringLiteral("env file is not readable");
        return false;
    }
    const bool ok = readEnvDescriptor(fd, &data, error);
    ::close(fd);
    if (!ok)
        return false;
#else
    const QFileInfo info(path);
    if (!info.exists() || !info.isReadable()) {
        *error = QStringLiteral("env file is not readable");
        return false;
    }
    if (!info.isFile()) {
        *error = QStringLiteral("env file is not a regular file");
        return false;
    }
    if (info.size() < 0 || info.size() > kMaxEnvFileBytes) {
        *error = QStringLiteral("env file is too large");
        return false;
    }
    const auto risky = QFileDevice::ReadGroup | QFileDevice::WriteGroup
        | QFileDevice::ReadOther | QFileDevice::WriteOther;
    if ((info.permissions() & risky) != QFileDevice::Permissions()) {
        *error = QStringLiteral("env file is group/world accessible");
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QStringLiteral("env file is not readable");
        return false;
    }
    data = file.read(kMaxEnvFileBytes + 1);
    if (data.size() > kMaxEnvFileBytes) {
        *error = QStringLiteral("env file is too large");
        return false;
    }
#endif
    parseEnvBytes(data, values);
    return true;
}

int envInt(const QHash<QString, QString> &values, const char *key,
           int fallback, int low, int high)
{
    bool ok = false;
    const int parsed = values.value(QString::fromLatin1(key)).toInt(&ok);
    return ok ? std::clamp(parsed, low, high) : fallback;
}

QString resolvedStorePath(const QString &path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    if (!canonical.isEmpty())
        return canonical;
    // An absent leaf still aliases another one when its existing ancestors do.
    QDir directory(QDir::cleanPath(info.absoluteFilePath()));
    QStringList missing;
    while (!directory.exists()) {
        missing.prepend(directory.dirName());
        if (!directory.cdUp())
            break;
    }
    QString base = QFileInfo(directory.absolutePath()).canonicalFilePath();
    if (base.isEmpty())
        base = directory.absolutePath();
    for (const QString &part : missing)
        base = QDir(base).filePath(part);
    return QDir::cleanPath(base);
}

#if defined(Q_OS_UNIX)
// Advisory lock held for the whole run; the descriptor is close-on-exec so a
// peer cannot keep the store locked after the driver exits.
class StoreLock
{
public:
    StoreLock() = default;
    ~StoreLock() { release(); }
    StoreLock(const StoreLock &) = delete;
    StoreLock &operator=(const StoreLock &) = delete;

    bool acquire(const QString &resolved, QString *error)
    {
        const QString path = resolved + QStringLiteral(".lightning-live.lock");
        const int fd = ::open(QFile::encodeName(path).constData(),
                              O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            *error = QStringLiteral("cannot lock a configured store");
            return false;
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            *error = QStringLiteral(
                "a configured store is in use by another live run");
            return false;
        }
        m_fd = fd;
        return true;
    }

private:
    void release()
    {
        if (m_fd < 0)
            return;
        ::flock(m_fd, LOCK_UN);
        ::close(m_fd);
        m_fd = -1;
    }

    int m_fd = -1;
};
#else
// The finite live harness only supports Unix; other builds keep compiling.
class StoreLock
{
public:
    bool acquire(const QString &, QString *) { return true; }
};
#endif

// A peer must not see another account's state or share a store with its peer.
bool validateStoreLayout(const ScenarioConfig &config, QString *error)
{
    if (config.storeA.isEmpty() || config.storeB.isEmpty()) {
        *error = QStringLiteral("missing LIGHTNING_LIVE_STORE");
        return false;
    }
    const QString a = resolvedStorePath(config.storeA);
    const QString b = resolvedStorePath(config.storeB);
    const QString separator = QStringLiteral("/");
    if (a == b) {
        *error = QStringLiteral("LIGHTNING_LIVE_STORE and "
                                "LIGHTNING_LIVE_STORE_B resolve to the same "
                                "path");
        return false;
    }
    if (a.startsWith(b + separator) || b.startsWith(a + separator)) {
        *error = QStringLiteral("the two stores must not be nested");
        return false;
    }
    return true;
}

bool validateStoresFresh(const ScenarioConfig &config, QString *error)
{
    const QString stores[] = {config.storeA, config.storeB};
    for (const QString &path : stores) {
        const QFileInfo info(path);
        if (!info.exists())
            continue;
        if (!info.isDir()) {
            *error = QStringLiteral("a configured store is not a directory");
            return false;
        }
        const QDir directory(path);
        if (!directory
                 .entryList(QDir::AllEntries | QDir::NoDotAndDotDot
                            | QDir::Hidden | QDir::System)
                 .isEmpty()) {
            *error = QStringLiteral("a configured store is not empty; use a "
                                    "fresh disposable store");
            return false;
        }
    }
    return true;
}

bool validateStores(const ScenarioConfig &config, QString *error)
{
    return validateStoreLayout(config, error)
        && validateStoresFresh(config, error);
}

// A value of 0 means the config was loaded; kHarnessSkip means a prerequisite
// is absent. Values are never copied into the reason text.
int loadScenarioConfig(const QStringList &arguments,
                       const QProcessEnvironment &processEnv,
                       ScenarioConfig *config, QString *error)
{
    QHash<QString, QString> values;
    const QStringList keys = processEnv.keys();
    for (const QString &key : keys) {
        if (key.startsWith(QLatin1String("LIGHTNING_LIVE_")))
            values.insert(key, processEnv.value(key));
    }
    const QString envFile = values.value(QStringLiteral("LIGHTNING_LIVE_ENV_FILE"));
    if (!envFile.isEmpty() && !readEnvFile(envFile, &values, error))
        return kHarnessSkip;

    const struct {
        const char *key;
        const char *name;
    } required[] = {
        {"LIGHTNING_LIVE_HOMESERVER", "LIGHTNING_LIVE_HOMESERVER"},
        {"LIGHTNING_LIVE_ROOM", "LIGHTNING_LIVE_ROOM"},
        {"LIGHTNING_LIVE_USER", "LIGHTNING_LIVE_USER"},
        {"LIGHTNING_LIVE_PASSWORD", "LIGHTNING_LIVE_PASSWORD"},
        {"LIGHTNING_LIVE_STORE", "LIGHTNING_LIVE_STORE"},
        {"LIGHTNING_LIVE_USER_B", "LIGHTNING_LIVE_USER_B"},
        {"LIGHTNING_LIVE_PASSWORD_B", "LIGHTNING_LIVE_PASSWORD_B"},
        {"LIGHTNING_LIVE_STORE_B", "LIGHTNING_LIVE_STORE_B"},
    };
    QStringList missing;
    for (const auto &entry : required) {
        if (values.value(QString::fromLatin1(entry.key)).isEmpty())
            missing.append(QString::fromLatin1(entry.name));
    }
    if (!missing.isEmpty()) {
        *error = QStringLiteral("missing environment: ") + missing.join(
            QStringLiteral(", "));
        return kHarnessSkip;
    }

    config->programA = arguments.value(1);
    if (config->programA.isEmpty())
        config->programA = values.value(QStringLiteral("LIGHTNING_LIVE_PEER_BIN"));
    if (config->programA.isEmpty()) {
        *error = QStringLiteral("missing LIGHTNING_LIVE_PEER_BIN");
        return kHarnessSkip;
    }
    if (!QFileInfo(config->programA).isExecutable()) {
        *error = QStringLiteral("peer helper is not executable");
        return kHarnessSkip;
    }
    config->programB = config->programA;

    config->baseEnv = processEnv;
    config->room = values.value(QStringLiteral("LIGHTNING_LIVE_ROOM"));
    config->homeserver = values.value(QStringLiteral("LIGHTNING_LIVE_HOMESERVER"));
    config->userA = values.value(QStringLiteral("LIGHTNING_LIVE_USER"));
    config->passwordA = values.value(QStringLiteral("LIGHTNING_LIVE_PASSWORD"));
    config->storeA = values.value(QStringLiteral("LIGHTNING_LIVE_STORE"));
    config->userB = values.value(QStringLiteral("LIGHTNING_LIVE_USER_B"));
    config->passwordB = values.value(QStringLiteral("LIGHTNING_LIVE_PASSWORD_B"));
    config->storeB = values.value(QStringLiteral("LIGHTNING_LIVE_STORE_B"));
    if (!validateStores(*config, error))
        return kHarnessSkip;
    config->video =
        values.value(QStringLiteral("LIGHTNING_LIVE_VIDEO")) == QLatin1String("1");
    config->holdMs = envInt(values, "LIGHTNING_LIVE_HOLD_MS", 5000, 0, 120000);
    // The CTest timeout is 240 s; the cap leaves room for bounded cleanup.
    config->totalMs =
        envInt(values, "LIGHTNING_LIVE_TIMEOUT_MS", 120000, 1000, 230000);
    return 0;
}

ScenarioOutcome runScenario(const ScenarioConfig &config)
{
    ScenarioOutcome result;
    QElapsedTimer elapsed;
    elapsed.start();
    QDeadlineTimer deadline(config.totalMs);
    // Locks outlive the peers: destroy the children before releasing them.
    StoreLock lockA;
    StoreLock lockB;
    Child a(QStringLiteral("A"));
    Child b(QStringLiteral("B"));

    const auto finish = [&](int code, const QString &error) {
        result.code = code;
        result.error = error;
        a.stop();
        b.stop();
        result.elapsedMs = elapsed.elapsed();
        result.exitA = a.exitCode();
        result.exitB = b.exitCode();
        result.summary = QJsonObject{
            {QStringLiteral("result"),
             code == 0 ? QStringLiteral("pass")
                       : code == kHarnessSkip ? QStringLiteral("skip")
                                              : QStringLiteral("fail")},
            {QStringLiteral("video"), config.video},
            {QStringLiteral("elapsedMs"), double(result.elapsedMs)},
            {QStringLiteral("A"), a.summary()},
            {QStringLiteral("B"), b.summary()},
        };
        if (!error.isEmpty())
            result.summary.insert(QStringLiteral("reason"), error);
        return result;
    };
    const auto fail = [&](const QString &error) { return finish(1, error); };
    const auto skip = [&](const QString &error) {
        return finish(kHarnessSkip, error);
    };

    QString error;
    const auto remainingMs = [&] {
        return int(std::clamp<qint64>(deadline.remainingTime(), 0,
                                      config.totalMs));
    };
    if (!validateStoreLayout(config, &error))
        return skip(error);
    ScenarioConfig run = config;
    run.storeA = resolvedStorePath(config.storeA);
    run.storeB = resolvedStorePath(config.storeB);
    if (!lockA.acquire(run.storeA, &error))
        return fail(error);
    if (!lockB.acquire(run.storeB, &error))
        return fail(error);
    // Re-check freshness under the locks so a peer never restores from a
    // store another invocation validated in the same window.
    if (!validateStoresFresh(run, &error))
        return skip(error);
    if (!a.start(run.programA, run.argsA, childEnvironment(run, false),
                 remainingMs(), &error))
        return fail(error);
    if (!b.start(run.programB, run.argsB, childEnvironment(run, true),
                 remainingMs(), &error))
        return fail(error);

    const auto readiness = [&](Child &child) {
        if (child.waitFor([&] { return child.saw(QStringLiteral("ready")); },
                          &deadline, &error))
            return true;
        if (child.exitedWith(2) || child.exitedWith(3))
            skip(child.label() + QStringLiteral(": prerequisite missing"));
        else
            fail(error);
        return false;
    };
    if (!readiness(a))
        return result;
    if (!readiness(b))
        return result;

    if (!a.send(QStringLiteral("call ")
                + (config.video ? QStringLiteral("video")
                                : QStringLiteral("audio"))))
        return fail(QStringLiteral("A: cannot send call"));
    if (!a.waitFor(
            [&] {
                return a.saw(QStringLiteral("call:ok"))
                    || a.saw(QStringLiteral("call:refused"))
                    || a.state() == 5;
            },
            &deadline, &error))
        return fail(error);
    if (a.saw(QStringLiteral("call:refused"))
        || !a.saw(QStringLiteral("call:ok")))
        return fail(QStringLiteral("call refused"));
    const QString room = a.text(QStringLiteral("room"));
    const QString callId = a.text(QStringLiteral("call"));
    if (room != config.room || callId.isEmpty())
        return fail(QStringLiteral("A did not report its call in the configured "
                                   "room"));
    if (!b.waitFor([&] { return b.state() == 2; }, &deadline, &error))
        return fail(error);
    if (b.text(QStringLiteral("room")) != room
        || b.text(QStringLiteral("call")) != callId
        || b.text(QStringLiteral("remote")) != config.userA)
        return fail(QStringLiteral("B did not ring for A's call in the "
                                   "configured room"));

    if (!b.send(QStringLiteral("answer")))
        return fail(QStringLiteral("B: cannot send answer"));
    if (!b.waitFor(
            [&] {
                return b.saw(QStringLiteral("answer:ok"))
                    || b.saw(QStringLiteral("answer:refused"));
            },
            &deadline, &error))
        return fail(error);
    if (b.saw(QStringLiteral("answer:refused"))
        || !b.saw(QStringLiteral("answer:ok")))
        return fail(QStringLiteral("answer refused"));
    if (!a.waitFor([&] { return a.state() == 4; }, &deadline, &error))
        return fail(QStringLiteral("A: call did not become active"));
    if (!b.waitFor([&] { return b.state() == 4; }, &deadline, &error))
        return fail(QStringLiteral("B: call did not become active"));
    if (a.text(QStringLiteral("room")) != room
        || a.text(QStringLiteral("call")) != callId)
        return fail(QStringLiteral("A's active call did not match its call"));
    if (a.text(QStringLiteral("remote")) != config.userB)
        return fail(QStringLiteral("A's active call did not name the verified "
                                   "remote participant"));
    if (b.text(QStringLiteral("room")) != room
        || b.text(QStringLiteral("call")) != callId)
        return fail(QStringLiteral("B's active call did not match A's call"));
    if (b.text(QStringLiteral("remote")) != config.userA)
        return fail(QStringLiteral("B's active call did not name the invite "
                                   "sender"));

    QElapsedTimer hold;
    hold.start();
    while (hold.elapsed() < config.holdMs && !deadline.hasExpired()) {
        for (Child *child : {&a, &b}) {
            const int got = child->pump(
                int(std::clamp<qint64>(deadline.remainingTime(), 0, 50)), &error);
            if (got == -2)
                return fail(error);
            if (got == -1) {
                if (child->exitedWith(2) || child->exitedWith(3))
                    return skip(child->label()
                                + QStringLiteral(": prerequisite missing"));
                return fail(child->label()
                            + QStringLiteral(": helper exited during the call"));
            }
            if (child->state() != 4)
                return fail(child->label()
                            + QStringLiteral(": left the call during the media "
                                             "sample"));
            if (child->text(QStringLiteral("room")) != room
                || child->text(QStringLiteral("call")) != callId)
                return fail(child->label()
                            + QStringLiteral(": reported a different call "
                                             "during the media sample"));
            if (child->text(QStringLiteral("remote"))
                != (child == &a ? config.userB : config.userA))
                return fail(child->label()
                            + QStringLiteral(": reported a different remote "
                                             "participant during the media "
                                             "sample"));
        }
    }
    if (deadline.hasExpired())
        return fail(QStringLiteral("media sample did not complete within the "
                                   "scenario deadline"));
    if (a.state() != 4 || b.state() != 4)
        return fail(QStringLiteral("the call ended during the media sample"));

    if (a.number(QStringLiteral("audioPackets")) <= 0
        || b.number(QStringLiteral("audioPackets")) <= 0)
        return fail(QStringLiteral("no received audio packets"));
    if (a.peak() <= 0 || b.peak() <= 0)
        return fail(QStringLiteral("no received synthetic tone"));
    if (config.video
        && (a.number(QStringLiteral("videoFrames")) <= 0
            || b.number(QStringLiteral("videoFrames")) <= 0))
        return fail(QStringLiteral("no decoded video frames"));

    const auto ended = [](const Child &child) {
        return child.state() == 5 || child.state() == 0;
    };

    if (!a.send(QStringLiteral("hangup")))
        return fail(QStringLiteral("A: cannot send hangup"));
    if (!a.waitFor(
            [&] {
                return a.saw(QStringLiteral("hangup:refused")) || ended(a);
            },
            &deadline, &error))
        return fail(error);
    if (a.saw(QStringLiteral("hangup:refused")))
        return fail(QStringLiteral("hangup refused"));
    if (!b.waitFor([&] { return ended(b); }, &deadline, &error))
        return fail(QStringLiteral("B did not observe the hangup: ") + error);
    if (b.text(QStringLiteral("room")) != room
        || b.text(QStringLiteral("call")) != callId)
        return fail(QStringLiteral("B's teardown did not match A's call"));
    if (b.text(QStringLiteral("remote")) != config.userA)
        return fail(QStringLiteral("B's teardown did not name the invite "
                                   "sender"));
    if (!a.waitFor([&] { return ended(a); }, &deadline, &error))
        return fail(QStringLiteral("A did not reach a terminated state: ")
                    + error);
    if (a.text(QStringLiteral("room")) != room
        || a.text(QStringLiteral("call")) != callId)
        return fail(QStringLiteral("A's teardown did not match its call"));
    if (b.number(QStringLiteral("end")) != kRemoteHangup)
        return fail(QStringLiteral("B did not observe a remote hangup"));

    if (!a.send(QStringLiteral("quit")))
        return fail(QStringLiteral("A: cannot send quit"));
    if (!b.send(QStringLiteral("quit")))
        return fail(QStringLiteral("B: cannot send quit"));
    if (!a.waitExited(remainingMs()))
        return fail(QStringLiteral("A did not exit within the scenario deadline"));
    if (!a.cleanExit())
        return fail(QStringLiteral("A did not exit cleanly"));
    if (!b.waitExited(remainingMs()))
        return fail(QStringLiteral("B did not exit within the scenario deadline"));
    if (!b.cleanExit())
        return fail(QStringLiteral("B did not exit cleanly"));
    return finish(0, QString());
}

} // namespace

#endif

#if defined(LIGHTNING_LIVE_HARNESS_TEST)

namespace {

std::mutex g_outputMutex;

void emitLine(const QJsonObject &object)
{
    const QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact);
    const std::lock_guard<std::mutex> lock(g_outputMutex);
    std::fwrite(line.constData(), 1, std::size_t(line.size()), stdout);
    std::fwrite("\n", 1, 1, stdout);
    std::fflush(stdout);
}

QString remoteEndedMarker(const QString &directory)
{
    return directory + QStringLiteral("/remote-ended");
}

QString callIdMarker(const QString &directory)
{
    return directory + QStringLiteral("/call-id");
}

int runFakeChild(const QString &mode, const QString &directory,
                 const QString &role)
{
    const QString store =
        QString::fromLocal8Bit(qgetenv("LIGHTNING_LIVE_STORE"));
    if (!store.isEmpty())
        QDir().mkpath(store);
    if (!directory.isEmpty()) {
        QFile marker(directory + QStringLiteral("/launched"));
        if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate))
            marker.close();
    }
    const bool silent = mode == QLatin1String("silent");
    const bool malformed = mode == QLatin1String("malformed");
    const bool refused = mode == QLatin1String("refused");
    const bool stuck = mode == QLatin1String("stuck");
    const bool unrelated = mode == QLatin1String("unrelated-call");
    const bool wrongParticipant = mode == QLatin1String("wrong-participant");
    const bool ignoreQuit = stuck || mode == QLatin1String("ignore-quit");
    const QString room =
        QString::fromLocal8Bit(qgetenv("LIGHTNING_LIVE_ROOM"));
    const QString peer =
        QString::fromLocal8Bit(qgetenv("LIGHTNING_LIVE_PEER"));
    const bool outbound = role == QLatin1String("A");
    // A real outbound reporter has no invite sender; its remote is the
    // invitee. An inbound reporter has the invite sender.
    const QString sender = outbound ? QString() : peer;

    const auto readCallId = [&]() -> QString {
        QFile file(callIdMarker(directory));
        if (!file.open(QIODevice::ReadOnly))
            return QString();
        return QString::fromUtf8(file.readAll()).trimmed();
    };
    const auto currentCall = [&]() -> QString {
        if (unrelated && role == QLatin1String("B"))
            return QStringLiteral("call-b");
        return readCallId();
    };
    const auto emitReport = [&](const QString &event, int state,
                                bool counters, int end = 0,
                                const QString &call = QString()) {
        QJsonObject object;
        object.insert(QStringLiteral("event"), event);
        object.insert(QStringLiteral("room"), room);
        object.insert(QStringLiteral("call"),
                      call.isEmpty() ? currentCall() : call);
        object.insert(QStringLiteral("sender"), sender);
        object.insert(QStringLiteral("remote"),
                      wrongParticipant && outbound
                          ? QStringLiteral("@mallory:test")
                          : live_peer::remoteParticipant(outbound, sender,
                                                         peer));
        object.insert(QStringLiteral("state"), state);
        object.insert(QStringLiteral("end"), end);
        if (counters) {
            object.insert(QStringLiteral("audioPackets"), 12);
            object.insert(QStringLiteral("peak"), 0.25);
            object.insert(QStringLiteral("videoFrames"), 3);
            object.insert(QStringLiteral("sentFrames"), 3);
        }
        emitLine(object);
    };

    if (malformed) {
        std::fwrite("not-json\n", 1, 9, stdout);
        std::fflush(stdout);
    } else if (!silent) {
        emitReport(QStringLiteral("ready"), 0, false);
    }

    std::atomic<bool> stopWatcher{false};
    std::thread watcher;
    if (!silent && !malformed && role == QLatin1String("B")) {
        watcher = std::thread([&] {
            QString call;
            if (unrelated) {
                call = QStringLiteral("call-b");
            } else {
                while (!stopWatcher.load() && call.isEmpty()) {
                    call = readCallId();
                    if (call.isEmpty())
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(20));
                }
            }
            if (stopWatcher.load())
                return;
            emitReport(QStringLiteral("state"), 2, false, 0, call);
            if (stuck)
                return;
            if (unrelated) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                emitReport(QStringLiteral("state"), 4, true, 0, call);
            }
            while (!stopWatcher.load()) {
                if (QFile::exists(remoteEndedMarker(directory))) {
                    emitReport(QStringLiteral("state"), 5, true,
                               mode == QLatin1String("local-end")
                                   ? 1
                                   : kRemoteHangup,
                               call);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
    }
    const auto stopWatching = [&] {
        stopWatcher.store(true);
        if (watcher.joinable())
            watcher.join();
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        const QString command = QString::fromStdString(line).section(
            QLatin1Char(' '), 0, 0);
        if (silent || malformed) {
            if (command == QLatin1String("quit")) {
                stopWatching();
                return 0;
            }
            continue;
        }
        if (command == QLatin1String("call")) {
            if (refused) {
                emitReport(QStringLiteral("call:refused"), 1, false);
                continue;
            }
            if (!directory.isEmpty()) {
                QFile idFile(callIdMarker(directory));
                if (idFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    idFile.write("call-a");
                    idFile.close();
                }
            }
            emitReport(QStringLiteral("call:ok"), 4, true);
        } else if (command == QLatin1String("answer")) {
            emitReport(QStringLiteral("answer:ok"), 4, true);
        } else if (command == QLatin1String("hangup")) {
            emitReport(QStringLiteral("hangup:ok"), 5, true, 1);
            if (!directory.isEmpty()) {
                QFile marker(remoteEndedMarker(directory));
                if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    marker.close();
            }
        } else if (command == QLatin1String("quit")) {
            if (mode == QLatin1String("slow-exit")) {
                const int delay = role == QLatin1String("B") ? 1400 : 400;
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                stopWatching();
                return 0;
            }
            if (ignoreQuit)
                continue;
            stopWatching();
            return 0;
        }
    }
    stopWatching();
    return 0;
}

ScenarioConfig fakeConfig(const QString &directory, const QString &mode)
{
    ScenarioConfig config;
    const QString executable = QCoreApplication::applicationFilePath();
    config.programA = executable;
    config.programB = executable;
    config.argsA = {QStringLiteral("--fake-child"), mode,
                    QStringLiteral("--fake-dir"), directory,
                    QStringLiteral("--fake-role"), QStringLiteral("A")};
    config.argsB = {QStringLiteral("--fake-child"), mode,
                    QStringLiteral("--fake-dir"), directory,
                    QStringLiteral("--fake-role"), QStringLiteral("B")};
    config.baseEnv = QProcessEnvironment::systemEnvironment();
    config.room = QStringLiteral("!room:test");
    config.homeserver = QStringLiteral("https://homeserver.invalid");
    config.userA = QStringLiteral("@alice:test");
    config.passwordA = QStringLiteral("unused");
    config.storeA = directory + QStringLiteral("/a");
    config.userB = QStringLiteral("@bob:test");
    config.passwordB = QStringLiteral("unused");
    config.storeB = directory + QStringLiteral("/b");
    config.holdMs = 100;
    config.totalMs = 4000;
    return config;
}

QString modeFor(const QString &name)
{
    if (name == QLatin1String("readiness-timeout"))
        return QStringLiteral("silent");
    if (name == QLatin1String("malformed-output"))
        return QStringLiteral("malformed");
    if (name == QLatin1String("failed-call"))
        return QStringLiteral("refused");
    if (name == QLatin1String("stuck-peer"))
        return QStringLiteral("stuck");
    if (name == QLatin1String("unclean-exit"))
        return QStringLiteral("ignore-quit");
    if (name == QLatin1String("local-end"))
        return QStringLiteral("local-end");
    if (name == QLatin1String("exit-budget"))
        return QStringLiteral("slow-exit");
    if (name == QLatin1String("unrelated-call"))
        return QStringLiteral("unrelated-call");
    if (name == QLatin1String("wrong-participant"))
        return QStringLiteral("wrong-participant");
    return QStringLiteral("ready");
}

bool expect(const QString &name, const ScenarioOutcome &outcome,
            QString *why)
{
    const bool bounded = outcome.elapsedMs < 8000;
    if (name == QLatin1String("missing-env")) {
        if (outcome.code != kHarnessSkip) {
            *why = QStringLiteral("expected skip");
            return false;
        }
        if (!outcome.error.contains(QStringLiteral("missing environment"))) {
            *why = QStringLiteral("expected the missing variable names");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("env-nonregular")) {
        if (outcome.code != kHarnessSkip) {
            *why = QStringLiteral("expected skip");
            return false;
        }
        if (!outcome.error.contains(QStringLiteral("not a regular file"))) {
            *why = QStringLiteral("expected the non-regular-file refusal");
            return false;
        }
        if (outcome.elapsedMs >= 2000) {
            *why = QStringLiteral("non-regular env file did not fail bounded");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("env-oversize")) {
        if (outcome.code != kHarnessSkip) {
            *why = QStringLiteral("expected skip");
            return false;
        }
        if (!outcome.error.contains(QStringLiteral("too large"))) {
            *why = QStringLiteral("expected the oversized-file refusal");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("env-replaced")) {
        if (outcome.code != 0) {
            *why = QStringLiteral("expected the opened object to be used: ")
                + outcome.error;
            return false;
        }
        return true;
    }
    if (name == QLatin1String("store-overlap")) {
        if (outcome.code != 1) {
            *why = QStringLiteral("the overlapping invocation was not "
                                  "refused");
            return false;
        }
        if (!outcome.error.contains(QStringLiteral("in use"))) {
            *why = QStringLiteral("expected the store lock refusal");
            return false;
        }
        if (!bounded) {
            *why = QStringLiteral("run was not bounded");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("success")) {
        if (outcome.code != 0) {
            *why = QStringLiteral("expected a completed call: ") + outcome.error;
            return false;
        }
        if (outcome.summary.value(QStringLiteral("A"))
                    .toObject()
                    .value(QStringLiteral("audioPackets"))
                    .toInt()
                <= 0
            || outcome.summary.value(QStringLiteral("B"))
                       .toObject()
                       .value(QStringLiteral("audioPackets"))
                       .toInt()
                   <= 0) {
            *why = QStringLiteral("media counters were not observed");
            return false;
        }
        if (!bounded) {
            *why = QStringLiteral("run was not bounded");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("store-alias")
        || name == QLatin1String("store-parent-alias")
        || name == QLatin1String("store-nonempty")) {
        if (outcome.code != kHarnessSkip) {
            *why = QStringLiteral("expected skip");
            return false;
        }
        const QString expected = name == QLatin1String("store-nonempty")
            ? QStringLiteral("not empty")
            : QStringLiteral("same path");
        if (!outcome.error.contains(expected)) {
            *why = QStringLiteral("expected the store contract to be named");
            return false;
        }
        return true;
    }
    if (name == QLatin1String("outbound-identity")) {
        if (outcome.code != 0) {
            *why = QStringLiteral("expected the verified remote mapping");
            return false;
        }
        return true;
    }
    if (outcome.code != 1) {
        *why = QStringLiteral("expected failure");
        return false;
    }
    if (name == QLatin1String("stuck-peer")
        && !outcome.error.contains(QStringLiteral("did not observe the hangup"))) {
        *why = QStringLiteral("expected the missing remote teardown");
        return false;
    }
    if (name == QLatin1String("unclean-exit")
        && !outcome.error.contains(
            QStringLiteral("did not exit within the scenario deadline"))) {
        *why = QStringLiteral("expected the missing clean exit");
        return false;
    }
    if (name == QLatin1String("local-end")
        && !outcome.error.contains(QStringLiteral("remote hangup"))) {
        *why = QStringLiteral("expected the missing remote-hangup reason");
        return false;
    }
    if (name == QLatin1String("exit-budget")
        && !outcome.error.contains(
            QStringLiteral("B did not exit within the scenario deadline"))) {
        *why = QStringLiteral("expected the second exit wait to be bounded");
        return false;
    }
    if (name == QLatin1String("unrelated-call")
        && !outcome.error.contains(QStringLiteral("ring for A's call"))) {
        *why = QStringLiteral("expected the unrelated call to be refused");
        return false;
    }
    if (name == QLatin1String("wrong-participant")
        && !outcome.error.contains(
            QStringLiteral("verified remote participant"))) {
        *why = QStringLiteral("expected the mismatched outbound participant");
        return false;
    }
    if (name == QLatin1String("readiness-timeout")
        && !outcome.error.contains(QStringLiteral("timeout"))) {
        *why = QStringLiteral("expected a readiness timeout");
        return false;
    }
    if (name == QLatin1String("malformed-output")
        && !outcome.error.contains(QStringLiteral("malformed output"))) {
        *why = QStringLiteral("expected malformed output to be refused");
        return false;
    }
    if (name == QLatin1String("failed-call")
        && !outcome.error.contains(QStringLiteral("refused"))) {
        *why = QStringLiteral("expected the refused call");
        return false;
    }
    if (!bounded) {
        *why = QStringLiteral("run was not bounded");
        return false;
    }
    return true;
}

// Holds the stores in a separate invocation, then requires a second one to be
// refused before it starts a helper.
ScenarioOutcome runOverlapScenario(const QString &root, QString *preserved,
                                   QString *launchMarker)
{
    ScenarioOutcome outcome;
    const QString holderDir = root + QStringLiteral("/holder");
    const QString secondDir = root + QStringLiteral("/second");
    QDir().mkpath(holderDir);
    QDir().mkpath(secondDir);
    ScenarioConfig holderConfig = fakeConfig(holderDir, QStringLiteral("ready"));
    holderConfig.holdMs = 4000;
    holderConfig.totalMs = 15000;
    QProcess holder;
    holder.start(QCoreApplication::applicationFilePath(),
                 {QStringLiteral("--hold-stores"), holderDir});
    const QString marker = holderDir + QStringLiteral("/launched");
    QElapsedTimer wait;
    wait.start();
    while (!QFileInfo::exists(marker) && wait.elapsed() < 3000
           && holder.state() != QProcess::NotRunning) {
        QThread::msleep(20);
    }
    const bool started = QFileInfo::exists(marker);
    if (!started) {
        outcome.code = 1;
        outcome.error = QStringLiteral("the lock holder did not start");
    } else {
        ScenarioConfig second = fakeConfig(secondDir, QStringLiteral("ready"));
        second.storeA = holderConfig.storeA;
        second.storeB = holderConfig.storeB;
        second.holdMs = 100;
        second.totalMs = 3000;
        outcome = runScenario(second);
        *preserved = holderConfig.storeA;
        *launchMarker = secondDir + QStringLiteral("/launched");
    }
    if (!holder.waitForFinished(12000)) {
        holder.kill();
        holder.waitForFinished(2000);
    }
    if (started
        && (holder.exitStatus() != QProcess::NormalExit
            || holder.exitCode() != 0)) {
        outcome.code = 1;
        outcome.error = QStringLiteral("the lock holder did not finish cleanly");
    }
    return outcome;
}

int runSelfTest(const QString &requested)
{
    const QStringList names = {
        QStringLiteral("missing-env"),       QStringLiteral("store-alias"),
        QStringLiteral("store-parent-alias"), QStringLiteral("store-nonempty"),
        QStringLiteral("readiness-timeout"), QStringLiteral("malformed-output"),
        QStringLiteral("failed-call"),       QStringLiteral("stuck-peer"),
        QStringLiteral("unclean-exit"),      QStringLiteral("local-end"),
        QStringLiteral("exit-budget"),       QStringLiteral("env-nonregular"),
        QStringLiteral("env-oversize"),      QStringLiteral("env-replaced"),
        QStringLiteral("store-overlap"),     QStringLiteral("unrelated-call"),
        QStringLiteral("outbound-identity"), QStringLiteral("wrong-participant"),
        QStringLiteral("success"),
    };
    if (!requested.isEmpty() && !names.contains(requested)) {
        std::fprintf(stderr, "unknown case\n");
        return 2;
    }
    int failures = 0;
    for (const QString &name : names) {
        if (!requested.isEmpty() && name != requested)
            continue;
        QElapsedTimer timer;
        timer.start();
        ScenarioOutcome outcome;
        QString preserved;
        QString absentA;
        QString absentB;
        QString launchMarker;
        QTemporaryDir directory;
        if (name == QLatin1String("missing-env")) {
            ScenarioConfig unused;
            QString reason;
            const int rc = loadScenarioConfig(
                QStringList(), QProcessEnvironment(), &unused, &reason);
            outcome.code = rc;
            outcome.error = reason;
            outcome.elapsedMs = timer.elapsed();
        } else if (name == QLatin1String("env-nonregular")) {
            const QString path = directory.path() + QStringLiteral("/env");
#if defined(Q_OS_UNIX)
            ::mkfifo(QFile::encodeName(path).constData(), 0600);
#else
            QDir().mkpath(path);
#endif
            QProcessEnvironment env;
            env.insert(QStringLiteral("LIGHTNING_LIVE_ENV_FILE"), path);
            ScenarioConfig unused;
            QString reason;
            const int rc = loadScenarioConfig(
                QStringList(), env, &unused, &reason);
            outcome.code = rc;
            outcome.error = reason;
            outcome.elapsedMs = timer.elapsed();
        } else if (name == QLatin1String("env-oversize")) {
            const QString path = directory.path() + QStringLiteral("/env");
            QFile file(path);
            bool written = file.open(QIODevice::WriteOnly | QIODevice::Truncate);
            if (written) {
                file.setPermissions(QFileDevice::ReadOwner
                                    | QFileDevice::WriteOwner);
                written = file.write(QByteArray(int(kMaxEnvFileBytes + 1), 'x'))
                    > 0;
                file.close();
            }
            QProcessEnvironment env;
            env.insert(QStringLiteral("LIGHTNING_LIVE_ENV_FILE"), path);
            ScenarioConfig unused;
            QString reason;
            const int rc = written
                ? loadScenarioConfig(QStringList(), env, &unused, &reason)
                : 1;
            outcome.code = rc;
            outcome.error = written ? reason
                                    : QStringLiteral("cannot write env file");
            outcome.elapsedMs = timer.elapsed();
        } else if (name == QLatin1String("env-replaced")) {
#if defined(Q_OS_UNIX)
            const QString path = directory.path() + QStringLiteral("/env");
            QFile file(path);
            bool written = file.open(QIODevice::WriteOnly | QIODevice::Truncate);
            if (written) {
                file.setPermissions(QFileDevice::ReadOwner
                                    | QFileDevice::WriteOwner);
                file.write("LIGHTNING_LIVE_ROOM=!room:test\n");
                file.close();
            }
            const int fd =
                written ? ::open(QFile::encodeName(path).constData(), O_RDONLY)
                        : -1;
            // The replacement would be refused if the pathname were reopened.
            const QString replacement =
                directory.path() + QStringLiteral("/other");
            QFile other(replacement);
            if (other.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                other.setPermissions(QFileDevice::ReadOwner
                                     | QFileDevice::WriteOwner
                                     | QFileDevice::ReadGroup);
                other.write("LIGHTNING_LIVE_ROOM=!mallory:test\n");
                other.close();
            }
            QFile::remove(path);
            QFile::rename(replacement, path);
            QByteArray data;
            QString reason;
            const bool valid = fd >= 0 && readEnvDescriptor(fd, &data, &reason);
            QHash<QString, QString> values;
            parseEnvBytes(data, &values);
            if (fd >= 0)
                ::close(fd);
            if (!written || fd < 0) {
                outcome.code = 1;
                outcome.error = QStringLiteral("cannot create the env file");
            } else if (!valid) {
                outcome.code = 1;
                outcome.error = QStringLiteral("the opened descriptor was "
                                               "rejected after replacement: ")
                    + reason;
            } else if (values.value(QStringLiteral("LIGHTNING_LIVE_ROOM"))
                       != QLatin1String("!room:test")) {
                outcome.code = 1;
                outcome.error = QStringLiteral("the replaced pathname was read "
                                               "instead of the opened object");
            } else {
                outcome.code = 0;
            }
#else
            outcome.code = 0;
#endif
            outcome.elapsedMs = timer.elapsed();
        } else {
            if (!directory.isValid()) {
                std::fprintf(stderr, "FAIL %s: no temporary directory\n",
                             qUtf8Printable(name));
                ++failures;
                continue;
            }
            ScenarioConfig config = fakeConfig(directory.path(), modeFor(name));
            if (name == QLatin1String("readiness-timeout"))
                config.totalMs = 300;
            if (name == QLatin1String("stuck-peer")
                || name == QLatin1String("unclean-exit"))
                config.totalMs = 1500;
            if (name == QLatin1String("exit-budget"))
                config.totalMs = 1200;
            if (name == QLatin1String("store-alias")) {
                config.storeA = directory.path() + QStringLiteral("/store");
                QDir().mkpath(config.storeA);
                config.storeB = directory.path() + QStringLiteral("/alias");
                QFile::link(config.storeA, config.storeB);
                preserved = config.storeA;
            } else if (name == QLatin1String("store-parent-alias")) {
                const QString real = directory.path() + QStringLiteral("/real");
                QDir().mkpath(real);
                const QString alias = directory.path() + QStringLiteral("/alias");
                QFile::link(real, alias);
                config.storeA = real + QStringLiteral("/store");
                config.storeB = alias + QStringLiteral("/store");
                preserved = real;
                absentA = config.storeA;
                absentB = config.storeB;
                launchMarker = directory.path() + QStringLiteral("/launched");
            } else if (name == QLatin1String("store-nonempty")) {
                config.storeA = directory.path() + QStringLiteral("/store");
                QDir().mkpath(config.storeA);
                preserved = config.storeA + QStringLiteral("/keep");
                QFile keep(preserved);
                if (keep.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    keep.write("keep");
            }
            if (name == QLatin1String("store-overlap"))
                outcome = runOverlapScenario(directory.path(), &preserved,
                                             &launchMarker);
            else
                outcome = runScenario(config);
            if (name == QLatin1String("outbound-identity")) {
                const QString outbound = live_peer::remoteParticipant(
                    true, QString(), config.userB);
                const QString inbound = live_peer::remoteParticipant(
                    false, config.userA, config.userB);
                if (outbound != config.userB || inbound != config.userA
                    || outbound == config.userA) {
                    outcome.code = 1;
                    outcome.error =
                        QStringLiteral("outbound identity mapping");
                }
            }
        }
        QString why;
        bool ok = expect(name, outcome, &why);
        if (ok && !preserved.isEmpty() && !QFileInfo::exists(preserved)) {
            ok = false;
            why = QStringLiteral("a pre-existing store path was removed");
        }
        if (ok && !absentA.isEmpty()
            && (QFileInfo::exists(absentA) || QFileInfo::exists(absentB))) {
            ok = false;
            why = QStringLiteral("a child created a store before validation");
        }
        if (ok && !launchMarker.isEmpty()
            && QFileInfo::exists(launchMarker)) {
            ok = false;
            why = QStringLiteral("a child launched before validation");
        }
        if (ok) {
            std::printf("PASS %s (%lld ms)\n", qUtf8Printable(name),
                        static_cast<long long>(outcome.elapsedMs));
        } else {
            std::printf("FAIL %s: %s\n", qUtf8Printable(name),
                        qUtf8Printable(why));
            ++failures;
        }
        std::fflush(stdout);
    }
    return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Q_UNUSED(app)
    const QStringList args = QCoreApplication::arguments();
    const int childIndex = args.indexOf(QStringLiteral("--fake-child"));
    if (childIndex > 0 && childIndex + 1 < args.size()) {
        const int dirIndex = args.indexOf(QStringLiteral("--fake-dir"));
        const QString directory =
            dirIndex > 0 && dirIndex + 1 < args.size() ? args.at(dirIndex + 1)
                                                       : QString();
        const int roleIndex = args.indexOf(QStringLiteral("--fake-role"));
        const QString role =
            roleIndex > 0 && roleIndex + 1 < args.size() ? args.at(roleIndex + 1)
                                                         : QString();
        return runFakeChild(args.at(childIndex + 1), directory, role);
    }
    const int holdIndex = args.indexOf(QStringLiteral("--hold-stores"));
    if (holdIndex > 0 && holdIndex + 1 < args.size()) {
        ScenarioConfig config =
            fakeConfig(args.at(holdIndex + 1), QStringLiteral("ready"));
        config.holdMs = 4000;
        config.totalMs = 15000;
        return runScenario(config).code;
    }
    const int caseIndex = args.indexOf(QStringLiteral("--case"));
    if (caseIndex > 0 && caseIndex + 1 < args.size())
        return runSelfTest(args.at(caseIndex + 1));
    return runSelfTest(QString());
}

#elif defined(LIGHTNING_LIVE_SCENARIO_MAIN)

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Q_UNUSED(app)
    ScenarioConfig config;
    QString error;
    if (const int rc =
            loadScenarioConfig(QCoreApplication::arguments(),
                               QProcessEnvironment::systemEnvironment(),
                               &config, &error);
        rc != 0) {
        QJsonObject summary{
            {QStringLiteral("result"), QStringLiteral("skip")},
            {QStringLiteral("reason"), error},
        };
        std::fprintf(stdout, "%s\n",
                     QJsonDocument(summary).toJson(QJsonDocument::Compact)
                         .constData());
        std::fflush(stdout);
        return rc;
    }
    const ScenarioOutcome outcome = runScenario(config);
    std::fprintf(stdout, "%s\n",
                 QJsonDocument(outcome.summary)
                     .toJson(QJsonDocument::Compact)
                     .constData());
    std::fflush(stdout);
    if (outcome.code != 0)
        std::fprintf(stderr, "legacy live scenario: %s\n",
                     qUtf8Printable(outcome.error));
    return outcome.code;
}

#else

namespace {
QString env(const char *name)
{
    return QString::fromLocal8Bit(qgetenv(name));
}
}

int main(int argc, char **argv)
{
    const QString store = env("LIGHTNING_LIVE_STORE");
    if (store.isEmpty() || env("LIGHTNING_LIVE_ROOM").isEmpty())
        return 2;
    QDir().mkpath(store);
    qputenv("XDG_DATA_HOME", store.toUtf8());
    qputenv("XDG_CONFIG_HOME", store.toUtf8());
    QGuiApplication app(argc, argv);

    SettingsManager settings;
    RustSdkMatrixClient client(&settings);
    CallController calls;
    if (!GstCallMediaBackend::runtimeAvailable())
        return 3;
    GstCallMediaBackend engine;
    engine.setTestToneMode(true);
    calls.setClient(&client);
    calls.setMediaBackend(&engine);

    QString room = env("LIGHTNING_LIVE_ROOM");
    QString peer = env("LIGHTNING_LIVE_PEER");
    bool outbound = false;

    // CallController clears the session at Ended; keep the identity it had.
    QString lastRoom;
    QString lastCall;
    QString lastSender;
    QString lastRemote;
    const auto report = [&](const QString &event) {
        if (!calls.activeRoomId().isEmpty())
            lastRoom = calls.activeRoomId();
        if (!calls.activeCallId().isEmpty())
            lastCall = calls.activeCallId();
        if (!calls.activeSenderId().isEmpty())
            lastSender = calls.activeSenderId();
        const QString remote = live_peer::remoteParticipant(
            outbound, calls.activeSenderId(), peer);
        if (!remote.isEmpty())
            lastRemote = remote;
        QJsonObject line;
        line.insert(QStringLiteral("event"), event);
        line.insert(QStringLiteral("room"), lastRoom);
        line.insert(QStringLiteral("call"), lastCall);
        line.insert(QStringLiteral("sender"), lastSender);
        line.insert(QStringLiteral("remote"), lastRemote);
        line.insert(QStringLiteral("state"), calls.stateInt());
        line.insert(QStringLiteral("end"),
                    static_cast<int>(calls.endReason()));
        line.insert(QStringLiteral("video"), calls.videoCall());
        line.insert(QStringLiteral("camera"), calls.cameraOn());
        line.insert(QStringLiteral("remoteVisible"),
                    calls.remoteVideoVisible());
        line.insert(QStringLiteral("remoteMicMuted"),
                    calls.remoteMicrophoneMuted());
        line.insert(QStringLiteral("audioPackets"),
                    engine.receivedAudioPacketsForTest());
        line.insert(QStringLiteral("peak"), engine.receivedPeakForTest());
        line.insert(QStringLiteral("videoFrames"),
                    engine.decodedVideoFramesForTest());
        line.insert(QStringLiteral("sentFrames"),
                    engine.sentVideoFramesForTest());
        line.insert(QStringLiteral("refusal"), calls.lastRefusal());
        std::fprintf(stdout, "%s\n",
                     QJsonDocument(line).toJson(QJsonDocument::Compact)
                         .constData());
        std::fflush(stdout);
    };

    QObject::connect(&calls, &CallController::stateChanged, &app,
                     [&] { report(QStringLiteral("state")); });
    QObject::connect(&calls, &CallController::videoStateChanged, &app,
                     [&] { report(QStringLiteral("video")); });
    bool readyReported = false;
    const auto markReady = [&] {
        if (readyReported || !client.initialSyncDone())
            return;
        readyReported = true;
        calls.setBacklogSuppressed(false);
        report(QStringLiteral("ready"));
    };
    QObject::connect(&client, &MatrixClient::initialSyncDoneChanged, &app,
                     markReady);
    QObject::connect(&client, &MatrixClient::loginSucceeded, &app, [&] {
        client.startSync();
        if (!readyReported && client.initialSyncDone()) {
            readyReported = true;
            calls.setBacklogSuppressed(false);
            report(QStringLiteral("ready"));
        }
    });
    if (!client.restoreSession()) {
        client.login(env("LIGHTNING_LIVE_HOMESERVER"),
                     env("LIGHTNING_LIVE_USER"),
                     env("LIGHTNING_LIVE_PASSWORD"));
    }

    QTimer ticker;
    ticker.setInterval(1000);
    QObject::connect(&ticker, &QTimer::timeout, &app,
                     [&] { report(QStringLiteral("tick")); });
    ticker.start();

    QByteArray pending;
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        char chunk[256];
        const ssize_t got = ::read(STDIN_FILENO, chunk, sizeof chunk);
        if (got <= 0) {
            QCoreApplication::quit();
            return;
        }
        pending.append(chunk, got);
        int end = 0;
        while ((end = pending.indexOf('\n')) >= 0) {
            const QStringList words = QString::fromUtf8(pending.left(end))
                                          .split(QLatin1Char(' '),
                                                 Qt::SkipEmptyParts);
            pending.remove(0, end + 1);
            if (words.isEmpty())
                continue;
            const QString command = words.first();
            const QString arg = words.value(1);
            bool ok = true;
            if (command == QLatin1String("room"))
                room = arg;
            else if (command == QLatin1String("call")) {
                outbound = calls.placeCall(room, peer,
                                           arg == QLatin1String("video"));
                ok = outbound;
            }
            else if (command == QLatin1String("answer"))
                ok = calls.answer(arg != QLatin1String("audio"));
            else if (command == QLatin1String("decline"))
                ok = calls.rejectIncoming();
            else if (command == QLatin1String("hangup"))
                ok = calls.hangup();
            else if (command == QLatin1String("mute"))
                calls.setMicrophoneMuted(arg == QLatin1String("1"));
            else if (command == QLatin1String("deafen"))
                calls.setDeafened(arg == QLatin1String("1"));
            else if (command == QLatin1String("camera"))
                ok = calls.setCameraOn(arg == QLatin1String("1"));
            else if (command == QLatin1String("quit"))
                QCoreApplication::quit();
            report(command + (ok ? QStringLiteral(":ok")
                                 : QStringLiteral(":refused")));
        }
    });
    return app.exec();
}

#endif
