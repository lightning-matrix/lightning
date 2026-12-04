#include "app/AutomationRules.h"
#include "app/FollowUpController.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

class AutomationRulesTest : public QObject
{
    Q_OBJECT

private:
    struct Fixture {
        QTemporaryDir dir;
        FollowUpController followUps;
        AutomationRulesController rules;
        Fixture()
        {
            followUps.openFor(dir.filePath(QStringLiteral("follow-ups.json")));
            rules.setFollowUps(&followUps);
            rules.openFor(dir.filePath(QStringLiteral("automation-rules.json")));
        }
    };

private Q_SLOTS:
    void previewIsDeterministicAndChangesNothing()
    {
        Fixture f;
        const QVariantMap first = f.rules.previewRule(
            QStringLiteral("bug"), QString(), QStringLiteral("reply"),
            QStringLiteral("!room:example.org"), QStringLiteral("found a bug"));
        const QVariantMap second = f.rules.previewRule(
            QStringLiteral("bug"), QString(), QStringLiteral("reply"),
            QStringLiteral("!room:example.org"), QStringLiteral("found a bug"));
        QCOMPARE(first, second);
        QVERIFY(first.value(QStringLiteral("valid")).toBool());
        QVERIFY(first.value(QStringLiteral("matched")).toBool());
        QCOMPARE(first.value(QStringLiteral("action")).toString(),
                 QStringLiteral("reply"));
        QVERIFY(f.rules.entries().isEmpty());
        QVERIFY(f.rules.runLog().isEmpty());
        QVERIFY(f.followUps.entries().isEmpty());
        QVERIFY(!f.rules.previewRule(
            QStringLiteral("bug"), QString(), QStringLiteral("send"),
            QStringLiteral("!room:example.org"), QStringLiteral("found a bug"))
            .value(QStringLiteral("valid")).toBool());
    }

