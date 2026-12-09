#include "models/IssueContext.h"

#include <QUrl>
#include <QtTest/QtTest>

using matrix::issue_context::Card;
using matrix::issue_context::classify;
using matrix::issue_context::firstInBody;

class IssueContextTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void githubIssueAndPull()
    {
        const Card issue = classify(
            QUrl(QStringLiteral("https://github.com/octo/repo/issues/7")));
        QVERIFY(issue.valid());
        QCOMPARE(issue.provider, QStringLiteral("GitHub"));
        QCOMPARE(issue.kind, QStringLiteral("issue"));
        QCOMPARE(issue.owner, QStringLiteral("octo"));
        QCOMPARE(issue.repo, QStringLiteral("repo"));
        QCOMPARE(issue.number, 7);
        QCOMPARE(issue.url, QStringLiteral("https://github.com/octo/repo/issues/7"));

        const Card pull = classify(
            QUrl(QStringLiteral("https://github.com/octo/repo/pull/12")));
        QVERIFY(pull.valid());
        QCOMPARE(pull.kind, QStringLiteral("pull"));
        QCOMPARE(pull.number, 12);
    }

    void gitlabGroupsAndMergeRequests()
    {
        const Card issue = classify(QUrl(QStringLiteral(
            "https://gitlab.com/group/sub/repo/-/issues/3")));
        QVERIFY(issue.valid());
        QCOMPARE(issue.provider, QStringLiteral("GitLab"));
        QCOMPARE(issue.owner, QStringLiteral("group/sub"));
        QCOMPARE(issue.repo, QStringLiteral("repo"));
        QCOMPARE(issue.number, 3);

        const Card mr = classify(QUrl(QStringLiteral(
            "https://gitlab.com/group/repo/-/merge_requests/9")));
        QVERIFY(mr.valid());
        QCOMPARE(mr.kind, QStringLiteral("pull"));
        QCOMPARE(mr.owner, QStringLiteral("group"));
        QCOMPARE(mr.repo, QStringLiteral("repo"));
        QCOMPARE(mr.number, 9);
    }

    void codebergIssueAndPull()
    {
        const Card issue = classify(
            QUrl(QStringLiteral("https://codeberg.org/a/b/issues/4")));
        QVERIFY(issue.valid());
        QCOMPARE(issue.provider, QStringLiteral("Codeberg"));
        QCOMPARE(issue.kind, QStringLiteral("issue"));

        const Card pull = classify(
            QUrl(QStringLiteral("https://codeberg.org/a/b/pulls/5")));
        QVERIFY(pull.valid());
        QCOMPARE(pull.kind, QStringLiteral("pull"));
    }

    void aQueryOrFragmentIsNeverPartOfTheCard()
    {
        const Card card = classify(QUrl(QStringLiteral(
            "https://github.com/octo/repo/issues/7?access_token=SECRET#note")));
        QVERIFY(card.valid());
        QCOMPARE(card.url, QStringLiteral("https://github.com/octo/repo/issues/7"));
        QVERIFY(!card.url.contains(QStringLiteral("SECRET")));
    }

    void credentialsAndUnsupportedFormsStayOrdinaryLinks()
    {
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://user:token@github.com/o/r/issues/1"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com:443/o/r/issues/1"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "http://github.com/o/r/issues/1"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://git.example.org/o/r/issues/1"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com/o/r/blob/main/README.md"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com/o/r/issues/1/files"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com/o/r/issues/0"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com/o/r/issues/x"))).valid());
        QVERIFY(!classify(QUrl(QStringLiteral(
            "https://github.com/o/r/issues/../../../x"))).valid());
        QVERIFY(!classify(QUrl()).valid());
    }

    void firstInBodySkipsEarlierUnrelatedLinks()
    {
        const Card card = firstInBody(QStringLiteral(
            "notes https://example.org/a then "
            "https://github.com/octo/repo/pull/8, see it"));
        QVERIFY(card.valid());
        QCOMPARE(card.kind, QStringLiteral("pull"));
        QCOMPARE(card.number, 8);
    }

    void firstInBodyRejectsAWrappedScheme()
    {
        QVERIFY(!firstInBody(QStringLiteral(
            "blob:https://github.com/o/r/issues/1")).valid());
        QVERIFY(!firstInBody(QStringLiteral("no links here")).valid());
    }
};

QTEST_GUILESS_MAIN(IssueContextTest)
#include "IssueContextTest.moc"
