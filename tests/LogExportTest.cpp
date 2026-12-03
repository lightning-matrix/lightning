#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#if defined(Q_OS_UNIX)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <QElapsedTimer>
#include <QMutex>
#include <QProcess>
#include <QTimeZone>
#include <QRandomGenerator>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <atomic>
#include <array>
#include <memory>
#include <tuple>

#include "app/AsyncLogSink.h"
#include "app/LogExport.h"
#include "app/LogExportController.h"
#include "backup/BackupManifest.h"
#include "crypto/E2eeDiagnostics.h"
#include "settings/SettingsPortable.h"

namespace lx = lightning::logexport;
using lightning::logging::AsyncLogSink;

namespace {

lx::SanitizeOptions opts(const QByteArray &salt = "fixed-salt",
                         const QStringList &literals = {})
{
    lx::SanitizeOptions o;
    o.salt = salt;
    o.literals = literals;
    return o;
}

QString sanitize(const QString &line, const lx::SanitizeOptions &o = opts())
{
    return lx::sanitizeLine(line, o).value_or(QStringLiteral("<DROPPED>"));
}

class CountingDevice : public QIODevice
{
public:
    std::atomic<int> writes{0};
    QByteArray data;
    QMutex mutex;
    bool isSequential() const override { return true; }
    qint64 readData(char *, qint64) override { return -1; }
    qint64 writeData(const char *d, qint64 len) override
    {
        ++writes;
        QMutexLocker lock(&mutex);
        data.append(d, len);
        return len;
    }
    QByteArray snapshot()
    {
        QMutexLocker lock(&mutex);
        return data;
    }
};

QByteArray sampleRawLog()
{
    return QByteArray(
        "2026-10-13T10:00:00.000Z info matrix.app: login succeeded slug=alice_example.org\n"
        "2026-10-13T10:00:01.000Z info matrix.rust: open room=!SecretRoomId:example.org "
        "by @alice:example.org store=/home/alice/.local/share/MatrixClient/x\n"
        "2026-10-13T10:00:02.000Z debug lightning.e2ee: session=AAAAAAAAAAAAAAAAAAAAAAAAAAAA\n"
        "2026-10-13T10:00:03.000Z warning matrix.http: GET https://hs.example.org/_matrix/x?access_token=syt_abc_def failed\n"
        "2026-10-13T10:00:04.000Z info matrix.app: typed body=my private message\n"
        "2026-10-13T10:00:05.000Z info matrix.app: recovery_key=EsTc 1234 abcd 5678 efgh 9012 ijkl 3456 mnop 7890 qrst 1234\n"
        "2026-10-13T10:00:06.000Z info matrix.calls: call state active\n");
}

quint32 testCrc32(const QByteArray &data)
{
    static const auto table = [] {
        std::array<quint32, 256> t{};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    quint32 c = 0xFFFFFFFFu;
    for (const char ch : data)
        c = table[(c ^ quint8(ch)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void appendU16(QByteArray &out, quint32 v)
{
    out += char(v & 0xFF);
    out += char((v >> 8) & 0xFF);
}

void appendU32(QByteArray &out, quint32 v)
{
    appendU16(out, v);
    appendU16(out, v >> 16);
}

QByteArray rawDeflate(const QByteArray &data)
{
    const QByteArray framed = qCompress(data, 9);
    if (framed.size() < 10)
        return {};
    return framed.mid(6, framed.size() - 10);
}

struct TestZipEntry {
    QByteArray name;
    QByteArray contents;
    QByteArray payload;
    bool deflated = false;
    quint16 flags = 0x0800;
    quint16 madeBy = 20;
    quint16 diskStart = 0;
    quint32 externalAttributes = 0;
    qint64 declaredBytes = -1;
    qint64 declaredCompressed = -1;
    QByteArray localName;
};

struct TestZipMember {
    QByteArray name;
    QByteArray payload;
    quint32 crc = 0;
    quint32 csize = 0;
    quint32 usize = 0;
};

TestZipMember memberOf(const TestZipEntry &e)
{
    TestZipMember m;
    m.name = e.localName.isEmpty() ? e.name : e.localName;
    m.payload = e.payload;
    if (m.payload.isEmpty() && !e.deflated)
        m.payload = e.contents;
    m.crc = testCrc32(e.contents);
    m.csize = quint32(e.declaredCompressed >= 0 ? e.declaredCompressed
                                                : m.payload.size());
    m.usize = quint32(e.declaredBytes >= 0 ? e.declaredBytes
                                          : e.contents.size());
    return m;
}

QByteArray localHeaderBytes(const TestZipEntry &e, const TestZipMember &m)
{
    const quint16 method = e.deflated ? 8 : 0;
    QByteArray out;
    appendU32(out, 0x04034b50);
    appendU16(out, 20);
    appendU16(out, e.flags);
    appendU16(out, method);
    appendU16(out, 0);
    appendU16(out, 0);
    appendU32(out, m.crc);
    appendU32(out, m.csize);
    appendU32(out, m.usize);
    appendU16(out, quint32(m.name.size()));
    appendU16(out, 0);
    out += m.name;
    out += m.payload;
    return out;
}

void appendCentralEntry(QByteArray &central, const TestZipEntry &e,
                        const TestZipMember &m, quint32 offset)
{
    appendU32(central, 0x02014b50);
    appendU16(central, e.madeBy);
    appendU16(central, 20);
    appendU16(central, e.flags);
    appendU16(central, e.deflated ? 8 : 0);
    appendU16(central, 0);
    appendU16(central, 0);
    appendU32(central, m.crc);
    appendU32(central, m.csize);
    appendU32(central, m.usize);
    appendU16(central, quint32(e.name.size()));
    appendU16(central, 0);
    appendU16(central, 0);
    appendU16(central, e.diskStart);
    appendU16(central, 0);
    appendU32(central, e.externalAttributes);
    appendU32(central, offset);
    central += e.name;
}

QByteArray makeZip(const QList<TestZipEntry> &entries)
{
    QByteArray body;
    QByteArray central;
    for (const TestZipEntry &e : entries) {
        const TestZipMember m = memberOf(e);
        const quint32 offset = quint32(body.size());
        body += localHeaderBytes(e, m);
        appendCentralEntry(central, e, m, offset);
    }
    const quint32 cdOffset = quint32(body.size());
    body += central;
    appendU32(body, 0x06054b50);
    appendU16(body, 0);
    appendU16(body, 0);
    appendU16(body, quint32(entries.size()));
    appendU16(body, quint32(entries.size()));
    appendU32(body, quint32(central.size()));
    appendU32(body, cdOffset);
    appendU16(body, 0);
    return body;
}

QByteArray overlappingZip()
{
    TestZipEntry b;
    b.name = QByteArray("b.txt");
    b.contents = QByteArray("B");
    const TestZipMember bm = memberOf(b);
    const QByteArray bLocal = localHeaderBytes(b, bm);

    TestZipEntry a;
    a.name = QByteArray("a.txt");
    a.contents = QByteArray("pad") + bLocal + QByteArray("tail");
    const TestZipMember am = memberOf(a);

    QByteArray zip = localHeaderBytes(a, am);
    const quint32 bOffset = quint32(30 + a.name.size() + 3);
    QByteArray central;
    appendCentralEntry(central, a, am, 0);
    appendCentralEntry(central, b, bm, bOffset);
    const quint32 cdOffset = quint32(zip.size());
    zip += central;
    appendU32(zip, 0x06054b50);
    appendU16(zip, 0);
    appendU16(zip, 0);
    appendU16(zip, 2);
    appendU16(zip, 2);
    appendU32(zip, quint32(central.size()));
    appendU32(zip, cdOffset);
    appendU16(zip, 0);
    return zip;
}

lx::ZipLimits recoveryBundleLimits()
{
    lx::ZipLimits limits;
    limits.maxArchiveBytes = 64LL * 1024 * 1024;
    limits.maxTotalBytes = 60LL * 1024 * 1024 + 256 * 1024 + 512 * 1024;
    limits.maxEntryBytes = 60LL * 1024 * 1024;
    limits.maxEntries = 3;
    limits.allowedNames = {QStringLiteral("manifest.json"),
                           QStringLiteral("room-keys.txt"),
                           QStringLiteral("settings.json")};
    limits.requiredNames = {QStringLiteral("manifest.json"),
                            QStringLiteral("room-keys.txt")};
    limits.perEntryBytes.insert(QStringLiteral("manifest.json"), 256 * 1024);
    limits.perEntryBytes.insert(QStringLiteral("settings.json"), 512 * 1024);
    return limits;
}

quint32 zipU32(const QByteArray &bytes, qsizetype at)
{
    return quint32(quint8(bytes.at(at)))
        | (quint32(quint8(bytes.at(at + 1))) << 8)
        | (quint32(quint8(bytes.at(at + 2))) << 16)
        | (quint32(quint8(bytes.at(at + 3))) << 24);
}

quint16 zipU16(const QByteArray &bytes, qsizetype at)
{
    return quint16(quint8(bytes.at(at)))
        | (quint16(quint8(bytes.at(at + 1))) << 8);
}

void setZipU32(QByteArray &bytes, qsizetype at, quint32 value)
{
    bytes[at] = char(value & 0xFF);
    bytes[at + 1] = char((value >> 8) & 0xFF);
    bytes[at + 2] = char((value >> 16) & 0xFF);
    bytes[at + 3] = char((value >> 24) & 0xFF);
}

qsizetype zipEndOfCentralDirectory(const QByteArray &bytes)
{
    return bytes.size() - 22;
}

qsizetype zipCentralDirectory(const QByteArray &bytes)
{
    return qsizetype(zipU32(bytes, zipEndOfCentralDirectory(bytes) + 16));
}

}

class LogExportTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_settingsDir;

private Q_SLOTS:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("LogExportTest"));
        QCoreApplication::setApplicationName(QStringLiteral("log-export-test"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                           m_settingsDir.path());
        QSettings().clear();
    }
    void init()
    {
        lx::stopRollingLog();
        qunsetenv("LIGHTNING_NO_ROLLING_LOG");
        QSettings().remove(QStringLiteral("diagnostics"));
    }
    void cleanup() { lx::stopRollingLog(); }

    void theLogIsOffByDefaultAndCreatesNothing()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        lx::setRollingLogDirectory(dir);
        LogExportController controller;
        QVERIFY(!lx::keepLogEnabled());
        QVERIFY(!controller.keepLog());
        QVERIFY(!lx::rollingLogRunning());
        QVERIFY(lx::rollingLogSink() == nullptr);
        if (lx::keepLogEnabled())
            lx::startRollingLog(dir);
        QVERIFY(!QFileInfo::exists(dir));
        QVERIFY(lx::RollingLogDevice::logFiles(dir).isEmpty());
    }

    void turningItOnWritesAndTurningItOffStops()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        lx::setRollingLogDirectory(dir);
        LogExportController controller;
        controller.setDirectory(dir);

        controller.setKeepLog(true);
        QVERIFY(controller.keepLog());
        QVERIFY(lx::keepLogEnabled());
        QVERIFY(lx::rollingLogRunning());
        auto *sink = lx::rollingLogSink();
        QVERIFY(sink);
        sink->log(QtInfoMsg, "t", QStringLiteral("while on"));
        QVERIFY(sink->flush(2000));
        QVERIFY(!lx::RollingLogDevice::logFiles(dir).isEmpty());
        QVERIFY(lx::readRecentLog(dir, 1 << 20).contains("while on"));

        controller.setKeepLog(false);
        QVERIFY(!controller.keepLog());
        QVERIFY(!lx::keepLogEnabled());
        QVERIFY(!lx::rollingLogRunning());
        QVERIFY(lx::rollingLogSink() == nullptr);
        QVERIFY(!sink->log(QtInfoMsg, "t", QStringLiteral("after off")));
        const QByteArray kept = lx::readRecentLog(dir, 1 << 20);
        QVERIFY(kept.contains("while on"));
        QVERIFY(!kept.contains("after off"));
    }

