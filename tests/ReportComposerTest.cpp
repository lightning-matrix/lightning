#include "app/ReportComposer.h"

#include <QJsonDocument>
#include <QJsonObject>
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

    void embeddedNulNeverReachesTheWire()
    {
        QString note = QStringLiteral("before");
        note += QChar(0);
        note += QStringLiteral("after");
        report::Evidence item = link(QStringLiteral("https://m/1"), true);
        item.text = QStringLiteral("a");
        item.text += QChar(0);
        item.text += QStringLiteral("b");

        const QString reason = report::composeReason(
            QStringLiteral("spam"), note, { item }, true);
        QVERIFY2(!reason.contains(QChar(0)), "NUL reached the reason string");
        QVERIFY(reason.contains(QStringLiteral("before")));
        QVERIFY(reason.contains(QStringLiteral("after")));

        const QJsonObject object{ { QStringLiteral("reason"), reason } };
        const QByteArray wire =
            QJsonDocument(object).toJson(QJsonDocument::Compact);
        QJsonParseError error{};
        const QJsonObject parsed =
            QJsonDocument::fromJson(wire, &error).object();
        QVERIFY2(error.error == QJsonParseError::NoError,
                 qPrintable(error.errorString()));
        QCOMPARE(parsed.value(QStringLiteral("reason")).toString(), reason);
    }

    void truncationDoesNotSplitSurrogatePairs()
    {
        QString text(498, QLatin1Char('x'));
        text += QChar(0xD83D);
        text += QChar(0xDE00);
        text += QStringLiteral("tail");
        report::Evidence item = link(QStringLiteral("https://m/1"), true);
        item.text = text;

        const QString reason = report::composeReason(
            QStringLiteral("spam"), QString(), { item }, true);
        for (int i = 0; i < reason.size(); ++i) {
            const QChar c = reason.at(i);
            if (c.isHighSurrogate()) {
                QVERIFY2(i + 1 < reason.size()
                             && reason.at(i + 1).isLowSurrogate(),
                         "a truncation left a lone high surrogate");
            } else if (c.isLowSurrogate()) {
                QVERIFY2(i > 0 && reason.at(i - 1).isHighSurrogate(),
                         "a truncation left a lone low surrogate");
            }
        }
        QCOMPARE(QString::fromUtf8(reason.toUtf8()), reason);

        const QJsonObject object{ { QStringLiteral("reason"), reason } };
        const QByteArray wire =
            QJsonDocument(object).toJson(QJsonDocument::Compact);
        QJsonParseError error{};
        const QJsonObject parsed =
            QJsonDocument::fromJson(wire, &error).object();
        QVERIFY2(error.error == QJsonParseError::NoError,
                 qPrintable(error.errorString()));
        QCOMPARE(parsed.value(QStringLiteral("reason")).toString(), reason);
    }

    void anOverBudgetLinkBlockIsNeverCut()
    {
        QList<report::Evidence> items;
        QStringList links;
        for (int i = 0; i < 30; ++i) {
            const QString permalink =
                QStringLiteral("https://matrix.to/#/!room:example.org/")
                + QString(180, QLatin1Char('r'))
                + QStringLiteral("/$event%1").arg(i);
            links.append(permalink);
            items.append(link(permalink, i == 0));
        }
        const QString reason = report::composeReason(
            QStringLiteral("spam"), QString(200, QLatin1Char('n')), items,
            false, 500, 500);
        QVERIFY2(reason.size() > 500,
                 "the mandatory link block was silently cut to the cap");
        for (const QString &permalink : std::as_const(links))
            QVERIFY2(reason.contains(permalink),
                     "a link was cut at the total cap");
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
