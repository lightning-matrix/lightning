#include "ai/runtimes/llama/LlamaPure.h"

#include <QJsonObject>
#include <QtTest>

using namespace lightning::ai::llama;

class LlamaPureTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void ggufMagicAccepted();
    void nonGgufRejected_data();
    void nonGgufRejected();
    void paramsAreClamped();
    void paramsUseDefaultsAndFixedContext();
    void thinkingBlockStripped();
    void malformedThinkingTagsUnchanged();
    void plainTextUnchanged();
};

void LlamaPureTest::ggufMagicAccepted()
{
    QVERIFY(looksLikeGguf(QByteArrayLiteral("GGUF")));
}

void LlamaPureTest::nonGgufRejected_data()
{
    QTest::addColumn<QByteArray>("bytes");
    QTest::newRow("png") << QByteArray("\x89PNG\r\n\x1a\n", 8);
    QTest::newRow("zip") << QByteArray("PK\x03\x04", 4);
    QTest::newRow("empty") << QByteArray();
    QTest::newRow("short") << QByteArrayLiteral("GGU");
    QTest::newRow("extended") << QByteArrayLiteral("GGUFx");
    QTest::newRow("lowercase") << QByteArrayLiteral("gguf");
}

void LlamaPureTest::nonGgufRejected()
{
    QFETCH(QByteArray, bytes);
    QVERIFY(!looksLikeGguf(bytes));
}

void LlamaPureTest::paramsAreClamped()
{
    QJsonObject params;
    params.insert(QStringLiteral("maxTokens"), 0);
    params.insert(QStringLiteral("temperature"), -1.0);
    params.insert(QStringLiteral("contextTokens"), 1);
    GenParams gen = parseParams(params);
    QCOMPARE(gen.maxTokens, 32);
    QCOMPARE(gen.temperature, 0.0);
    QCOMPARE(gen.contextTokens, kContextTokens);

    params.insert(QStringLiteral("maxTokens"), 5000);
    params.insert(QStringLiteral("temperature"), 3.0);
    gen = parseParams(params);
    QCOMPARE(gen.maxTokens, 1024);
    QCOMPARE(gen.temperature, 1.0);
    QCOMPARE(gen.contextTokens, kContextTokens);
}

void LlamaPureTest::paramsUseDefaultsAndFixedContext()
{
    GenParams gen = parseParams(QJsonObject{});
    QCOMPARE(gen.maxTokens, 512);
    QCOMPARE(gen.temperature, 0.2);
    QCOMPARE(gen.contextTokens, kContextTokens);

    QJsonObject params;
    params.insert(QStringLiteral("maxTokens"), QStringLiteral("200"));
    params.insert(QStringLiteral("temperature"), QStringLiteral("hot"));
    gen = parseParams(params);
    QCOMPARE(gen.maxTokens, 512);
    QCOMPARE(gen.temperature, 0.2);
}

void LlamaPureTest::thinkingBlockStripped()
{
    QCOMPARE(stripThinking(QStringLiteral("<think >secret</think >\nAnswer")),
             QStringLiteral("Answer"));
    QCOMPARE(stripThinking(QStringLiteral("<think>secret</think>Answer")),
             QStringLiteral("Answer"));
    QCOMPARE(stripThinking(QStringLiteral("  <think >secret</think >Answer")),
             QStringLiteral("Answer"));
    QCOMPARE(stripThinking(QStringLiteral("<think >secret</think >")), QString());
}

void LlamaPureTest::malformedThinkingTagsUnchanged()
{
    const QString unterminated = QStringLiteral("<think >unterminated answer");
    QCOMPARE(stripThinking(unterminated), unterminated);

    const QString overlong =
        QStringLiteral("<think ") + QString(64, QLatin1Char('x'))
        + QStringLiteral(">secret</think >answer");
    QCOMPARE(stripThinking(overlong), overlong);

    const QString thinking =
        QStringLiteral("<thinking>secret</thinking>answer");
    QCOMPARE(stripThinking(thinking), thinking);

    const QString closeOnly = QStringLiteral("</think >answer");
    QCOMPARE(stripThinking(closeOnly), closeOnly);
}

void LlamaPureTest::plainTextUnchanged()
{
    const QString text = QStringLiteral("  plain text\n");
    QCOMPARE(stripThinking(text), text);
}

QTEST_GUILESS_MAIN(LlamaPureTest)

#include "LlamaPureTest.moc"