    void theEnvironmentIsAHardOff()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        qputenv("LIGHTNING_NO_ROLLING_LOG", "1");
        LogExportController controller;
        controller.setDirectory(dir);
        controller.setKeepLog(true);
        QVERIFY(controller.keepLogForcedOff());
        QVERIFY(!controller.keepLog());
        QVERIFY(!lx::keepLogEnabled());
        QVERIFY(!lx::startRollingLog(dir));
        QVERIFY(!QFileInfo::exists(dir));
    }

    void deletingSavedLogsRemovesFilesAndKeepsTheLogRunning()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        lx::setRollingLogDirectory(dir);
        QVERIFY(lx::startRollingLog(dir));
        lx::rollingLogSink()->log(QtInfoMsg, "t", QStringLiteral("old"));
        QVERIFY(lx::rollingLogSink()->flush(2000));
        QVERIFY(lx::deleteSavedLogs() >= 1);
        QVERIFY(lx::rollingLogRunning());
        QVERIFY(!lx::readRecentLog(dir, 1 << 20).contains("old"));
        lx::stopRollingLog();
        {
            lx::RollingLogDevice dev(dir, lx::RollingLimits{});
            QVERIFY(dev.open(QIODevice::WriteOnly));
            dev.write("left over\n");
        }
        QVERIFY(lx::deleteSavedLogs() >= 1);
        QVERIFY(!lx::rollingLogRunning());
        QVERIFY(lx::RollingLogDevice::logFiles(dir).isEmpty());
    }

    void matrixIdsBecomeCodes()
    {
        const QString line = QStringLiteral(
            "2026-10-13T10:00:00.000Z info matrix.app: open "
            "room=!AbCdEfGhIj:example.org user=@alice:example.org "
            "alias=#lounge:example.org event=$abcdefghijklmnopqrstuvwxyz0123 "
            "legacy=$oldstyle:example.org twice=@alice:example.org");
        const QString out = sanitize(line);
        for (const char *secret : {"AbCdEfGhIj", "alice", "lounge",
                                   "abcdefghijklmnopqrstuvwxyz0123",
                                   "oldstyle", "example.org"}) {
            QVERIFY2(!out.contains(QLatin1String(secret)), secret);
        }
        QVERIFY(out.contains(QLatin1String("matrix.app: open room=!")));
        static const QRegularExpression user(QStringLiteral("user=(@[0-9a-f]{8})\\b"));
        static const QRegularExpression again(QStringLiteral("twice=(@[0-9a-f]{8})\\b"));
        const auto a = user.match(out);
        const auto b = again.match(out);
        QVERIFY2(a.hasMatch() && b.hasMatch(), qPrintable(out));
        QCOMPARE(a.captured(1), b.captured(1));
        const QString other = sanitize(line, opts("another-salt"));
        QVERIFY(user.match(other).captured(1) != a.captured(1));
    }

    void emptySaltIsPlainRedactId()
    {
        const QString id = QStringLiteral("!room:example.org");
        QCOMPARE(lx::maskMatrixId(id, QByteArray()), matrix::e2ee::redactId(id));
        QVERIFY(lx::maskMatrixId(id, "s") != matrix::e2ee::redactId(id));
        QVERIFY(lx::maskMatrixId(id, "s").startsWith(QLatin1Char('!')));
    }

    void threadTraceCategorySurvivesExportWithoutPaths()
    {
        const QString line = QStringLiteral(
            "2026-10-27T10:00:00.000Z info matrix.thread: "
            "thread_diag reason=session_failed generation=3 "
            "room=!deadbeef root=$cafe1234 loaded_rows=7 "
            "receipt_scope=thread path=/home/alice/private/thread.txt");
        const QString out = sanitize(line, opts("report-salt"));
        QVERIFY(out.contains(QStringLiteral("matrix.thread: thread_diag")));
        QVERIFY(out.contains(QStringLiteral("reason=session_failed")));
        QVERIFY(out.contains(QStringLiteral("receipt_scope=thread")));
        QVERIFY(!out.contains(QStringLiteral("/home/alice")));
        QVERIFY(!out.contains(QStringLiteral("thread.txt")));
    }

    void filesystemPathsAndLocalpartsAreRemoved()
    {
        const QString line = QStringLiteral(
            "2026-10-13T10:00:00.000Z warning matrix.rust: store "
            "/home/alice/.local/share/MatrixClient/matrix-client/alice_example.org/"
            "matrix-rust-sdk-store could not be opened; slug=alice_example.org; "
            "C:\\Users\\alice\\AppData\\Local\\MatrixClient\\x.db; "
            "file:///home/alice/Downloads/a.png");
        const QString out = sanitize(line, opts("s", {QStringLiteral("alice")}));
        QVERIFY2(!out.contains(QLatin1String("alice")), qPrintable(out));
        QVERIFY2(!out.contains(QLatin1String("/home")), qPrintable(out));
        QVERIFY2(!out.contains(QLatin1String("Users")), qPrintable(out));
        QVERIFY(out.contains(QLatin1String("could not be opened")));
        QVERIFY(out.contains(QLatin1String("<path>")));
    }

    void shortLiteralsAreIgnoredRatherThanShreddingText()
    {
        const QString out = sanitize(
            QStringLiteral("2026-10-13T10:00:00.000Z info matrix.app: a bc de"),
            opts("s", {QStringLiteral("a"), QStringLiteral("bc")}));
        QVERIFY(out.endsWith(QLatin1String("a bc de")));
    }

    void tokensCredentialsAndUrlsAreStripped()
    {
        const QString line = QStringLiteral(
            "2026-10-13T10:00:00.000Z debug matrix.http: GET "
            "https://matrix.example.org/_matrix/media/v3/download/x/y"
            "?access_token=syt_YWxpY2U_AbCdEf_0123456789 failed; "
            "https://bob:hunter2@proxy.example.net:8443/p; "
            "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.sig; "
            "password=hunter3; refresh_token: rt-secret-value; "
            "contact carol@mail.example.com; "
            "key QWxpY2VBbGljZUFsaWNlQWxpY2VBbGljZUFsaWNl");
        const QString out = sanitize(line);
        for (const char *secret :
             {"syt_", "YWxpY2U", "hunter2", "hunter3", "eyJhbGci", "rt-secret-value",
              "carol", "_matrix/media", "QWxpY2VBbGlj", "bob:"}) {
            QVERIFY2(!out.contains(QLatin1String(secret)),
                     qPrintable(QString::fromLatin1(secret) + " in " + out));
        }
        QVERIFY(out.contains(QLatin1String("matrix.example.org")));
        QVERIFY(out.contains(QLatin1String("proxy.example.net")));
        QVERIFY(out.contains(QLatin1String("failed")));
    }

    void sensitiveCategoriesAndBodiesAreDropped()
    {
        const QString ts = QStringLiteral("2026-10-13T10:00:00.000Z ");
        QCOMPARE(sanitize(ts + QStringLiteral("debug lightning.e2ee: session x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info lightning.e2ee.recovery: x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info matrix.secret.libsecret: x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info lightning.account.password: x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info lightning.crypto.bootstrap: x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("debug matrix.rust: matrix_sdk_crypto::machine x")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info matrix.app: sent body=hello there")),
                 QStringLiteral("<DROPPED>"));
        QCOMPARE(sanitize(ts + QStringLiteral("info matrix.app: {\"formatted_body\": \"<b>hi\"}")),
                 QStringLiteral("<DROPPED>"));
        QVERIFY(sanitize(ts + QStringLiteral("info lightning.e2eeish: ok")) != QStringLiteral("<DROPPED>"));
        QVERIFY(sanitize(ts + QStringLiteral("info matrix.app: bodyLen=12 ok")) != QStringLiteral("<DROPPED>"));
        QVERIFY(sanitize(ts + QStringLiteral("info matrix.app: screen change 1 -> 2")).contains(QLatin1String("screen change")));
    }

    void controlCharactersAndHugeLinesAreTamed()
    {
        const QString ts = QStringLiteral("2026-10-13T10:00:00.000Z info matrix.app: ");
        const QString out = sanitize(ts + QStringLiteral("a\x1b[31mred\rb"));
        QVERIFY(!out.contains(QChar(0x1b)));
        QVERIFY(!out.contains(QLatin1Char('\r')));
        lx::SanitizeStats st;
        const auto big = lx::sanitizeLine(ts + QString(20000, QLatin1Char('x')) + QLatin1Char(' ') + QString(20000, QLatin1Char('y')),
                                          opts(), &st);
        QVERIFY(big.has_value());
        QVERIFY(big->size() < 4100);
        QCOMPARE(st.truncatedLines, 1);
    }

    void sanitizeLogCountsWhatItRemoved()
    {
        const QString raw = QStringLiteral(
            "2026-10-13T10:00:00.000Z info matrix.app: one @a1:x.org\n"
            "2026-10-13T10:00:01.000Z info lightning.e2ee: secret stuff\n"
            "\n"
            "2026-10-13T10:00:02.000Z info matrix.app: body=hi there\n"
            "2026-10-13T10:00:03.000Z info matrix.app: four\n");
        lx::SanitizeStats st;
        const QString out = lx::sanitizeLog(raw, opts(), &st);
        QCOMPARE(st.linesIn, 4);
        QCOMPARE(st.linesKept, 2);
        QCOMPARE(st.droppedSensitiveCategory, 1);
        QCOMPARE(st.droppedMessageBody, 1);
        QCOMPARE(st.idsReplaced, 1);
        QCOMPARE(out.count(QLatin1Char('\n')), 2);
        QVERIFY(!out.contains(QLatin1String("secret stuff")));
    }

    void lastLinesTakesTheTail()
    {
        const QString t = QStringLiteral("1\n2\n3\n4\n5\n");
        QCOMPARE(lx::lastLines(t, 2), QStringLiteral("4\n5"));
        QCOMPARE(lx::lastLines(t, 99), QStringLiteral("1\n2\n3\n4\n5"));
        QCOMPARE(lx::lastLines(QStringLiteral("a\nb"), 1), QStringLiteral("b"));
        QCOMPARE(lx::lastLines(t, 0), QString());
        QCOMPARE(lx::lastLines(QString(), 5), QString());
    }

    void rollingLogStaysInsideItsBounds()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString dir = tmp.path() + QStringLiteral("/logs");
        lx::RollingLimits lim;
        lim.maxFileBytes = 1000;
        lim.maxTotalBytes = 5000;
        lim.maxFiles = 100;
        {
            lx::RollingLogDevice dev(dir, lim);
            QVERIFY(dev.open(QIODevice::WriteOnly));
            for (int i = 0; i < 200; ++i) {
                const QByteArray line = QByteArray("line-") + QByteArray::number(i)
                    + QByteArray(190, '.') + "\n";
                QCOMPARE(dev.write(line), qint64(line.size()));
            }
        }
        const QStringList files = lx::RollingLogDevice::logFiles(dir);
        qint64 total = 0;
        for (const QString &f : files) {
            const qint64 sz = QFileInfo(f).size();
            QVERIFY2(sz <= lim.maxFileBytes + 200, qPrintable(f));
            total += sz;
        }
        QVERIFY2(total <= lim.maxTotalBytes + lim.maxFileBytes, qPrintable(QString::number(total)));
        QVERIFY(files.size() >= 2);
        const QByteArray recent = lx::readRecentLog(dir, 1 << 20);
        QVERIFY(recent.contains("line-199"));
        QVERIFY(!recent.contains("line-0."));
    }

    void rollingLogHonoursTheFileCountBound()
    {
        QTemporaryDir tmp;
        lx::RollingLimits lim;
        lim.maxFileBytes = 100;
        lim.maxTotalBytes = 1 << 30;
        lim.maxFiles = 3;
        lx::RollingLogDevice dev(tmp.path(), lim);
        QVERIFY(dev.open(QIODevice::WriteOnly));
        for (int i = 0; i < 30; ++i)
            dev.write(QByteArray(150, 'a') + "\n");
        QVERIFY(lx::RollingLogDevice::logFiles(tmp.path()).size() <= 3);
    }

    void theLogFileRollsOnceAtItsCap()
    {
        QTemporaryDir tmp;
        const QString path = tmp.path() + QStringLiteral("/run.log");
        for (int run = 0; run < 3; ++run) {
            lx::CappedLogFile dev(path, 1000);
            QVERIFY(dev.open(QIODevice::WriteOnly));
            for (int i = 0; i < 40; ++i)
                QVERIFY(dev.write(QByteArray("run-") + QByteArray::number(run)
                                  + QByteArray(95, '.') + "\n") > 0);
        }
        QVERIFY(QFileInfo(path).size() <= 1100);
        QVERIFY(QFileInfo(path + QStringLiteral(".1")).size() <= 1100);
        QVERIFY(!QFileInfo::exists(path + QStringLiteral(".2")));
        QFile last(path);
        QVERIFY(last.open(QIODevice::ReadOnly));
        QVERIFY(last.readAll().contains("run-2"));
        QCOMPARE(QFileInfo(path).permissions() & (QFile::ReadOther | QFile::ReadGroup),
                 QFile::Permissions());
    }

    void aLogFileThatIsAFifoIsNeverRolled()
    {
#if defined(Q_OS_UNIX)
        QTemporaryDir tmp;
        const QString path = tmp.path() + QStringLiteral("/pipe.log");
        QVERIFY(::mkfifo(QFile::encodeName(path).constData(), 0600) == 0);
        const int reader = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK);
        QVERIFY(reader >= 0);
        {
            lx::CappedLogFile dev(path, 100);
            QVERIFY(dev.open(QIODevice::WriteOnly));
            for (int i = 0; i < 10; ++i)
                QVERIFY(dev.write(QByteArray(60, 'p') + "\n") > 0);
        }
        ::close(reader);
        struct stat st {};
        QVERIFY(::stat(QFile::encodeName(path).constData(), &st) == 0);
        QVERIFY2(S_ISFIFO(st.st_mode), "the FIFO was replaced by a regular file");
        QVERIFY(!QFileInfo::exists(path + QStringLiteral(".1")));
