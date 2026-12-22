#include <QtTest>

#include <QDir>
#include <QFile>
#include <QRegularExpression>

// A test function written outside `private Q_SLOTS:` compiles, sits in the binary and never runs, so its suite
// passes without it. This reads every tests/*Test.cpp and fails on a member function that asserts, is defined
// in a class body, and is never referenced again.
class TestSlotRegistrationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void everyAssertingMemberFunctionIsCalledOrIsASlot();
    void theDetectorFindsAFunctionLeftOutsideTheSlots();

private:
    static QStringList unregistered(const QString &source);
};

QStringList TestSlotRegistrationTest::unregistered(const QString &source)
{
    QStringList found;
    // Ranges of `Q_SLOTS:` sections: from the label to the next access label.
    QList<QPair<int, int>> slotRanges;
    static const QRegularExpression label(
        QStringLiteral("^(?:public|private|protected)[ \\t]*(Q_SLOTS|slots)?[ \\t]*:"),
        QRegularExpression::MultilineOption);
    int openAt = -1;
    auto labels = label.globalMatch(source);
    while (labels.hasNext()) {
        const auto m = labels.next();
        if (openAt >= 0) {
            slotRanges.append({openAt, m.capturedStart()});
            openAt = -1;
        }
        if (!m.captured(1).isEmpty())
            openAt = m.capturedEnd();
    }
    if (openAt >= 0)
        slotRanges.append({openAt, int(source.size())});
    if (slotRanges.isEmpty())
        return found;
    const auto inSlots = [&slotRanges](int pos) {
        for (const auto &range : slotRanges) {
            if (pos >= range.first && pos < range.second)
                return true;
        }
        return false;
    };
    static const QRegularExpression def(
        QStringLiteral("^    (?:static\\s+)?void\\s+(\\w+)\\s*\\([^)]*\\)\\s*\\{"),
        QRegularExpression::MultilineOption);
    auto it = def.globalMatch(source);
    while (it.hasNext()) {
        const auto m = it.next();
        if (inSlots(m.capturedStart()))
            continue;
        const QString name = m.captured(1);
        const int bodyStart = m.capturedEnd();
        const int bodyEnd = source.indexOf(QStringLiteral("\n    }\n"), bodyStart);
        if (bodyEnd < 0)
            continue;
        const QString body = source.mid(bodyStart, bodyEnd - bodyStart);
        if (!body.contains(QRegularExpression(QStringLiteral("\\bQ(VERIFY|COMPARE|TRY_)"))))
            continue;
        const int refs = source.count(QRegularExpression(QStringLiteral("\\b%1\\b").arg(name)));
        if (refs <= 1)
            found << name;
    }
    return found;
}

void TestSlotRegistrationTest::everyAssertingMemberFunctionIsCalledOrIsASlot()
{
    QDir dir(QStringLiteral(TESTS_DIR));
    QVERIFY(dir.exists());
    const QStringList files = dir.entryList({QStringLiteral("*Test.cpp")}, QDir::Files);
    QVERIFY2(files.size() > 100, "the tests directory was not found");
    QStringList problems;
    for (const QString &file : files) {
        QFile f(dir.filePath(file));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(f.readAll());
        for (const QString &name : unregistered(text))
            problems << file + QStringLiteral("::") + name;
    }
    for (const QString &problem : problems)
        qWarning().noquote() << "asserting member function that nothing calls:" << problem;
    QCOMPARE(problems.size(), 0);
}

void TestSlotRegistrationTest::theDetectorFindsAFunctionLeftOutsideTheSlots()
{
    const QString source = QStringLiteral(
        "class T : public QObject {\n"
        "    Q_OBJECT\n"
        "    void looksLikeATest()\n"
        "    {\n"
        "        QVERIFY(true);\n"
        "    }\n"
        "    void helper()\n"
        "    {\n"
        "        QVERIFY(true);\n"
        "    }\n"
        "private Q_SLOTS:\n"
        "    void realCase() { helper(); }\n"
        "};\n");
    QCOMPARE(unregistered(source), QStringList{QStringLiteral("looksLikeATest")});
}

QTEST_APPLESS_MAIN(TestSlotRegistrationTest)
#include "TestSlotRegistrationTest.moc"
