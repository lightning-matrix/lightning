#include "app/WorkspaceSet.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include <cmath>

using lightning::WorkspaceSet;

namespace {

const WorkspaceSet::Workspace *workspaceById(const WorkspaceSet &set,
                                             const QString &id)
{
    for (const auto &workspace : set.workspaces()) {
        if (workspace.id == id)
            return &workspace;
    }
    return nullptr;
}

const WorkspaceSet::PaneRecord *paneById(const WorkspaceSet::Workspace &workspace,
                                         const QString &id)
{
    for (const auto &pane : workspace.panes) {
        if (pane.id == id)
            return &pane;
    }
    return nullptr;
}

QByteArray jsonOf(const QJsonObject &root)
{
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QJsonObject paneJson(const QString &id, const QString &room,
                     const QString &thread = {}, bool panel = false,
                     double size = 1.0)
{
    return QJsonObject{
        { QStringLiteral("id"), id },
        { QStringLiteral("room"), room },
        { QStringLiteral("thread"), thread },
        { QStringLiteral("threadPanel"), panel },
        { QStringLiteral("size"), size },
    };
}

QJsonObject workspaceJson(const QString &id, const QString &name,
                          const QJsonArray &panes, const QString &focus)
{
    return QJsonObject{
        { QStringLiteral("id"), id },
        { QStringLiteral("name"), name },
        { QStringLiteral("focus"), focus },
        { QStringLiteral("panes"), panes },
    };
}

}

class WorkspaceSetTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void defaultIsOneWorkspaceWithOnePaneOnTheLastRoom()
    {
        const WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:example.org"));
        QCOMPARE(set.workspaces().size(), 1);
        QCOMPARE(set.activeId(), QStringLiteral("w1"));
        const auto &workspace = set.workspaces().first();
        QCOMPARE(workspace.id, QStringLiteral("w1"));
        QCOMPARE(workspace.name, QStringLiteral("Default"));
        QCOMPARE(workspace.panes.size(), 1);
        QCOMPARE(workspace.panes.first().id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.first().room, QStringLiteral("!a:example.org"));
        QVERIFY(workspace.panes.first().thread.isEmpty());
        QVERIFY(!workspace.panes.first().threadPanel);
        QCOMPARE(workspace.panes.first().size, 1.0);
        QCOMPARE(workspace.focus, QStringLiteral("p1"));
        QCOMPARE(set.activeIndex(), 0);

        const WorkspaceSet empty = WorkspaceSet::defaultFor(QString());
        QCOMPARE(empty.workspaces().size(), 1);
        QVERIFY(empty.workspaces().first().panes.first().room.isEmpty());
    }

    void openInNewPaneAppendsAfterFocusSplitsSizeAndFocuses()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        auto workspace = set.activeWorkspace();
        QCOMPARE(workspace.panes.size(), 2);
        QCOMPARE(workspace.panes.at(0).id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.at(1).id, QStringLiteral("p2"));
        QCOMPARE(workspace.panes.at(0).size, 0.5);
        QCOMPARE(workspace.panes.at(1).size, 0.5);
        QCOMPARE(workspace.focus, QStringLiteral("p2"));

