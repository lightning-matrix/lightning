#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#ifndef LIGHTNING_BINARY
#define LIGHTNING_BINARY ""
#endif
#ifndef AI_MOCK_RUNTIME
#define AI_MOCK_RUNTIME ""
#endif

namespace {

const QStringList kEngines = {QStringLiteral("whisper"), QStringLiteral("tesseract"),
                              QStringLiteral("bergamot"), QStringLiteral("llama")};

QString binary()
{
    return QStringLiteral(LIGHTNING_BINARY);
}

struct Run {
    bool started = false;
    int exitCode = -1;
    QString out;
    QString err;
};

Run runAiStatus(const QString &runtimeDir)
{
    Run r;
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    env.remove(QStringLiteral("LIGHTNING_AI_ALLOW_MOCK"));
    env.insert(QStringLiteral("LIGHTNING_AI_RUNTIME_DIR"), runtimeDir);
    p.setProcessEnvironment(env);
    p.start(binary(), {QStringLiteral("--ai-status")});
    if (!p.waitForStarted(5000) || !p.waitForFinished(120000))
        return r;
    r.started = true;
    r.exitCode = p.exitCode();
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());
    return r;
}

QString engineLine(const QString &out, const QString &id)
{
    const QRegularExpression pattern(
        QStringLiteral("^engine=%1 .*$").arg(QRegularExpression::escape(id)),
        QRegularExpression::MultilineOption);
    const auto match = pattern.match(out);
    return match.hasMatch() ? match.captured(0) : QString();
}

bool verifyCommon(const Run &r, const QString &runtimeDir)
{
    bool ok = true;
    const auto fail = [&ok](const QString &what) {
        ok = false;
        qWarning() << "ai-status:" << what;
    };
    if (!r.started)
        fail(QStringLiteral("the binary did not run"));
    if (r.exitCode != 0)
        fail(QStringLiteral("exit code %1, stderr: %2").arg(r.exitCode).arg(r.err));
    if (!r.out.contains(QStringLiteral("local-ai compiled-in: yes\n")))
        fail(QStringLiteral("no compiled-in line:\n") + r.out);
    for (const QString &id : kEngines) {
        if (engineLine(r.out, id).isEmpty())
            fail(QStringLiteral("no status line for %1:\n%2").arg(id, r.out));
    }
    if (r.out.contains(runtimeDir))
        fail(QStringLiteral("status output leaked the runtime directory path"));
    if (r.out.contains(QDir::homePath()))
        fail(QStringLiteral("status output leaked the home directory path"));
    return ok;
}

QString python3()
{
    const QString fromEnv = qEnvironmentVariable("LIGHTNING_TEST_PYTHON");
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv))
        return fromEnv;
    return QStandardPaths::findExecutable(QStringLiteral("python3"));
}

bool writeExecutable(const QString &path, const QString &contents)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    if (file.write(contents.toUtf8()) != contents.toUtf8().size())
        return false;
    file.close();
    return QFile::setPermissions(path,
                                 QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                     | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                     | QFileDevice::ExeGroup | QFileDevice::ReadOther
                                     | QFileDevice::ExeOther);
}

QString truthfulFixture(const QString &interpreter)
{
    return QStringLiteral(
               "#!%1\n"
               "import json, os, struct, sys\n"
               "def read_exact(n):\n"
               "    data = b''\n"
               "    while len(data) < n:\n"
               "        chunk = os.read(0, n - len(data))\n"
               "        if not chunk:\n"
               "            sys.exit(0)\n"
               "        data += chunk\n"
               "    return data\n"
               "def frame(header):\n"
               "    body = json.dumps(header).encode()\n"
               "    return struct.pack('>I', len(body)) + body + struct.pack('>I', 0)\n"
               "engine = os.path.basename(sys.argv[0])\n"
               "if engine.startswith('lightning-ai-'):\n"
               "    engine = engine[len('lightning-ai-'):]\n"
               "if engine.endswith('.exe'):\n"
               "    engine = engine[:-4]\n"
               "caps = {'whisper': ['transcription', 'dictation'], "
               "'tesseract': ['ocr'], 'bergamot': ['translation'], "
               "'llama': ['summarization']}.get(engine, [])\n"
               "while True:\n"
               "    (hlen,) = struct.unpack('>I', read_exact(4))\n"
               "    header = json.loads(read_exact(hlen))\n"
               "    (plen,) = struct.unpack('>I', read_exact(4))\n"
               "    if plen:\n"
               "        read_exact(plen)\n"
               "    if header.get('op') == 'hello':\n"
               "        os.write(1, frame({'re': header.get('re', 0), "
               "'protocol': 1, 'engine': engine, "
               "'engineVersion': '9.9.9-fixture', 'capabilities': caps, "
               "'modelFormats': ['fixture'], 'maxThreads': 1}))\n"
               "    elif header.get('op') == 'shutdown':\n"
               "        sys.exit(0)\n")
        .arg(interpreter);
}