    void aMatchingRuleSetsOnlyTheLocalFollowUpMark()
    {
        Fixture f;
        const QString id = f.rules.addRule(QStringLiteral("Bugs"),
                                           QStringLiteral("bug"),
                                           QString(), QStringLiteral("reply"));
        QVERIFY(!id.isEmpty());
        f.rules.observe(QStringLiteral("!room:example.org"),
                        QStringLiteral("$event"), QStringLiteral("$root"),
                        QStringLiteral("there is a bug here"));
        QCOMPARE(f.followUps.stateOf(QStringLiteral("!room:example.org"),
                                     QStringLiteral("$event")),
                 QStringLiteral("reply"));
        QCOMPARE(f.followUps.entries().size(), 1);
        const QVariantList log = f.rules.runLog();
        QCOMPARE(log.size(), 1);
        const QVariantMap entry = log.first().toMap();
        QCOMPARE(entry.value(QStringLiteral("ruleId")).toString(), id);
        QCOMPARE(entry.value(QStringLiteral("action")).toString(),
                 QStringLiteral("reply"));
        QCOMPARE(entry.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$event"));
    }

    void pausedStopsEvaluationButNotPreview()
    {
        Fixture f;
        f.rules.addRule(QStringLiteral("Bugs"), QStringLiteral("bug"),
                        QString(), QStringLiteral("waiting"));
        f.rules.setPaused(true);
        QVERIFY(f.rules.paused());
        f.rules.observe(QStringLiteral("!room:example.org"),
                        QStringLiteral("$event"), QString(), QStringLiteral("bug"));
        QVERIFY(f.followUps.entries().isEmpty());
        QVERIFY(f.rules.runLog().isEmpty());
        QVERIFY(f.rules.previewRule(QStringLiteral("bug"), QString(),
                                    QStringLiteral("waiting"),
                                    QStringLiteral("!room:example.org"),
                                    QStringLiteral("bug"))
                    .value(QStringLiteral("matched")).toBool());
    }

    void roomFilterAndDisabledRulesDoNotApply()
    {
        Fixture f;
        const QString roomRule = f.rules.addRule(
            QStringLiteral("Elsewhere"), QStringLiteral("bug"),
            QStringLiteral("!other:example.org"), QStringLiteral("reply"));
        QVERIFY(!roomRule.isEmpty());
        f.rules.observe(QStringLiteral("!room:example.org"),
                        QStringLiteral("$one"), {}, QStringLiteral("bug"));
        QVERIFY(f.followUps.entries().isEmpty());

        const QString disabled = f.rules.addRule(
            QStringLiteral("Off"), QStringLiteral("bug"), QString(),
            QStringLiteral("waiting"));
        f.rules.setRuleEnabled(disabled, false);
        f.rules.observe(QStringLiteral("!room:example.org"),
                        QStringLiteral("$two"), {}, QStringLiteral("bug"));
        QVERIFY(f.followUps.entries().isEmpty());
        QVERIFY(f.rules.runLog().isEmpty());
    }

    void anExternalOrUnknownActionIsRefused()
    {
        Fixture f;
        QVERIFY(f.rules.addRule(QStringLiteral("Send"), QStringLiteral("x"),
                                QString(), QStringLiteral("send")).isEmpty());
        QVERIFY(f.rules.addRule(QStringLiteral("Redact"), QStringLiteral("x"),
                                QString(), QStringLiteral("redact")).isEmpty());
        QVERIFY(f.rules.addRule(QStringLiteral("Invite"), QStringLiteral("x"),
                                QString(), QStringLiteral("invite")).isEmpty());
        QVERIFY(f.rules.addRule(QString(), QStringLiteral("x"), QString(),
                                QStringLiteral("reply")).isEmpty());
        QVERIFY(f.rules.addRule(QStringLiteral("Empty"), QString(), QString(),
                                QStringLiteral("reply")).isEmpty());
        QVERIFY(f.rules.entries().isEmpty());
        QVERIFY(!f.rules.error().isEmpty());
    }

    void theSameEventIsNeverMarkedOrLoggedTwice()
    {
        Fixture f;
        f.rules.addRule(QStringLiteral("Bugs"), QStringLiteral("bug"),
                        QString(), QStringLiteral("reply"));
        for (int i = 0; i < 3; ++i)
            f.rules.observe(QStringLiteral("!room:example.org"),
                            QStringLiteral("$event"), {}, QStringLiteral("bug"));
        QCOMPARE(f.rules.runLog().size(), 1);
        QCOMPARE(f.followUps.entries().size(), 1);
        QCOMPARE(f.followUps.stateOf(QStringLiteral("!room:example.org"),
                                     QStringLiteral("$event")),
                 QStringLiteral("reply"));
    }

    void rulesAndReadableStatePersistWithoutMessageText()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString rulesPath = dir.filePath(QStringLiteral("automation-rules.json"));
        const QString followPath = dir.filePath(QStringLiteral("follow-ups.json"));
        {
            FollowUpController followUps;
            followUps.openFor(followPath);
            AutomationRulesController rules;
            rules.setFollowUps(&followUps);
            rules.openFor(rulesPath);
            QVERIFY(!rules.addRule(QStringLiteral("Bugs"),
                                   QStringLiteral("needle"), QString(),
                                   QStringLiteral("waiting")).isEmpty());
            rules.observe(QStringLiteral("!room:example.org"),
                          QStringLiteral("$event"), {},
                          QStringLiteral("needle in a secret body phrase"));
            QFile file(rulesPath);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QByteArray stored = file.readAll();
            QVERIFY(stored.contains("needle"));
            QVERIFY(!stored.contains("secret body phrase"));
            QVERIFY(!stored.contains("$event"));
        }
        FollowUpController followUps;
        followUps.openFor(followPath);
        AutomationRulesController rules;
        rules.setFollowUps(&followUps);
        rules.openFor(rulesPath);
        QCOMPARE(rules.entries().size(), 1);
        QCOMPARE(rules.entries().first().contains, QStringLiteral("needle"));
        QCOMPARE(followUps.stateOf(QStringLiteral("!room:example.org"),
                                   QStringLiteral("$event")),
                 QStringLiteral("waiting"));
    }

    void ruleCapacityAndLogLengthAreBounded()
    {
        Fixture f;
        for (int i = 0; i < AutomationRulesController::kMaxRules; ++i)
            QVERIFY(!f.rules.addRule(QStringLiteral("Rule %1").arg(i),
                                     QStringLiteral("match"), QString(),
                                     QStringLiteral("reply")).isEmpty());
        QVERIFY(f.rules.addRule(QStringLiteral("One too many"),
                                QStringLiteral("match"), QString(),
                                QStringLiteral("reply")).isEmpty());
        QCOMPARE(f.rules.entries().size(), AutomationRulesController::kMaxRules);
        for (int i = 0; i < AutomationRulesController::kMaxRunLog + 5; ++i)
            f.rules.observe(QStringLiteral("!room:example.org"),
                            QStringLiteral("$e%1").arg(i), {},
                            QStringLiteral("match"));
        QCOMPARE(f.rules.runLog().size(), AutomationRulesController::kMaxRunLog);
        QCOMPARE(f.rules.runLog().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$e%1").arg(AutomationRulesController::kMaxRunLog + 4));
    }
};

QTEST_GUILESS_MAIN(AutomationRulesTest)
#include "AutomationRulesTest.moc"