        QCOMPARE(set.openInNewPane(QStringLiteral("!c:x")), QStringLiteral("p3"));
        workspace = set.activeWorkspace();
        QCOMPARE(workspace.panes.size(), 3);
        QCOMPARE(workspace.panes.at(0).id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.at(1).id, QStringLiteral("p2"));
        QCOMPARE(workspace.panes.at(2).id, QStringLiteral("p3"));
        QCOMPARE(workspace.focus, QStringLiteral("p3"));
        QCOMPARE(workspace.panes.at(0).size, 0.5);
        QCOMPARE(workspace.panes.at(1).size, 0.25);
        QCOMPARE(workspace.panes.at(2).size, 0.25);
    }

    void openingAnExistingTargetFocusesIt()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QVERIFY(set.setFocus(QStringLiteral("p1")));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().panes.size(), 2);
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p2"));
    }

    void fifthPaneIsRefused()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!c:x")), QStringLiteral("p3"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!d:x")), QStringLiteral("p4"));
        QCOMPARE(set.activeWorkspace().panes.size(), 4);
        QCOMPARE(set.openInNewPane(QStringLiteral("!e:x")), QString());
        QCOMPARE(set.activeWorkspace().panes.size(), 4);
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p2"));
    }

    void retargetToAnExistingTargetFocusesThatPane()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QVERIFY(set.setFocus(QStringLiteral("p1")));
        QCOMPARE(set.retarget(QStringLiteral("p1"), QStringLiteral("!b:x")),
                 QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p2"));
        QCOMPARE(paneById(set.activeWorkspace(), QStringLiteral("p1"))->room,
                 QStringLiteral("!a:x"));

        QCOMPARE(set.retarget(QStringLiteral("p1"), QStringLiteral("!c:x")),
                 QStringLiteral("p1"));
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p1"));
        QCOMPARE(paneById(set.activeWorkspace(), QStringLiteral("p1"))->room,
                 QStringLiteral("!c:x"));
    }

    void threadTargetsAreDistinctFromTheirRoomAndAThreadPanelCountsAsItsThread()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!a:x"), QStringLiteral("$root")),
                 QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().panes.size(), 2);
        QCOMPARE(paneById(set.activeWorkspace(), QStringLiteral("p2"))->thread,
                 QStringLiteral("$root"));

        QVERIFY(set.setThreadPanel(QStringLiteral("p1"), QStringLiteral("$panel"), true));
        const auto panelPane = paneById(set.activeWorkspace(), QStringLiteral("p1"));
        QVERIFY(panelPane->threadPanel);
        QCOMPARE(panelPane->thread, QStringLiteral("$panel"));

        QVERIFY(set.setFocus(QStringLiteral("p2")));
        QCOMPARE(set.openInNewPane(QStringLiteral("!a:x"), QStringLiteral("$panel")),
                 QStringLiteral("p1"));
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p1"));

        QCOMPARE(set.openInNewPane(QStringLiteral("!a:x")), QStringLiteral("p1"));
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p1"));

        QVERIFY(!set.setThreadPanel(QStringLiteral("p1"), QStringLiteral("$root"), true));
        QCOMPARE(set.activeWorkspace().panes.size(), 2);

        QVERIFY(set.setThreadPanel(QStringLiteral("p1"), QStringLiteral("$panel"), false));
        QVERIFY(!paneById(set.activeWorkspace(), QStringLiteral("p1"))->threadPanel);
        QVERIFY(paneById(set.activeWorkspace(), QStringLiteral("p1"))->thread.isEmpty());
    }

    void closeGivesSizeToNeighbourAndRefusesTheLastPane()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QVERIFY(set.closePane(QStringLiteral("p2")));
        QCOMPARE(set.activeWorkspace().panes.size(), 1);
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p1"));
        QCOMPARE(set.activeWorkspace().panes.first().size, 1.0);
        QVERIFY(!set.closePane(QStringLiteral("p1")));
        QCOMPARE(set.activeWorkspace().panes.size(), 1);

        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!c:x")), QStringLiteral("p3"));
        QVERIFY(set.setSizes({ 0.6, 0.2, 0.2 }));
        QVERIFY(set.closePane(QStringLiteral("p2")));
        QCOMPARE(set.activeWorkspace().panes.size(), 2);
        QCOMPARE(set.activeWorkspace().focus, QStringLiteral("p3"));
        QCOMPARE(set.activeWorkspace().panes.at(0).size, 0.6);
        QCOMPARE(set.activeWorkspace().panes.at(1).size, 0.4);
    }

    void moveClampsAtTheEnds()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!c:x")), QStringLiteral("p3"));
        QVERIFY(!set.movePane(QStringLiteral("p1"), -1));
        QVERIFY(!set.movePane(QStringLiteral("p3"), 1));
        QVERIFY(set.movePane(QStringLiteral("p1"), 1));
        QCOMPARE(set.activeWorkspace().panes.at(0).id, QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().panes.at(1).id, QStringLiteral("p1"));
        QCOMPARE(set.activeWorkspace().panes.at(2).id, QStringLiteral("p3"));
        QVERIFY(set.movePane(QStringLiteral("p3"), -1));
        QCOMPARE(set.activeWorkspace().panes.at(0).id, QStringLiteral("p2"));
        QCOMPARE(set.activeWorkspace().panes.at(1).id, QStringLiteral("p3"));
        QCOMPARE(set.activeWorkspace().panes.at(2).id, QStringLiteral("p1"));
        QVERIFY(!set.movePane(QStringLiteral("missing"), 1));
    }

    void sizesClampAndRenormalise()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QVERIFY(set.setSizes({ 0.0, 3.0 }));
        QCOMPARE(set.activeWorkspace().panes.at(0).size, 0.15);
        QCOMPARE(set.activeWorkspace().panes.at(1).size, 0.85);
        QVERIFY(!set.setSizes({ 0.5 }));
        QVERIFY(!set.setSizes({ 0.5, std::nan("") }));
        QCOMPARE(set.activeWorkspace().panes.at(0).size, 0.15);

        QVERIFY(set.setSizes({ 0.15, 0.15 }));
        QCOMPARE(set.activeWorkspace().panes.at(0).size, 0.5);
        QCOMPARE(set.activeWorkspace().panes.at(1).size, 0.5);
    }

    void createRenameDuplicateRemoveActivate()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.create(QStringLiteral("  Ops\t ")), QStringLiteral("w2"));
        QCOMPARE(set.activeId(), QStringLiteral("w2"));
        QCOMPARE(set.workspaces().size(), 2);
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->name, QStringLiteral("Ops"));
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->panes.size(), 1);
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->panes.first().room,
                 QStringLiteral("!a:x"));

        QVERIFY(set.rename(QStringLiteral("w2"), QStringLiteral("  two\nlines  ")));
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->name,
                 QStringLiteral("twolines"));
        QVERIFY(set.rename(QStringLiteral("w2"), QString(70, QLatin1Char('a'))));
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->name.size(), 64);
        QVERIFY(set.rename(QStringLiteral("w2"), QString()));
        QCOMPARE(workspaceById(set, QStringLiteral("w2"))->name,
                 QStringLiteral("Workspace 1"));
        QVERIFY(!set.rename(QStringLiteral("w999"), QStringLiteral("x")));

        const QString w3 = set.create(QString());
        QCOMPARE(w3, QStringLiteral("w3"));
        QCOMPARE(workspaceById(set, w3)->name, QStringLiteral("Workspace 2"));

        const QString copy = set.duplicate(QStringLiteral("w1"));
        QCOMPARE(copy, QStringLiteral("w4"));
        QCOMPARE(set.activeId(), copy);
        QCOMPARE(workspaceById(set, copy)->name, QStringLiteral("Default copy"));
        QCOMPARE(workspaceById(set, copy)->panes.size(), 1);
        QCOMPARE(workspaceById(set, copy)->panes.first().id, QStringLiteral("p2"));
        QCOMPARE(workspaceById(set, copy)->panes.first().room, QStringLiteral("!a:x"));
        QCOMPARE(workspaceById(set, copy)->focus, QStringLiteral("p2"));

        while (set.workspaces().size() < WorkspaceSet::kMaxWorkspaces)
            QVERIFY(!set.create(QStringLiteral("x")).isEmpty());
        QCOMPARE(set.workspaces().size(), WorkspaceSet::kMaxWorkspaces);
        QVERIFY(set.create(QStringLiteral("extra")).isEmpty());
        QVERIFY(set.duplicate(QStringLiteral("w1")).isEmpty());
        QCOMPARE(set.workspaces().size(), WorkspaceSet::kMaxWorkspaces);

        const int activeIndex = set.activeIndex();
        const QString active = set.activeId();
        QVERIFY(set.remove(active));
        QCOMPARE(set.workspaces().size(), WorkspaceSet::kMaxWorkspaces - 1);
        QCOMPARE(set.activeId(),
                 set.workspaces()
                     .at(qMin(activeIndex, int(set.workspaces().size()) - 1))
                     .id);
        const QString stillActive = set.activeId();
        QVERIFY(set.remove(QStringLiteral("w1")));
        QCOMPARE(set.activeId(), stillActive);

        QVERIFY(set.activate(QStringLiteral("w2")));
        QCOMPARE(set.activeId(), QStringLiteral("w2"));
        QVERIFY(!set.activate(QStringLiteral("w999")));
        QCOMPARE(set.activeId(), QStringLiteral("w2"));

        WorkspaceSet pair = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(pair.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QCOMPARE(pair.activeWorkspace().focus, QStringLiteral("p2"));
        const QString pairCopy = pair.duplicate(QStringLiteral("w1"));
        QCOMPARE(pairCopy, QStringLiteral("w2"));
        const auto *copied = workspaceById(pair, pairCopy);
        QVERIFY(copied);
        QCOMPARE(copied->panes.size(), 2);
        QCOMPARE(copied->panes.at(0).id, QStringLiteral("p3"));
        QCOMPARE(copied->panes.at(1).id, QStringLiteral("p4"));
        QCOMPARE(copied->panes.at(0).room, QStringLiteral("!a:x"));
        QCOMPARE(copied->panes.at(1).room, QStringLiteral("!b:x"));
        QCOMPARE(copied->focus, QStringLiteral("p4"));

        WorkspaceSet single = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QVERIFY(!single.remove(QStringLiteral("w1")));
        QCOMPARE(single.workspaces().size(), 1);
    }

    void roundTripIsLossless()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QVERIFY(set.rename(QStringLiteral("w1"), QStringLiteral("Mine")));
        const QString ops = set.create(QStringLiteral("Ops"));
        QCOMPARE(ops, QStringLiteral("w2"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x"), QStringLiteral("$root")),
                 QStringLiteral("p2"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!c:x")), QStringLiteral("p3"));
        QVERIFY(set.setSizes({ 0.5, 0.3, 0.2 }));
        QVERIFY(set.setThreadPanel(QStringLiteral("p1"), QStringLiteral("$panel"), true));
        QVERIFY(set.movePane(QStringLiteral("p3"), -1));
        QVERIFY(set.setFocus(QStringLiteral("p2")));

        const QByteArray json = set.toJson();
        QVERIFY(!json.isEmpty());
        const auto loaded = WorkspaceSet::fromJson(json, QStringLiteral("!ignored:x"));
        QVERIFY(loaded.usable);
        QVERIFY(!loaded.newer);
        QVERIFY(!loaded.damaged);
        QCOMPARE(loaded.set, set);
        QCOMPARE(loaded.set.activeId(), set.activeId());
        QCOMPARE(loaded.set.workspaces().size(), 2);
    }

    void invalidRoomAndEventIdsAreDroppedIndividually()
    {
        const QJsonArray panes{
            paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"), {}, false, 0.4),
            paneJson(QStringLiteral("p2"), QStringLiteral("not-a-room"), {}, false, 0.3),
            paneJson(QStringLiteral("p3"), QStringLiteral("!b:x"), QStringLiteral("bad"), false, 0.3),
            paneJson(QStringLiteral("p4"), QStringLiteral("!c:x"), QStringLiteral("$ok"), false, 0.3),
        };
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"), panes,
                  QStringLiteral("p1")) } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        const auto &workspace = loaded.set.workspaces().first();
        QCOMPARE(workspace.panes.size(), 2);
        QCOMPARE(workspace.panes.at(0).id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.at(1).id, QStringLiteral("p4"));
        QCOMPARE(workspace.focus, QStringLiteral("p1"));
        double sum = 0.0;
        for (const auto &pane : workspace.panes)
            sum += pane.size;
        QVERIFY(std::abs(sum - 1.0) < 1e-9);
    }

    void domainlessRoomIdsOpenRetargetLoadAndRoundTrip()
    {
        const QString domainless =
            QStringLiteral("!Nhcu5BS-UMnFX7hBVfVSoXiD7OgH6iRT-xyIuqDnpYQ");
        const QString other =
            QStringLiteral("!8sQ1Ex3dBJbCgFm4eN0LkSUAtjbAEdZ8wVSA1dl1Ytk");
        QVERIFY(WorkspaceSet::validRoomId(domainless));
        QVERIFY(WorkspaceSet::validRoomId(QStringLiteral("!a:x")));
        QVERIFY(!WorkspaceSet::validRoomId(QStringLiteral("!")));
        QVERIFY(!WorkspaceSet::validRoomId(QStringLiteral("!")
                                           + QString(42, QLatin1Char('a'))));
        QVERIFY(!WorkspaceSet::validRoomId(QStringLiteral("!")
                                           + QString(44, QLatin1Char('a'))));
        QVERIFY(!WorkspaceSet::validRoomId(domainless + QLatin1Char(' ')));
        QVERIFY(!WorkspaceSet::validRoomId(QStringLiteral("!") + QChar(0x1f)
                                           + QString(42, QLatin1Char('a'))));

        WorkspaceSet set = WorkspaceSet::defaultFor(domainless);
        QCOMPARE(set.activeWorkspace().panes.first().room, domainless);

        set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(domainless), QStringLiteral("p2"));
        QCOMPARE(paneById(set.activeWorkspace(), QStringLiteral("p2"))->room,
                 domainless);
        QCOMPARE(set.retarget(QStringLiteral("p1"), other), QStringLiteral("p1"));
        QCOMPARE(paneById(set.activeWorkspace(), QStringLiteral("p1"))->room,
                 other);

        const auto loaded = WorkspaceSet::fromJson(set.toJson(), QStringLiteral("!ignored:x"));
        QVERIFY(loaded.usable);
        QCOMPARE(loaded.set, set);
        QCOMPARE(paneById(loaded.set.activeWorkspace(), QStringLiteral("p2"))->room,
                 domainless);
        QCOMPARE(paneById(loaded.set.activeWorkspace(), QStringLiteral("p1"))->room,
                 other);

        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"),
                  QJsonArray{ paneJson(QStringLiteral("p1"), domainless) },
                  QStringLiteral("p1")) } },
        };
        const auto fromDisk = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!ignored:x"));
        QVERIFY(fromDisk.usable);
        QCOMPARE(fromDisk.set.activeWorkspace().panes.first().room, domainless);
    }

    void compositeTimelineIdIsRejected()
    {
        const QString composite = QStringLiteral("$root") + QChar(0x1f);
        const QJsonArray first{ paneJson(QStringLiteral("p1"), QStringLiteral("!a:x")) };
        const QJsonArray second{ paneJson(QStringLiteral("p1"), QStringLiteral("!b:x")) };
        const QJsonArray third{ paneJson(QStringLiteral("p1"), QStringLiteral("!c:x"), composite) };
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w") + QChar(0x1f) + QStringLiteral("1") },
            { QStringLiteral("workspaces"),
              QJsonArray{
                  workspaceJson(QStringLiteral("w1"), QStringLiteral("One"), first,
                                QStringLiteral("p1")),
                  workspaceJson(QStringLiteral("w2"),
                                QStringLiteral("bad") + QChar(0x1f) + QStringLiteral("name"),
                                second, QStringLiteral("p1")),
                  workspaceJson(QStringLiteral("w3"), QStringLiteral("Three"), third,
                                QStringLiteral("p1")),
              } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        QCOMPARE(loaded.set.workspaces().size(), 2);
        QVERIFY(workspaceById(loaded.set, QStringLiteral("w2")) == nullptr);
        const auto *thirdWorkspace = workspaceById(loaded.set, QStringLiteral("w3"));
        QVERIFY(thirdWorkspace);
        QCOMPARE(thirdWorkspace->panes.size(), 1);
        QCOMPARE(thirdWorkspace->panes.first().room, QStringLiteral("!last:x"));
        QVERIFY(thirdWorkspace->panes.first().thread.isEmpty());
        QCOMPARE(loaded.set.activeId(), QStringLiteral("w1"));
    }

    void duplicateTargetsCollapse()
    {
        const QJsonArray panes{
            paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"), {}, false, 0.4),
            paneJson(QStringLiteral("p2"), QStringLiteral("!a:x"), {}, false, 0.4),
            paneJson(QStringLiteral("p3"), QStringLiteral("!b:x"), QStringLiteral("$r"), false, 0.4),
            paneJson(QStringLiteral("p4"), QStringLiteral("!b:x"), QStringLiteral("$r"), false, 0.4),
        };
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"), panes,
                  QStringLiteral("p2")) } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        const auto &workspace = loaded.set.workspaces().first();
        QCOMPARE(workspace.panes.size(), 2);
        QCOMPARE(workspace.panes.at(0).id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.at(1).id, QStringLiteral("p3"));
        QCOMPARE(workspace.focus, QStringLiteral("p1"));
    }

    void panelTargetDoesNotReserveTheRoomTarget()
    {
        const QJsonArray panes{
            paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"), QStringLiteral("$r"), false, 0.3),
            paneJson(QStringLiteral("p2"), QStringLiteral("!a:x"), QStringLiteral("$r"), true, 0.3),
            paneJson(QStringLiteral("p3"), QStringLiteral("!a:x"), {}, false, 0.4),
        };
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"), panes,
                  QStringLiteral("p3")) } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        const auto &workspace = loaded.set.workspaces().first();
        QCOMPARE(workspace.panes.size(), 2);
        QCOMPARE(workspace.panes.at(0).id, QStringLiteral("p1"));
        QCOMPARE(workspace.panes.at(0).thread, QStringLiteral("$r"));
        QVERIFY(!workspace.panes.at(0).threadPanel);
        QCOMPARE(workspace.panes.at(1).id, QStringLiteral("p3"));
        QVERIFY(workspace.panes.at(1).thread.isEmpty());
        QVERIFY(!workspace.panes.at(1).threadPanel);
        QCOMPARE(workspace.focus, QStringLiteral("p3"));
    }

    void threadPanelIsRefusedOnAnEmptyPane()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QString());
        const QByteArray before = set.toJson();
        QVERIFY(!set.setThreadPanel(QStringLiteral("p1"), QStringLiteral("$root"), true));
        QCOMPARE(set.toJson(), before);
        const auto loaded = WorkspaceSet::fromJson(before, QString());
        QVERIFY(loaded.usable);
        QCOMPARE(loaded.set, set);
    }

    void extremeFiniteWeightsNormalise()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.openInNewPane(QStringLiteral("!b:x")), QStringLiteral("p2"));
        QVERIFY(set.setSizes({ 1e308, 1e308 }));
        double sum = 0.0;
        for (const auto &pane : set.activeWorkspace().panes) {
            QVERIFY(std::isfinite(pane.size));
            QVERIFY(pane.size >= WorkspaceSet::kMinPaneSize);
            sum += pane.size;
        }
        QVERIFY(std::abs(sum - 1.0) < 1e-9);
        QCOMPARE(set.activeWorkspace().panes.at(0).size, 0.5);
        QCOMPARE(set.activeWorkspace().panes.at(1).size, 0.5);

        const QJsonArray panes{
            paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"), {}, false, 1e308),
            paneJson(QStringLiteral("p2"), QStringLiteral("!b:x"), {}, false, 1e308),
        };
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"), panes,
                  QStringLiteral("p1")) } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        sum = 0.0;
        for (const auto &pane : loaded.set.workspaces().first().panes) {
            QVERIFY(std::isfinite(pane.size));
            QVERIFY(pane.size >= WorkspaceSet::kMinPaneSize);
            sum += pane.size;
        }
        QVERIFY(std::abs(sum - 1.0) < 1e-9);
    }

    void unknownFieldsAreIgnored()
    {
        QJsonObject pane = paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"), {}, false, 0.7);
        pane.insert(QStringLiteral("junk"), true);
        QJsonObject workspace = workspaceJson(
            QStringLiteral("w1"), QStringLiteral("One"), QJsonArray{ pane },
            QStringLiteral("p1"));
        workspace.insert(QStringLiteral("junk"), 42);
        QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspace } },
            { QStringLiteral("junk"), QJsonObject{ { QStringLiteral("nested"), true } } },
        };
        const auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        const auto &loadedWorkspace = loaded.set.workspaces().first();
        QCOMPARE(loadedWorkspace.name, QStringLiteral("One"));
        QCOMPARE(loadedWorkspace.panes.size(), 1);
        QCOMPARE(loadedWorkspace.panes.first().room, QStringLiteral("!a:x"));
        QCOMPARE(loadedWorkspace.panes.first().size, 1.0);
    }

    void newerVersionIsUnusableAndFlaggedNewer()
    {
        for (const QByteArray &json :
             { QByteArray(R"({"v":2,"active":"w1","workspaces":[]})"),
               QByteArray(R"({"v":1.5,"active":"w1","workspaces":[]})") }) {
            const auto loaded = WorkspaceSet::fromJson(json, QStringLiteral("!a:x"));
            QVERIFY(!loaded.usable);
            QVERIFY(loaded.newer);
            QVERIFY(!loaded.damaged);
            QCOMPARE(loaded.set, WorkspaceSet::defaultFor(QStringLiteral("!a:x")));
        }
    }

    void garbageAndOversizeAreFlaggedDamaged()
    {
        for (const QByteArray &json :
             { QByteArray("{"), QByteArray("null"),
               QByteArray(R"({"v":0,"workspaces":[]})"),
               QByteArray(WorkspaceSet::kMaxJsonBytes + 1, 'x') }) {
            const auto loaded = WorkspaceSet::fromJson(json, QStringLiteral("!a:x"));
            QVERIFY(!loaded.usable);
            QVERIFY(!loaded.newer);
            QVERIFY(loaded.damaged);
            QCOMPARE(loaded.set, WorkspaceSet::defaultFor(QStringLiteral("!a:x")));
        }
    }

    void collapseKeepsOnlyTheFocusedPane()
    {
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"),
                  QJsonArray{
                      paneJson(QStringLiteral("p1"), QStringLiteral("!a:x"),
                               {}, false, 0.4),
                      paneJson(QStringLiteral("p2"), QStringLiteral("!b:x"),
                               QStringLiteral("$root:x"), true, 0.6),
                  },
                  QStringLiteral("p2")) } },
        };
        auto loaded = WorkspaceSet::fromJson(jsonOf(root), {});
        QVERIFY(loaded.usable);
        QVERIFY(loaded.set.collapseActiveToFocused());
        const auto workspace = loaded.set.activeWorkspace();
        QCOMPARE(workspace.panes.size(), 1);
        QCOMPARE(workspace.panes.first().id, QStringLiteral("p2"));
        QCOMPARE(workspace.panes.first().room, QStringLiteral("!b:x"));
        QCOMPARE(workspace.panes.first().thread, QStringLiteral("$root:x"));
        QVERIFY(workspace.panes.first().threadPanel);
        QVERIFY(qAbs(workspace.panes.first().size - 1.0) < 0.001);
        QCOMPARE(workspace.focus, QStringLiteral("p2"));
        QVERIFY(!loaded.set.collapseActiveToFocused());
    }

    void emptiedWorkspaceGetsAPane()
    {
        const QJsonObject root{
            { QStringLiteral("v"), 1 },
            { QStringLiteral("active"), QStringLiteral("w1") },
            { QStringLiteral("workspaces"), QJsonArray{ workspaceJson(
                  QStringLiteral("w1"), QStringLiteral("One"), QJsonArray(),
                  QStringLiteral("p1")) } },
        };
        auto loaded = WorkspaceSet::fromJson(jsonOf(root), QStringLiteral("!last:x"));
        QVERIFY(loaded.usable);
        auto workspace = loaded.set.workspaces().first();
        QCOMPARE(workspace.panes.size(), 1);
        QCOMPARE(workspace.panes.first().room, QStringLiteral("!last:x"));
        QCOMPARE(workspace.focus, workspace.panes.first().id);

        loaded = WorkspaceSet::fromJson(jsonOf(root), QString());
        QVERIFY(loaded.usable);
        workspace = loaded.set.workspaces().first();
        QCOMPARE(workspace.panes.size(), 1);
        QVERIFY(workspace.panes.first().room.isEmpty());
    }

    void paneIdForTargetMatchesRoomAndThreadTargets()
    {
        WorkspaceSet set = WorkspaceSet::defaultFor(QStringLiteral("!a:x"));
        QCOMPARE(set.paneIdForTarget(QStringLiteral("!a:x")),
                 QStringLiteral("p1"));
        QVERIFY(set.paneIdForTarget(QStringLiteral("!b:x")).isEmpty());
        QVERIFY(set.paneIdForTarget(QStringLiteral("!a:x"),
                                    QStringLiteral("$root")).isEmpty());
        QVERIFY(set.paneIdForTarget(QStringLiteral("not-a-room")).isEmpty());
        QVERIFY(set.paneIdForTarget(QStringLiteral("!a:x"),
                                    QStringLiteral("bad")).isEmpty());

        QCOMPARE(set.openInNewPane(QStringLiteral("!a:x"),
                                   QStringLiteral("$root")),
                 QStringLiteral("p2"));
        QCOMPARE(set.paneIdForTarget(QStringLiteral("!a:x")),
                 QStringLiteral("p1"));
        QCOMPARE(set.paneIdForTarget(QStringLiteral("!a:x"),
                                     QStringLiteral("$root")),
                 QStringLiteral("p2"));

        QVERIFY(set.setThreadPanel(QStringLiteral("p1"),
                                   QStringLiteral("$panel"), true));
        QCOMPARE(set.paneIdForTarget(QStringLiteral("!a:x")),
                 QStringLiteral("p1"));
        QCOMPARE(set.paneIdForTarget(QStringLiteral("!a:x"),
                                     QStringLiteral("$panel")),
                 QStringLiteral("p1"));
    }
};

QTEST_GUILESS_MAIN(WorkspaceSetTest)
#include "WorkspaceSetTest.moc"