QString hungFixture(const QString &interpreter)
{
    return QStringLiteral(
               "#!%1\n"
               "import time\n"
               "while True:\n"
               "    time.sleep(3600)\n")
        .arg(interpreter);
}

QString executableName(const QString &engine)
{
    return QStringLiteral("lightning-ai-%1").arg(engine)
        + QStringLiteral(
#ifdef Q_OS_WIN
              ".exe"
#else
              ""
#endif
          );
}

} // namespace

class AiStatusFlagTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void binaryExists();
    void emptyRuntimeDirReportsEveryKnownEngine();
    void truthfulFixtureReportsItsOwnIdentity();
    void renamedMockDoesNotCountAsWhisper();
    void hungRuntimeReportsNotInstalled();
};

void AiStatusFlagTest::binaryExists()
{
    QVERIFY2(!binary().isEmpty(), "LIGHTNING_BINARY not defined");
    QVERIFY2(QFileInfo::exists(binary()),
             qUtf8Printable("binary not found: " + binary()));
}

void AiStatusFlagTest::emptyRuntimeDirReportsEveryKnownEngine()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const Run first = runAiStatus(dir.path());
    QVERIFY2(verifyCommon(first, dir.path()), qUtf8Printable(first.out));
    for (const QString &id : kEngines) {
        const QString line = engineLine(first.out, id);
        QVERIFY2(QRegularExpression(
                     QStringLiteral("^engine=%1 installed=(yes|no) "
                                    "path-found=(yes|no)( version=\\S+ "
                                    "capabilities=\\S+)?$")
                         .arg(id))
                     .match(line)
                     .hasMatch(),
                 qUtf8Printable(line));
        if (line.contains(QStringLiteral("installed=yes")))
            QVERIFY2(line.contains(QStringLiteral("version="))
                         && line.contains(QStringLiteral("capabilities=")),
                     qUtf8Printable(line));
    }

    const Run second = runAiStatus(dir.path());
    QVERIFY2(verifyCommon(second, dir.path()), qUtf8Printable(second.out));
    QCOMPARE(second.out, first.out);
}

void AiStatusFlagTest::truthfulFixtureReportsItsOwnIdentity()
{
    const QString interpreter = python3();
    if (interpreter.isEmpty())
        QSKIP("no python3 interpreter available for the status fixture");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(writeExecutable(dir.filePath(executableName(QStringLiteral("whisper"))),
                            truthfulFixture(interpreter)));

    const Run r = runAiStatus(dir.path());
    QVERIFY2(verifyCommon(r, dir.path()), qUtf8Printable(r.out));
    QCOMPARE(engineLine(r.out, QStringLiteral("whisper")),
             QStringLiteral("engine=whisper installed=yes path-found=yes "
                            "version=9.9.9-fixture "
                            "capabilities=transcription,dictation"));
}

void AiStatusFlagTest::renamedMockDoesNotCountAsWhisper()
{
    QVERIFY2(!QString(AI_MOCK_RUNTIME).isEmpty(),
             "AI_MOCK_RUNTIME not defined");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString renamed =
        dir.filePath(executableName(QStringLiteral("whisper")));
    QVERIFY(QFile::copy(QStringLiteral(AI_MOCK_RUNTIME), renamed));

    const Run r = runAiStatus(dir.path());
    QVERIFY2(verifyCommon(r, dir.path()), qUtf8Printable(r.out));
    QCOMPARE(engineLine(r.out, QStringLiteral("whisper")),
             QStringLiteral("engine=whisper installed=no path-found=yes"));
    QVERIFY2(!r.out.contains(QStringLiteral("engine=whisper installed=yes")),
             qUtf8Printable(r.out));
}

void AiStatusFlagTest::hungRuntimeReportsNotInstalled()
{
    const QString interpreter = python3();
    if (interpreter.isEmpty())
        QSKIP("no python3 interpreter available for the status fixture");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(writeExecutable(
        dir.filePath(executableName(QStringLiteral("tesseract"))),
        hungFixture(interpreter)));

    const Run r = runAiStatus(dir.path());
    QVERIFY2(verifyCommon(r, dir.path()), qUtf8Printable(r.out));
    QCOMPARE(engineLine(r.out, QStringLiteral("tesseract")),
             QStringLiteral("engine=tesseract installed=no path-found=yes"));
}

QTEST_GUILESS_MAIN(AiStatusFlagTest)
#include "AiStatusFlagTest.moc"
