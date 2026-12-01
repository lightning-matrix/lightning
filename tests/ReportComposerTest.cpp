#include "app/ReportComposer.h"

#include <QtTest/QtTest>

namespace {

report::Evidence link(const QString &permalink, bool reported = false)
{
    report::Evidence item;
    item.permalink = permalink;
    item.reported = reported;
    return item;
}

}

class ReportComposerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void messageReasonNamesCategoryAndReportedLink()
    {
        const QString reason = report::composeReason(
            QStringLiteral("harassment"), QString(),
            { link(QStringLiteral("https://matrix.to/#/!r:hs/$e1"), true) },
            false);
        QCOMPARE(reason,
                 QStringLiteral("Category: Harassment\n"
                                "Messages:\n"
                                "1. https://matrix.to/#/!r:hs/$e1 (reported)"));
    }

    void emptyNoteIsOmitted()
    {
        const QString reason = report::composeReason(
            QStringLiteral("spam"), QStringLiteral("   "),
            { link(QStringLiteral("https://m/1"), true) }, false);
        QVERIFY(!reason.contains(QStringLiteral("Note:")));
    }

    void textIsQuotedOnlyWhenRequested()
    {
        report::Evidence first =
            link(QStringLiteral("https://m/1"), true);
        first.text = QStringLiteral("reported words");
        report::Evidence second = link(QStringLiteral("https://m/2"));
        second.text = QStringLiteral("context words");

        const QString off = report::composeReason(
            QStringLiteral("other"), QStringLiteral("why"),
            { first, second }, false);
        QVERIFY(!off.contains(QStringLiteral("\"")));
        QVERIFY(!off.contains(QStringLiteral("reported words")));
        QVERIFY(off.contains(QStringLiteral("Note: why")));

        const QString on = report::composeReason(
            QStringLiteral("other"), QStringLiteral("why"),
            { first, second }, true);
        QCOMPARE(on,
                 QStringLiteral("Category: Other\n"
                                "Note: why\n"
                                "Messages:\n"
                                "1. https://m/1 (reported)\n"
                                "   \"reported words\"\n"
                                "2. https://m/2\n"
                                "   \"context words\""));
    }

    void aQuoteIsCappedAtFiveHundredCharacters()
    {
        report::Evidence item = link(QStringLiteral("https://m/1"), true);
        item.text = QString(600, QLatin1Char('x'));
        const QString reason = report::composeReason(
            QStringLiteral("spam"), QString(), { item }, true);
        const int start = reason.indexOf(QStringLiteral("\""));
        const int end = reason.lastIndexOf(QStringLiteral("\""));
        QVERIFY(start >= 0 && end > start);
        QCOMPARE(end - start - 1, 500);
        QVERIFY(reason.endsWith(QStringLiteral("\u2026\"")));
    }

    void theTotalCapTruncatesQuotesButKeepsEveryLink()
    {
        QList<report::Evidence> items;
        for (int i = 0; i < 5; ++i) {
            const QString permalink =
                QStringLiteral("https://matrix.to/#/!room:example.org/")
                + QString(150, QLatin1Char('r'))
                + QStringLiteral("/$event%1").arg(i);
            report::Evidence item = link(permalink, i == 0);
            item.text = QString(500, QLatin1Char('q'));
            items.append(item);
        }
        const QString reason = report::composeReason(
            QStringLiteral("spam"), QString(1000, QLatin1Char('n')), items,
            true);
        QVERIFY2(reason.size() <= 4000,
                 qPrintable(QStringLiteral("size %1").arg(reason.size())));
        for (int i = 0; i < 5; ++i) {
            const QString tail = QStringLiteral("/$event%1").arg(i);
            QVERIFY2(reason.contains(tail), qPrintable(tail));
        }
    }

    void roomAndUserReasonsCarryNoMessageSection()
    {
        QCOMPARE(report::composeReason(QStringLiteral("spam"),
                                       QStringLiteral("bulk invite"), {}, false),
                 QStringLiteral("Category: Spam\nNote: bulk invite"));
        QCOMPARE(report::composeReason(QString(), QString(), {}, false),
                 QStringLiteral("Category: Other"));
    }

    void categoriesHaveStableLabels()
    {
        QCOMPARE(report::categoryLabel(QStringLiteral("spam")),
                 QStringLiteral("Spam"));
        QCOMPARE(report::categoryLabel(QStringLiteral("illegal")),
                 QStringLiteral("Illegal content"));
        QCOMPARE(report::categoryLabel(QStringLiteral("impersonation")),
                 QStringLiteral("Impersonation"));
        QCOMPARE(report::categoryLabel(QStringLiteral("harassment")),
                 QStringLiteral("Harassment"));
        QCOMPARE(report::categoryLabel(QStringLiteral("other")),
                 QStringLiteral("Other"));
    }
};

QTEST_MAIN(ReportComposerTest)
#include "ReportComposerTest.moc"
