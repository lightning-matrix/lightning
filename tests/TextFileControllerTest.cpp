#include <QtTest/QtTest>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "media/TextFileController.h"

namespace {
const QString kMime = QStringLiteral("text/plain");
}

class TextFileControllerTest : public QObject
{
    Q_OBJECT

    std::unique_ptr<AppController> m_app;
    MockMatrixClient *m_mock = nullptr;
    QTemporaryDir m_configHome;

    TextFileController *file() const { return m_app->textFile(); }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("text-file-controller-test"));
    }

    void init()
    {
        m_app = std::make_unique<AppController>(AppController::MockBackend);
        QSignalSpy loggedIn(m_app->auth(), &AuthManager::loginSucceeded);
        m_app->auth()->login(QStringLiteral("https://mock.local"), QStringLiteral("alice"),
                             QStringLiteral("unused"));
        QVERIFY(loggedIn.wait(3000));
        m_mock = m_app->findChild<MockMatrixClient *>();
        QVERIFY(m_mock);
        m_mock->setSupportsMediaBridgeForTest(true);
    }

    void cleanup()
    {
        m_mock = nullptr;
        m_app.reset();
    }

    void onlySmallTextFilesOpen_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("mime");
        QTest::addColumn<qint64>("size");
        QTest::addColumn<bool>("viewable");
        const qint64 mb = 1024 * 1024;
        for (const char *extension : { "txt", "md", "json", "log", "csv", "vtt", "srt" })
            QTest::newRow(extension) << QString(QStringLiteral("a.") + QLatin1String(extension))
                                     << QString() << qint64(10) << true;
        QTest::newRow("upper case") << QStringLiteral("README.TXT") << QString() << mb << true;
        QTest::newRow("too large") << QStringLiteral("a.txt") << kMime << mb + 1 << false;
        QTest::newRow("no size") << QStringLiteral("a.txt") << kMime << qint64(0) << false;
        QTest::newRow("html") << QStringLiteral("a.html") << kMime << qint64(10) << false;
        QTest::newRow("pdf") << QStringLiteral("a.pdf") << QStringLiteral("application/pdf")
                             << qint64(10) << false;
        QTest::newRow("double extension") << QStringLiteral("a.txt.exe") << kMime
                                          << qint64(10) << false;
        QTest::newRow("no extension") << QStringLiteral("LICENSE")
                                      << QStringLiteral("text/plain; charset=utf-8")
                                      << qint64(10) << true;
        QTest::newRow("unknown type") << QStringLiteral("LICENSE")
                                      << QStringLiteral("application/octet-stream")
                                      << qint64(10) << false;
        QTest::newRow("html type") << QStringLiteral("page") << QStringLiteral("text/html")
                                   << qint64(10) << false;
    }

    void onlySmallTextFilesOpen()
    {
        QFETCH(QString, name);
        QFETCH(QString, mime);
        QFETCH(qint64, size);
        QFETCH(bool, viewable);
        QCOMPARE(textfile::viewable(name, mime, size), viewable);
    }

    void decodingNeverFails()
    {
        const auto plain = textfile::decode("\xef\xbb\xbfone\r\ntwo\rthree\n");
        QCOMPARE(plain.text, QStringLiteral("one\ntwo\nthree"));
        QCOMPARE(plain.lines, 3);
        QVERIFY(!plain.invalid && !plain.cut && !plain.wrapped);

        const auto broken = textfile::decode(QByteArray("a\xff" "b\0c\x1b[1m \xe2\x82", 12));
        QVERIFY(broken.invalid);
        QCOMPARE(broken.text.at(1), QChar(QChar::ReplacementCharacter));
        QVERIFY(!broken.text.contains(QChar(QChar::Null)));
        QVERIFY(!broken.text.contains(QChar(0x1b)));
        QVERIFY(broken.text.endsWith(QChar(QChar::ReplacementCharacter)));

        const QString spoofed = QStringLiteral("abc\u202Etxt\u2069 אבג\uFDD0");
        const auto controls = textfile::decode(spoofed.toUtf8());
        QVERIFY(controls.invalid);
        QCOMPARE(controls.text, QStringLiteral("abc\uFFFDtxt\uFFFD אבג\uFFFD"));

        QCOMPARE(textfile::decode({}).lines, 0);
    }

    void linesAreCappedAndLongOnesSplit()
    {
        const auto atCap = textfile::decode(QByteArray("x\n").repeated(textfile::kMaxLines));
        QCOMPARE(atCap.lines, textfile::kMaxLines);
        QVERIFY(!atCap.cut);

        const auto over = textfile::decode(QByteArray("x\n").repeated(textfile::kMaxLines + 1));
        QCOMPARE(over.lines, textfile::kMaxLines);
        QVERIFY(over.cut);

        const auto wide =
            textfile::decode(QByteArray(textfile::kMaxLineLength * 2 + 5, 'x'));
        QVERIFY(wide.wrapped);
        QCOMPARE(wide.lines, 3);
        QCOMPARE(wide.text.count(QLatin1Char('x')), textfile::kMaxLineLength * 2 + 5);

        // A split never lands inside a character.
        const auto emoji = textfile::decode(
            QByteArray(QByteArray(textfile::kMaxLineLength - 1, 'x') + "\xf0\x9f\x98\x80" "y"));
        QVERIFY(emoji.text.contains(QString::fromUtf8("\xf0\x9f\x98\x80")));
    }

    void onlyTheLatestFileIsShownAndClosingForgetsIt()
    {
        m_mock->setMediaBytesForTest(QStringLiteral("$first"), "first file", kMime);
        m_mock->setMediaBytesForTest(QStringLiteral("$second"), "second file", kMime);
        m_mock->setMediaDelayForTest(100);
        QSignalSpy shown(file(), &TextFileController::shown);
        file()->open(QStringLiteral("$first"), QStringLiteral("first.txt"));
        QVERIFY(file()->loading());
        file()->open(QStringLiteral("$second"), QStringLiteral("second.txt"));
        QCOMPARE(shown.count(), 2);
        QTRY_VERIFY(!file()->loading());
        QCOMPARE(file()->text(), QStringLiteral("second file"));
        QTest::qWait(150);
        QCOMPARE(file()->text(), QStringLiteral("second file"));

        file()->open(QStringLiteral("$first"), QStringLiteral("first.txt"));
        file()->close();
        QTest::qWait(200);
        QVERIFY(!file()->active());
        QVERIFY(file()->text().isEmpty());
        QVERIFY(file()->fileName().isEmpty());
    }

    void anAnswerLargerThanDeclaredIsRefused()
    {
        m_mock->setMediaBytesForTest(QStringLiteral("$big"),
                                     QByteArray(int(textfile::kMaxBytes) + 1, 'x'), kMime);
        file()->open(QStringLiteral("$big"), QStringLiteral("big.txt"));
        QTRY_VERIFY(file()->failed());
        QVERIFY(file()->tooLarge());
        QVERIFY(file()->text().isEmpty());

        file()->open(QStringLiteral("$missing"), QStringLiteral("missing.txt"));
        QVERIFY(file()->failed() && !file()->tooLarge());
        m_mock->setMediaBytesForTest(QStringLiteral("$missing"), "here now", kMime);
        file()->retry();
        QTRY_COMPARE(file()->text(), QStringLiteral("here now"));

        m_mock->setMediaBytesForTest(QStringLiteral("$empty"), QByteArray(), kMime);
        file()->open(QStringLiteral("$empty"), QStringLiteral("empty.txt"));
        QTRY_VERIFY(!file()->loading());
        QVERIFY(file()->active() && !file()->failed());
        QCOMPARE(file()->lineCount(), 0);
    }

    void signingOutForgetsTheFile()
    {
        m_mock->setMediaBytesForTest(QStringLiteral("$first"), "first file", kMime);
        file()->open(QStringLiteral("$first"), QStringLiteral("first.txt"));
        QTRY_COMPARE(file()->text(), QStringLiteral("first file"));
        Q_EMIT m_mock->loggedOut();
        QVERIFY(!file()->active());
        QVERIFY(file()->text().isEmpty());
    }

    void theViewerShowsPlainTextAndFinds()
    {
        const QByteArray hostile =
            "<b>bold</b> <a href=\"https://example.org\">link</a>\nneedle one\nNeedle two\n";
        m_mock->setMediaBytesForTest(QStringLiteral("$file"), hostile, kMime);

        QStringList warnings;
        QQmlEngine engine;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const QQmlError &error : errors)
                        warnings << error.toString();
                });
        engine.rootContext()->setContextProperty(QStringLiteral("app"), m_app.get());
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport MatrixClient\n"
                          "TextFileViewer { visible: true; width: 420; height: 320 }",
                          QUrl());
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY2(object, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(object.get());
        QVERIFY(window);
        file()->open(QStringLiteral("$file"), QStringLiteral("notes.md"));
        QTRY_COMPARE(file()->lineCount(), 3);

        auto *content = window->findChild<QQuickItem *>(QStringLiteral("textFileContent"));
        QVERIFY(content);
        QCOMPARE(content->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(content->property("text").toString(), file()->text());
        QVERIFY(content->property("text").toString().startsWith(QLatin1String("<b>bold")));
        QVERIFY(content->property("readOnly").toBool());

        auto *field = window->findChild<QQuickItem *>(QStringLiteral("textFileFindField"));
        QVERIFY(field);
        field->setProperty("text", QStringLiteral("needle"));
        QCOMPARE(file()->matchCount(), 2);
        QCOMPARE(content->property("selectedText").toString(), QStringLiteral("needle"));
        file()->findNext(true);
        QCOMPARE(content->property("selectedText").toString(), QStringLiteral("Needle"));
        file()->findNext(true);
        QCOMPARE(file()->matchIndex(), 0);
        field->setProperty("text", QStringLiteral("absent"));
        QCOMPARE(file()->matchCount(), 0);
        QVERIFY(content->property("selectedText").toString().isEmpty());

        window->close();
        QTRY_VERIFY(!file()->active());
        QCOMPARE(content->property("text").toString(), QString());
        QCOMPARE(warnings, QStringList());
    }
};

QTEST_MAIN(TextFileControllerTest)
#include "TextFileControllerTest.moc"