#else
        QSKIP("POSIX FIFOs only");
#endif
    }

    void aLogFileThatCannotBeMovedIsNotTruncated()
    {
#if defined(Q_OS_UNIX)
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/ro");
        QVERIFY(QDir().mkpath(dir));
        const QString path = dir + QStringLiteral("/run.log");
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray("keep-me\n") + QByteArray(200, 'k') + "\n");
        }
        QFile::setPermissions(dir, QFile::ReadOwner | QFile::ExeOwner);
        auto restore = qScopeGuard([&] {
            QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        });
        if (QFile::rename(path, path + QStringLiteral(".probe"))) {
            QFile::rename(path + QStringLiteral(".probe"), path);
            QSKIP("running with permission to write a read-only directory");
        }
        {
            lx::CappedLogFile dev(path, 100);
            if (dev.open(QIODevice::WriteOnly))
                dev.write("after\n");
        }
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY2(f.readAll().startsWith("keep-me"), "the log was truncated in place");
#else
        QSKIP("POSIX permissions only");
#endif
    }

    void aNewSessionNeverOverwritesAnOlderOne()
    {
        QTemporaryDir tmp;
        for (int session = 0; session < 3; ++session) {
            lx::RollingLogDevice dev(tmp.path(), lx::RollingLimits{});
            QVERIFY(dev.open(QIODevice::WriteOnly));
            dev.write(QByteArray("session-") + QByteArray::number(session) + "\n");
        }
        const QByteArray all = lx::readRecentLog(tmp.path(), 1 << 20);
        QVERIFY(all.contains("session-0"));
        QVERIFY(all.contains("session-1"));
        QVERIFY(all.contains("session-2"));
        QVERIFY(all.indexOf("session-0") < all.indexOf("session-2"));
    }

    void rollingFilesAreOwnerOnly()
    {
#ifdef Q_OS_UNIX
        QTemporaryDir tmp;
        lx::RollingLogDevice dev(tmp.path() + QStringLiteral("/logs"), lx::RollingLimits{});
        QVERIFY(dev.open(QIODevice::WriteOnly));
        dev.write("x\n");
        const QFile::Permissions other = QFile::ReadGroup | QFile::WriteGroup
            | QFile::ExeGroup | QFile::ReadOther | QFile::WriteOther | QFile::ExeOther;
        for (const QString &f : lx::RollingLogDevice::logFiles(tmp.path() + QStringLiteral("/logs")))
            QVERIFY(!(QFile::permissions(f) & other));
        QVERIFY(!(QFile::permissions(tmp.path() + QStringLiteral("/logs")) & other));
#else
        QSKIP("POSIX permissions");
#endif
    }

    void readRecentLogCutsAtALineStart()
    {
        QTemporaryDir tmp;
        lx::RollingLogDevice dev(tmp.path(), lx::RollingLimits{});
        QVERIFY(dev.open(QIODevice::WriteOnly));
        dev.write("first line is long enough to be cut\nsecond\nthird\n");
        int files = 0;
        const QByteArray tail = lx::readRecentLog(tmp.path(), 16, &files);
        QCOMPARE(tail, QByteArray("second\nthird\n"));
        QCOMPARE(files, 1);
        QCOMPARE(lx::readRecentLog(tmp.path() + QStringLiteral("/missing"), 100), QByteArray());
    }

    void coalescingTurnsATrickleIntoFewWrites()
    {
        const auto drive = [](int coalesceMs) {
            auto dev = std::make_unique<CountingDevice>();
            CountingDevice *raw = dev.get();
            dev->open(QIODevice::WriteOnly);
            AsyncLogSink::Limits lim;
            lim.coalesceMs = coalesceMs;
            AsyncLogSink sink(std::move(dev), lim);
            for (int i = 0; i < 60; ++i) {
                sink.log(QtInfoMsg, "t", QStringLiteral("line %1").arg(i));
                QThread::msleep(5);
            }
            QElapsedTimer t;
            t.start();
            const bool flushed = sink.flush(2000);
            const qint64 flushMs = flushed ? t.elapsed() : 99999;
            const int writes = raw->writes.load();
            const QByteArray bytes = raw->snapshot();
            sink.shutdown(1000);
            return std::tuple<int, qint64, int>{writes, flushMs, int(bytes.count('\n'))};
        };
        const auto [coalescedWrites, flushMs, lines] = drive(400);
        QCOMPARE(lines, 60);
        QVERIFY2(coalescedWrites <= 5, qPrintable(QString::number(coalescedWrites)));
        QVERIFY2(flushMs < 300, qPrintable(QString::number(flushMs)));
        const auto [plainWrites, ignored, plainLines] = drive(0);
        Q_UNUSED(ignored)
        QCOMPARE(plainLines, 60);
        QVERIFY2(plainWrites > coalescedWrites * 3, qPrintable(QString::number(plainWrites)));
    }

    void shutdownWritesWhatCoalescingWasHolding()
    {
        auto dev = std::make_unique<CountingDevice>();
        CountingDevice *raw = dev.get();
        dev->open(QIODevice::WriteOnly);
        AsyncLogSink::Limits lim;
        lim.coalesceMs = 10000;
        AsyncLogSink sink(std::move(dev), lim);
        sink.log(QtInfoMsg, "t", QStringLiteral("held"));
        sink.shutdown(2000);
        QVERIFY(raw->snapshot().contains("held"));
    }

    void zipRoundTripsStoredAndDeflatedEntries()
    {
        QByteArray noise(5000, Qt::Uninitialized);
        QRandomGenerator rng(7);
        for (char &c : noise)
            c = char(rng.generate());
        QByteArray text;
        for (int i = 0; i < 20000; ++i)
            text += "2026-10-13T10:00:00.000Z info matrix.app: line " + QByteArray::number(i % 97) + "\n";
        const QList<lx::ZipEntry> in = {{QStringLiteral("text.txt"), text},
                                        {QStringLiteral("empty.txt"), QByteArray()},
                                        {QStringLiteral("noise.bin"), noise},
                                        {QStringLiteral("ünï.txt"), QByteArray("utf8 name")}};
        const QByteArray zip = lx::writeZip(in, QDateTime(QDate(2026, 10, 13), QTime(10, 0), QTimeZone::UTC));
        QVERIFY2(zip.size() < text.size() / 4, "text must be deflated");
        bool ok = false;
        const auto out = lx::readZip(zip, &ok);
        QVERIFY(ok);
        QCOMPARE(out.size(), in.size());
        for (int i = 0; i < in.size(); ++i) {
            QCOMPARE(out[i].name, in[i].name);
            QCOMPARE(out[i].data, in[i].data);
        }
        QByteArray bad = zip;
        bad[bad.size() / 3] = char(bad[bad.size() / 3] ^ 0x55);
        ok = true;
        lx::readZip(bad, &ok);
        QVERIFY2(!ok, "a corrupted archive must not read back");
    }

    void zipRejectsUnsafeEntryNames()
    {
        for (const char *name :
             {"../escape.txt", "/etc/passwd", "C:/windows/x.dll", "a\\b.txt",
              "dir//x"}) {
            TestZipEntry e;
            e.name = QByteArray(name);
            e.contents = QByteArray("payload");
            bool ok = true;
            const auto out = lx::readZip(makeZip({e}), &ok);
            QVERIFY2(!ok, name);
            QVERIFY(out.isEmpty());
        }
    }

    void zipRejectsDuplicateAndMismatchedNames()
    {
        TestZipEntry a;
        a.name = QByteArray("a.txt");
        a.contents = QByteArray("one");
        TestZipEntry b = a;
        b.contents = QByteArray("two");
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({a, b}), &ok).isEmpty());
        QVERIFY(!ok);

        TestZipEntry mismatched;
        mismatched.name = QByteArray("central.txt");
        mismatched.localName = QByteArray("local.txt");
        mismatched.contents = QByteArray("x");
        ok = true;
        QVERIFY(lx::readZip(makeZip({mismatched}), &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsSymlinksAndUnsupportedFlags()
    {
        bool ok = true;
        for (const quint16 madeBy : {quint16(20), quint16(0x0314)}) {
            TestZipEntry link;
            link.name = QByteArray("link");
            link.contents = QByteArray("/etc/shadow");
            link.madeBy = madeBy;
            link.externalAttributes = quint32(0xA1FF) << 16;
            ok = true;
            QVERIFY(lx::readZip(makeZip({link}), &ok).isEmpty());
            QVERIFY(!ok);
        }

        TestZipEntry encrypted;
        encrypted.name = QByteArray("secret");
        encrypted.contents = QByteArray("x");
        encrypted.flags = 0x0801;
        ok = true;
        QVERIFY(lx::readZip(makeZip({encrypted}), &ok).isEmpty());
        QVERIFY(!ok);

        TestZipEntry descriptor;
        descriptor.name = QByteArray("descriptor");
        descriptor.contents = QByteArray("x");
        descriptor.flags = 0x0808;
        ok = true;
        QVERIFY(lx::readZip(makeZip({descriptor}), &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsInconsistentTrailingStructure()
    {
        TestZipEntry e;
        e.name = QByteArray("a.txt");
        e.contents = QByteArray("hello");
        QByteArray zip = makeZip({e});
        zip += QByteArray("JUNK");
        bool ok = true;
        QVERIFY(lx::readZip(zip, &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsTrailingCompressedBytes()
    {
        const QByteArray plain(4096, 'D');
        QByteArray packed = rawDeflate(plain);
        QVERIFY(!packed.isEmpty());
        packed += QByteArray(1, '\0');
        TestZipEntry e;
        e.name = QByteArray("a.txt");
        e.contents = plain;
        e.payload = packed;
        e.deflated = true;
        lx::ZipReadStats stats;
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({e}), lx::ZipLimits{}, &stats, &ok)
                    .isEmpty());
        QVERIFY(!ok);
        QCOMPARE(stats.inflatedBytes, qint64(plain.size()));
    }

    void zipRejectsOverlappingMemberSpans()
    {
        bool ok = true;
        QVERIFY(lx::readZip(overlappingZip(), &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsNonzeroEntryStartDisk()
    {
        TestZipEntry e;
        e.name = QByteArray("a.txt");
        e.contents = QByteArray("x");
        e.diskStart = 1;
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({e}), &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsAnEntryAboveTheDefaultBudget()
    {
        const QByteArray plain(32 * 1024 * 1024 + 1, '\0');
        const QByteArray packed = rawDeflate(plain);
        QVERIFY(!packed.isEmpty());
        TestZipEntry e;
        e.name = QByteArray("bomb.bin");
        e.contents = plain;
        e.payload = packed;
        e.deflated = true;
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({e}), &ok).isEmpty());
        QVERIFY(!ok);
    }

    void zipRejectsTruncatedStructures()
    {
        TestZipEntry e;
        e.name = QByteArray("a.txt");
        e.contents = QByteArray("hello");
        const QByteArray zip = makeZip({e});
        for (qsizetype keep : {zip.size() - 10, qsizetype(30)}) {
            bool ok = true;
            const auto out = lx::readZip(zip.left(keep), &ok);
            QVERIFY(!ok);
            QVERIFY(out.isEmpty());
        }
    }

    void zipStopsInflatingAtTheDeclaredBudget()
    {
        const QByteArray plain(256 * 1024, 'A');
        const QByteArray packed = rawDeflate(plain);
        QVERIFY(!packed.isEmpty());
        TestZipEntry e;
        e.name = QByteArray("payload.bin");
        e.contents = plain;
        e.payload = packed;
        e.deflated = true;
        e.declaredBytes = 128;

        lx::ZipLimits limits;
        limits.maxEntryBytes = 1024 * 1024;
        limits.maxTotalBytes = 1024 * 1024;
        lx::ZipReadStats stats;
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({e}), limits, &stats, &ok).isEmpty());
        QVERIFY(!ok);
        QVERIFY(stats.inflatedBytes > 0);
        QVERIFY(stats.inflatedBytes <= 128);
        QVERIFY(stats.inflatedBytes < plain.size());
        QCOMPARE(stats.entries, 0);

        e.declaredBytes = plain.size();
        lx::ZipReadStats fullStats;
        ok = false;
        const auto out = lx::readZip(makeZip({e}), limits, &fullStats, &ok);
        QVERIFY(ok);
        QCOMPARE(out.size(), 1);
        QCOMPARE(out.first().data, plain);
        QCOMPARE(fullStats.inflatedBytes, qint64(plain.size()));
        QCOMPARE(fullStats.entries, 1);
    }

    void zipRejectsAnEntryAboveTheBudgetBeforeInflating()
    {
        const QByteArray plain(4096, 'B');
        const QByteArray packed = rawDeflate(plain);
        QVERIFY(!packed.isEmpty());
        TestZipEntry e;
        e.name = QByteArray("payload.bin");
        e.contents = plain;
        e.payload = packed;
        e.deflated = true;

        lx::ZipLimits limits;
        limits.maxEntryBytes = 1024;
        limits.maxTotalBytes = 1024;
        lx::ZipReadStats stats;
        bool ok = true;
        QVERIFY(lx::readZip(makeZip({e}), limits, &stats, &ok).isEmpty());
        QVERIFY(!ok);
        QCOMPARE(stats.inflatedBytes, qint64(0));
        QCOMPARE(stats.entries, 0);
    }

    void zipHonoursTheRecoveryBundleLimits()
    {
        const lx::ZipLimits limits = recoveryBundleLimits();
        const auto entry = [](const char *name, const QByteArray &data) {
            TestZipEntry e;
            e.name = QByteArray(name);
            e.contents = data;
            return e;
        };
        const QByteArray manifest = QByteArray("{}");
        const QByteArray roomKeys = QByteArray("keys");
        const QByteArray settings = QByteArray("{}");

        lx::ZipReadStats stats;
        bool ok = false;
        auto out = lx::readZip(makeZip({entry("manifest.json", manifest),
                                        entry("room-keys.txt", roomKeys)}),
                               limits, &stats, &ok);
        QVERIFY(ok);
        QCOMPARE(out.size(), 2);
        QCOMPARE(stats.entries, 2);

        ok = false;
        out = lx::readZip(makeZip({entry("manifest.json", manifest),
                                   entry("room-keys.txt", roomKeys),
                                   entry("settings.json", settings)}),
                          limits, &stats, &ok);
        QVERIFY(ok);
        QCOMPARE(out.size(), 3);

        ok = true;
        QVERIFY(lx::readZip(makeZip({entry("manifest.json", manifest),
                                     entry("room-keys.txt", roomKeys),
                                     entry("extra.bin", QByteArray("x"))}),
                            limits, &stats, &ok)
                    .isEmpty());
        QVERIFY(!ok);

        ok = true;
        QVERIFY(lx::readZip(makeZip({entry("manifest.json", manifest)}), limits,
                            &stats, &ok)
                    .isEmpty());
        QVERIFY(!ok);

        const QByteArray oversizedManifest(256 * 1024 + 1, 'm');
        ok = true;
        QVERIFY(lx::readZip(makeZip({entry("manifest.json", oversizedManifest),
                                     entry("room-keys.txt", roomKeys)}),
                            limits, &stats, &ok)
                    .isEmpty());
        QVERIFY(!ok);
        QCOMPARE(stats.inflatedBytes, qint64(0));
    }

    void zipRejectsLengthAndOffsetOverflow()
    {
        TestZipEntry e;
        e.name = QByteArray("manifest.json");
        e.contents = QByteArray("{}");
        const QByteArray base = makeZip({e});
        const qsizetype eocd = zipEndOfCentralDirectory(base);
        const qsizetype central = zipCentralDirectory(base);
        QCOMPARE(zipU32(base, eocd), quint32(0x06054b50));
        QCOMPARE(zipU32(base, central), quint32(0x02014b50));
        const qsizetype local = qsizetype(zipU32(base, central + 42));

        lx::ZipLimits limits;
        limits.maxArchiveBytes = 4096;
        limits.maxEntryBytes = 4096;
        limits.maxTotalBytes = 8192;
        limits.maxEntries = 3;
        const auto rejectedWithoutOutput = [&](const QByteArray &zip) {
            lx::ZipReadStats stats;
            bool ok = true;
            const auto out = lx::readZip(zip, limits, &stats, &ok);
            QVERIFY(!ok);
            QVERIFY(out.isEmpty());
            QCOMPARE(stats.inflatedBytes, qint64(0));
            QCOMPARE(stats.entries, 0);
        };

        QByteArray archive = base;
        setZipU32(archive, eocd + 16, 0xFFFFFFFFu);
        rejectedWithoutOutput(archive);

        archive = base;
        setZipU32(archive, central + 24, 0xFFFFFFFFu);
        rejectedWithoutOutput(archive);

        archive = base;
        setZipU32(archive, central + 20, 0xFFFFFFFFu);
        setZipU32(archive, local + 18, 0xFFFFFFFFu);
        rejectedWithoutOutput(archive);

        archive = base;
        setZipU32(archive, central + 42, 0xFFFFFFFFu);
        rejectedWithoutOutput(archive);
    }

    void zipBombOutputStaysWithinTheDeclaredCap()
    {
        const QByteArray bomb(8 * 1024 * 1024, 'A');
        const QByteArray packed = rawDeflate(bomb);
        QVERIFY(!packed.isEmpty());
        QVERIFY(packed.size() < bomb.size() / 100);
        const QByteArray live = packed.left(qMax<qsizetype>(1, packed.size() * 3 / 4));

        TestZipEntry e;
        e.name = QByteArray("room-keys.txt");
        e.contents = bomb;
        e.payload = live;
        e.deflated = true;
        e.declaredBytes = 64 * 1024;

        lx::ZipLimits limits;
        limits.maxArchiveBytes = 1024 * 1024;
        limits.maxEntryBytes = 64 * 1024;
        limits.maxTotalBytes = 64 * 1024;
        lx::ZipReadStats stats;
        bool ok = true;
        const auto out = lx::readZip(makeZip({e}), limits, &stats, &ok);
        QVERIFY(!ok);
        QVERIFY(out.isEmpty());
        QCOMPARE(stats.entries, 0);
        QVERIFY(stats.inflatedBytes > 0);
        QVERIFY(stats.inflatedBytes <= 64 * 1024);
        QVERIFY(stats.inflatedBytes < bomb.size());

        TestZipEntry bounded = e;
        bounded.payload = packed;
        bounded.declaredBytes = bomb.size();
        lx::ZipLimits roomy = limits;
        roomy.maxEntryBytes = bomb.size();
        roomy.maxTotalBytes = bomb.size();
        lx::ZipReadStats fullStats;
        ok = false;
        const auto accepted = lx::readZip(makeZip({bounded}), roomy, &fullStats, &ok);
        QVERIFY(ok);
        QCOMPARE(accepted.size(), 1);
        QCOMPARE(accepted.first().data.size(), bomb.size());
        QCOMPARE(fullStats.inflatedBytes, qint64(bomb.size()));
    }

    void zipRejectsDuplicateKnownEntryBeforePreview()
    {
        const auto entry = [](const char *name, const QByteArray &data) {
            TestZipEntry e;
            e.name = QByteArray(name);
            e.contents = data;
            return e;
        };
        const QList<QList<TestZipEntry>> archives = {
            {entry("manifest.json", "{}"), entry("room-keys.txt", "keys"),
             entry("manifest.json", "{}")},
            {entry("manifest.json", "{}"), entry("room-keys.txt", "keys"),
             entry("room-keys.txt", "other")},
        };
        for (const QList<TestZipEntry> &entries : archives) {
            lx::ZipReadStats stats;
            bool ok = true;
            const auto out = lx::readZip(makeZip(entries), recoveryBundleLimits(), &stats, &ok);
            QVERIFY(!ok);
            QVERIFY(out.isEmpty());
            QVERIFY(stats.entries < 3);
            QVERIFY(stats.inflatedBytes <= 8);
        }
    }

    void zipRejectsAmbiguousPathSpellings()
    {
        TestZipEntry manifest;
        manifest.name = QByteArray("manifest.json");
        manifest.contents = QByteArray("{}");
        TestZipEntry keys;
        keys.name = QByteArray("room-keys.txt");
        keys.contents = QByteArray("keys");
        for (const char *name : {"./manifest.json", "manifest.json/", "manifest.json.",
                                 "sub/../manifest.json", "MANIFEST.JSON",
                                 "manifest.json "}) {
            TestZipEntry spelling;
            spelling.name = QByteArray(name);
            spelling.contents = QByteArray("{}");
            lx::ZipReadStats stats;
            bool ok = true;
            const auto out = lx::readZip(makeZip({manifest, keys, spelling}),
                                        recoveryBundleLimits(), &stats, &ok);
            QVERIFY2(!ok, name);
            QVERIFY(out.isEmpty());
            QCOMPARE(stats.entries, 2);
            QCOMPARE(stats.inflatedBytes,
                     qint64(manifest.contents.size() + keys.contents.size()));
        }

        TestZipEntry settings;
        settings.name = QByteArray("settings.json");
        settings.contents = QByteArray("{}");
        lx::ZipReadStats stats;
        bool ok = false;
        const auto control = lx::readZip(makeZip({manifest, keys, settings}),
                                         recoveryBundleLimits(), &stats, &ok);
        QVERIFY(ok);
        QCOMPARE(control.size(), 3);
        QCOMPARE(stats.entries, 3);
    }

    void zipRejectsBadCrc()
    {
        TestZipEntry manifest;
        manifest.name = QByteArray("manifest.json");
        manifest.contents = QByteArray("{}");
        TestZipEntry keys;
        keys.name = QByteArray("room-keys.txt");
        keys.contents = QByteArray("keys");
        QByteArray zip = makeZip({manifest, keys});

        lx::ZipReadStats clean;
        bool ok = false;
        const auto pristine = lx::readZip(zip, recoveryBundleLimits(), &clean, &ok);
        QVERIFY(ok);
        QCOMPARE(pristine.size(), 2);
        QCOMPARE(clean.entries, 2);

        const qsizetype first = zipCentralDirectory(zip);
        const qsizetype second = first + 46 + zipU16(zip, first + 28)
            + zipU16(zip, first + 30) + zipU16(zip, first + 32);
        const qsizetype localSecond = qsizetype(zipU32(zip, second + 42));
        QCOMPARE(zipU32(zip, second), quint32(0x02014b50));
        const quint32 wrong = zipU32(zip, second + 16) ^ 1u;
        setZipU32(zip, second + 16, wrong);
        setZipU32(zip, localSecond + 14, wrong);

        lx::ZipReadStats stats;
        ok = true;
        const auto out = lx::readZip(zip, recoveryBundleLimits(), &stats, &ok);
        QVERIFY(!ok);
        QVERIFY(out.isEmpty());
        QCOMPARE(stats.entries, 1);
        QCOMPARE(stats.inflatedBytes, qint64(manifest.contents.size()));
    }

    void recoveryBundleWriterOutputStillParses()
    {
        const lx::ZipLimits limits = recoveryBundleLimits();
        const QByteArray roomKeys = QByteArray(1024, 'k');

        settingsport::Document doc;
        doc.settings.insert(QStringLiteral("textScale"), 120);
        doc.app = QStringLiteral("0.10.7");
        const QByteArray settings =
            settingsport::buildDocument(doc, QStringLiteral("2026-11-29T12:00:00Z"));

        backup::Manifest manifest;
        manifest.createdAt = QStringLiteral("2026-11-29T12:00:00Z");
        manifest.appVersion = QStringLiteral("0.10.7");
        manifest.scope = backup::Scope::AllRooms;
        manifest.selectedRoomCount = 0;
        manifest.omissions = {backup::Omission::MessageBodies, backup::Omission::Media};
        backup::Entry keyEntry;
        backup::Entry settingsEntry;
        QString error;
        QVERIFY2(backup::makeEntry(QString::fromLatin1(backup::kRoomKeysEntryName), roomKeys,
                                   &keyEntry, &error), qPrintable(error));
        QVERIFY2(backup::makeEntry(QString::fromLatin1(backup::kSettingsEntryName), settings,
                                   &settingsEntry, &error), qPrintable(error));
        manifest.entries = {keyEntry, settingsEntry};
        const QByteArray manifestBytes = backup::buildManifest(manifest, &error);
        QVERIFY2(!manifestBytes.isEmpty(), qPrintable(error));

        const auto member = [](const QList<lx::ZipEntry> &entries, const QString &name) {
            for (const lx::ZipEntry &entry : entries) {
                if (entry.name == name)
                    return entry.data;
            }
            return QByteArray();
        };
        const QDateTime when(QDate(2026, 11, 29), QTime(12, 0), QTimeZone::UTC);

        lx::ZipReadStats stats;
        bool ok = false;
        const auto members = lx::readZip(
            lx::writeZip({{QStringLiteral("manifest.json"), manifestBytes},
                          {QStringLiteral("room-keys.txt"), roomKeys},
                          {QStringLiteral("settings.json"), settings}}, when),
            limits, &stats, &ok);
        QVERIFY(ok);
        QCOMPARE(members.size(), 3);
        QCOMPARE(stats.entries, 3);
        QCOMPARE(stats.inflatedBytes,
                 qint64(manifestBytes.size() + roomKeys.size() + settings.size()));

        const backup::ParseResult parsed =
            backup::parseManifest(member(members, QStringLiteral("manifest.json")));
        QVERIFY2(parsed.ok, qPrintable(parsed.error));
        QCOMPARE(parsed.manifest.entries.size(), 2);
        for (const backup::Entry &entry : parsed.manifest.entries) {
            const QByteArray data = member(members, entry.name);
            QVERIFY2(!data.isEmpty(), qPrintable(entry.name));
            QVERIFY2(backup::entryMatches(entry, data, &error), qPrintable(error));
        }

        const backup::SettingsPreview preview =
            backup::previewSettings(member(members, QStringLiteral("settings.json")), {});
        QVERIFY2(preview.ok, qPrintable(preview.error));
        QCOMPARE(preview.document.settings.value(QStringLiteral("textScale")).toInt(), 120);

        const QByteArray boundaryManifest(256 * 1024, 'm');
        const QByteArray boundarySettings(512 * 1024, 's');
        ok = false;
        const auto boundary = lx::readZip(
            lx::writeZip({{QStringLiteral("manifest.json"), boundaryManifest},
                          {QStringLiteral("room-keys.txt"), roomKeys},
                          {QStringLiteral("settings.json"), boundarySettings}}, when),
            limits, &stats, &ok);
        QVERIFY(ok);
        QCOMPARE(boundary.size(), 3);
        QCOMPARE(boundary.at(0).data.size(), boundaryManifest.size());
        QCOMPARE(boundary.at(2).data.size(), boundarySettings.size());
    }

    void zipFuzzSmokeStaysWithinBounds()
    {
        TestZipEntry manifest;
        manifest.name = QByteArray("manifest.json");
        manifest.contents = QByteArray(64, 'm');
        TestZipEntry keys;
        keys.name = QByteArray("room-keys.txt");
        keys.contents = QByteArray(256, 'k');
        const QByteArray seed = makeZip({manifest, keys});

        lx::ZipLimits limits;
        limits.maxArchiveBytes = 4096;
        limits.maxEntryBytes = 1024;
        limits.maxTotalBytes = 2048;
        limits.maxEntries = 3;
        limits.allowedNames = {QStringLiteral("manifest.json"), QStringLiteral("room-keys.txt")};

        QRandomGenerator rng(0xC0FFEE);
        for (int i = 0; i < 256; ++i) {
            QByteArray mutated = seed;
            const int flips = 1 + int(rng.bounded(4));
            for (int f = 0; f < flips; ++f)
                mutated[int(rng.bounded(quint32(mutated.size())))] ^=
                    char(1u << rng.bounded(8));
            lx::ZipReadStats stats;
            bool ok = false;
            const auto out = lx::readZip(mutated, limits, &stats, &ok);
            QVERIFY2(stats.inflatedBytes <= limits.maxTotalBytes,
                     "inflated output escaped the total budget");
            if (!ok) {
                QVERIFY(out.isEmpty());
                continue;
            }
            QVERIFY(out.size() <= limits.maxEntries);
            qint64 total = 0;
            for (const lx::ZipEntry &entry : out) {
                QVERIFY(entry.data.size() <= limits.maxEntryBytes);
                total += entry.data.size();
            }
            QVERIFY(total <= limits.maxTotalBytes);
        }
    }

    void zipIsAcceptedByAnIndependentReader()
    {
        QProcess probe;
        probe.start(QStringLiteral("python3"), {QStringLiteral("-I"), QStringLiteral("-c"), QStringLiteral("import zipfile")});
        if (!probe.waitForFinished(5000) || probe.exitCode() != 0)
            QSKIP("python3 is not available");
        QTemporaryDir tmp;
        QByteArray text;
        for (int i = 0; i < 5000; ++i)
            text += "line " + QByteArray::number(i) + " of the log\n";
        QFile f(tmp.path() + QStringLiteral("/t.zip"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(lx::writeZip({{QStringLiteral("a.txt"), text}, {QStringLiteral("b.txt"), "hello"}}, QDateTime::currentDateTimeUtc()));
        f.close();
        QProcess p;
        p.start(QStringLiteral("python3"),
                {QStringLiteral("-I"), QStringLiteral("-c"),
                 QStringLiteral("import sys,zipfile; z=zipfile.ZipFile(sys.argv[1]); "
                                "assert z.testzip() is None; "
                                "assert z.read('b.txt')==b'hello'; "
                                "assert z.read('a.txt').count(b'\\n')==5000"),
                 f.fileName()});
        QVERIFY(p.waitForFinished(10000));
        QVERIFY2(p.exitCode() == 0, p.readAllStandardError().constData());
    }

    void theExportedFileHoldsNothingSecretAndSomethingUseful()
    {
        lx::ExportInputs in;
        in.rawLog = sampleRawLog();
        in.diagnostics = QStringLiteral(
            "version: 0.10.0\nactive: @alice:example.org\nstore: /home/alice/x\n");
        in.options = opts("s", {QStringLiteral("alice")});
        in.sessionFiles = 1;
        in.when = QDateTime::currentDateTimeUtc();
        const lx::ExportResult r = lx::buildExport(in);

        bool ok = false;
        const auto entries = lx::readZip(r.zip, &ok);
        QVERIFY(ok);
        QStringList names;
        QString all;
        for (const auto &e : entries) {
            names << e.name;
            all += QString::fromUtf8(e.data);
        }
        QCOMPARE(names, (QStringList{QLatin1String(lx::kReadmeName),
                                     QLatin1String(lx::kDiagnosticsName),
                                     QLatin1String(lx::kLogName)}));
        for (const char *secret :
             {"alice", "SecretRoomId", "/home", "AAAAAAAA", "syt_", "private message",
              "EsTc", "mnop", "example.org/_matrix"}) {
            QVERIFY2(!all.contains(QLatin1String(secret)),
                     qPrintable(QString::fromLatin1(secret) + " leaked:\n" + all));
        }
        QVERIFY(all.contains(QLatin1String("call state active")));
        QVERIFY(all.contains(QLatin1String("hs.example.org")));
        QVERIFY(all.contains(QLatin1String("version: 0.10.0")));
        QVERIFY(all.contains(QLatin1String("no messages, passwords or keys")));
        QCOMPARE(r.stats.droppedSensitiveCategory, 1);
        QCOMPARE(r.stats.droppedMessageBody, 1);
        QVERIFY(r.sanitizedLog.contains(QLatin1String("2 removed")));
        QVERIFY(r.stats.idsReplaced >= 2);
    }

    void theReviewListsEveryFileAndItsExactSanitizedContent()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        auto dev = std::make_unique<lx::RollingLogDevice>(dir, lx::RollingLimits{});
        QVERIFY(dev->open(QIODevice::WriteOnly));
        AsyncLogSink::Limits lim;
        lim.coalesceMs = 500;
        AsyncLogSink sink(std::move(dev), lim);
        sink.log(QtInfoMsg, "matrix.rust",
                 QStringLiteral("room !Xyzzy:example.org for @alice:example.org"));
        sink.log(QtInfoMsg, "matrix.app",
                 QStringLiteral("text body=private message"));
        sink.log(QtInfoMsg, "matrix.calls", QStringLiteral("active"));
        QVERIFY(sink.flush(2000));

        LogExportController controller;
        controller.setDirectory(dir);
        controller.setDiagnosticsProvider([] {
            return QStringLiteral("version: x\nuser: @alice:example.org\n"
                                  "access_token: syt_private_value\n");
        });
        controller.setLiteralsProvider([] {
            return QStringList{QStringLiteral("alice")};
        });
        controller.prepare();
        QTRY_VERIFY_WITH_TIMEOUT(controller.preview().value("ready").toBool(), 5000);

        const QVariantMap p = controller.preview();
        const QVariantList entries = p.value("entries").toList();
        QCOMPARE(entries.size(), 3);
        QStringList names;
        for (const QVariant &v : entries)
            names << v.toMap().value("name").toString();
        QCOMPARE(names, (QStringList{QLatin1String(lx::kReadmeName),
                                     QLatin1String(lx::kDiagnosticsName),
                                     QLatin1String(lx::kLogName)}));
        QVERIFY(p.value("redactions").toMap().value("removedLines").toInt() >= 1);

        QString log;
        QVERIFY(QMetaObject::invokeMethod(&controller, "previewEntry",
                                          Q_RETURN_ARG(QString, log),
                                          Q_ARG(QString, QLatin1String(lx::kLogName))));
        QVERIFY(log.contains(QLatin1String("matrix.calls: active")));
        for (const char *secret : {"Xyzzy", "alice", "private message", "syt_"})
            QVERIFY2(!log.contains(QLatin1String(secret)), secret);

        QString diagnostics;
        QVERIFY(QMetaObject::invokeMethod(&controller, "previewEntry",
                                          Q_RETURN_ARG(QString, diagnostics),
                                          Q_ARG(QString, QLatin1String(lx::kDiagnosticsName))));
        QVERIFY(diagnostics.contains(QLatin1String("version: x")));
        for (const char *secret : {"alice", "syt_"})
            QVERIFY2(!diagnostics.contains(QLatin1String(secret)), secret);

        QString unknown;
        QVERIFY(QMetaObject::invokeMethod(&controller, "previewEntry",
                                          Q_RETURN_ARG(QString, unknown),
                                          Q_ARG(QString, QStringLiteral("../escape"))));
        QVERIFY(unknown.isEmpty());
        sink.shutdown(1000);
    }

    void aFileThroughTheRealSinkAndRollingDeviceExportsClean()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.path() + QStringLiteral("/logs");
        auto dev = std::make_unique<lx::RollingLogDevice>(dir, lx::RollingLimits{});
        QVERIFY(dev->open(QIODevice::WriteOnly));
        AsyncLogSink::Limits lim;
        lim.coalesceMs = 500;
        AsyncLogSink sink(std::move(dev), lim);
        sink.log(QtInfoMsg, "matrix.rust", QStringLiteral("room !Xyzzy:example.org for @alice:example.org"));
        sink.log(QtDebugMsg, "lightning.e2ee", QStringLiteral("megolm session material"));
        sink.log(QtInfoMsg, "matrix.calls", QStringLiteral("active"));
        QVERIFY(sink.flush(2000));

        LogExportController controller;
        controller.setDirectory(dir);
        controller.setDiagnosticsProvider([] { return QStringLiteral("version: x\nuser: @alice:example.org\n"); });
        controller.setLiteralsProvider([] { return QStringList{QStringLiteral("alice")}; });
        QString recent;
        const QByteArray zip = controller.buildZipNow(&recent);
        bool ok = false;
        const auto entries = lx::readZip(zip, &ok);
        QVERIFY(ok);
        QString all;
        for (const auto &e : entries)
            all += QString::fromUtf8(e.data);
        QVERIFY(!all.contains(QLatin1String("alice")));
        QVERIFY(!all.contains(QLatin1String("Xyzzy")));
        QVERIFY(!all.contains(QLatin1String("megolm")));
        QVERIFY(all.contains(QLatin1String("matrix.calls: active")));
        QVERIFY(recent.contains(QLatin1String("matrix.calls: active")));
        QVERIFY(!recent.contains(QLatin1String("alice")));
        sink.shutdown(1000);
    }
};

QTEST_GUILESS_MAIN(LogExportTest)
#include "LogExportTest.moc"
