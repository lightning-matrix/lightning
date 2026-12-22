#include <QFile>
#include <QRegularExpression>
#include <QtTest>

namespace {
QString readQml(const QString &name)
{
    QFile f(QStringLiteral(QML_DIR "/") + name);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll())
                                       : QString();
}

const QStringList kPaneLocalFiles{
    QStringLiteral("TimelinePane.qml"),
    QStringLiteral("MessageComposerBar.qml"),
    QStringLiteral("ComposerThreadMenu.qml"),
    QStringLiteral("ThreadPanel.qml"),
    QStringLiteral("MessageDelegate.qml"),
    QStringLiteral("ContextView.qml"),
    QStringLiteral("AttachmentReviewDialogs.qml"),
    QStringLiteral("SendLaterDialog.qml"),
    QStringLiteral("CreatePollDialog.qml"),
    QStringLiteral("VoicePlayerLogic.qml"),
    QStringLiteral("MemberProfilePopover.qml"),
    QStringLiteral("RemoveRecentMessagesDialog.qml"),
    QStringLiteral("ImageViewerOverlay.qml"),
};
}

class PaneLocalQmlContractTest : public QObject
{
    Q_OBJECT
private slots:
    void paneLocalFilesUseNoAppWideRoomAliases()
    {
        const QRegularExpression alias(QStringLiteral(
            "\\bapp\\.(currentRoomId|timeline|timelineView|composer|richComposer"
            "|mentionSuggestions|pagination|readReceipts|timelineScroll"
            "|threadScroll|thread|pinned|openRoomPermissions)\\b"));
        const QRegularExpression paneDefault(QStringLiteral(
            "^\\s*property\\s+\\S+\\s+pane\\s*:"));
        const QRegularExpression wrongRoomProperty(QStringLiteral(
            "\\bpane\\.currentRoomId\\b"));
        int scanned = 0;
        for (const QString &name : kPaneLocalFiles) {
            const QString src = readQml(name);
            QVERIFY2(!src.isEmpty(), qPrintable(name + QStringLiteral(" is gone")));
            ++scanned;
            const bool allowVar = name == QLatin1String("VoicePlayerLogic.qml");
            const QString paneDefaultLine = allowVar
                ? QStringLiteral("property var pane: app.focusedPane")
                : QStringLiteral("property ConversationPane pane: app.focusedPane");
            QVERIFY2(src.contains(paneDefaultLine),
                     qPrintable(name + QStringLiteral(" has no pane property")));
            QVERIFY2(!wrongRoomProperty.match(src).hasMatch(),
                     qPrintable(name + QStringLiteral(
                         " reads pane.currentRoomId instead of pane.roomId")));
            const auto lines = src.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i) {
                const QString &line = lines.at(i);
                if (paneDefault.match(line).hasMatch())
                    continue;
                const auto match = alias.match(line);
                QVERIFY2(!match.hasMatch(),
                         qPrintable(QStringLiteral("%1:%2 reads app.%3")
                                        .arg(name)
                                        .arg(i + 1)
                                        .arg(match.captured(1))));
            }
        }
        QCOMPARE(scanned, int(kPaneLocalFiles.size()));
    }

    void paneThreadActionsStayInThePane()
    {
        for (const char *name : { "TimelinePane.qml", "MessageDelegate.qml",
                                  "ThreadPanel.qml" }) {
            const QString src = readQml(QLatin1String(name));
            QVERIFY2(!src.isEmpty(), name);
            QVERIFY2(!src.contains(QStringLiteral("app.showThread(")),
                     qPrintable(QLatin1String(name)
                                + QStringLiteral(" routes a thread through the shell")));
            QVERIFY2(src.contains(QStringLiteral("pane.thread.openThread(")),
                     qPrintable(QLatin1String(name)
                                + QStringLiteral(" has no pane-local thread open")));
        }
    }

    void paneDialogsCaptureTheirOpener()
    {
        const QString later = readQml(QStringLiteral("SendLaterDialog.qml"));
        QVERIFY(later.contains(QStringLiteral("openerPane")));
        QVERIFY(later.contains(QStringLiteral("openedRoomId")));
        QVERIFY(later.contains(QStringLiteral("openedAccountId")));
        QVERIFY(later.contains(QStringLiteral("targetStillOpen()")));
        const QString poll = readQml(QStringLiteral("CreatePollDialog.qml"));
        QVERIFY(poll.contains(QStringLiteral("targetAtOpen")));
        QVERIFY(poll.contains(QStringLiteral("openedRoomId")));
        QVERIFY(poll.contains(QStringLiteral("targetStillOpen()")));
        const QString review = readQml(
            QStringLiteral("AttachmentReviewDialogs.qml"));
        QVERIFY(review.contains(QStringLiteral("reviewPane")));
        QVERIFY(review.contains(QStringLiteral("reviewRoomId")));
        QVERIFY(review.contains(QStringLiteral("reviewAccountId")));
    }

    void timelinePanePassesItsPaneToEveryChild()
    {
        const QString src = readQml("TimelinePane.qml");
        QVERIFY(!src.isEmpty());
        const auto hasPane = [&src](const QString &child) {
            QRegularExpression re(child + QStringLiteral(
                "\\s*\\{[^{}]*\\bpane\\s*:"));
            re.setPatternOptions(QRegularExpression::DotMatchesEverythingOption);
            return re.match(src).hasMatch();
        };
        QVERIFY2(hasPane(QStringLiteral("MessageComposerBar")),
                 "TimelinePane does not pass pane to MessageComposerBar");
        QVERIFY2(hasPane(QStringLiteral("ThreadPanel")),
                 "TimelinePane does not pass pane to ThreadPanel");
        QVERIFY2(hasPane(QStringLiteral("ContextView")),
                 "TimelinePane does not pass pane to ContextView");
        QVERIFY2(hasPane(QStringLiteral("delegate:\\s*MessageDelegate")),
                 "TimelinePane does not pass pane to its row delegate");
    }
};

QTEST_GUILESS_MAIN(PaneLocalQmlContractTest)
#include "PaneLocalQmlContractTest.moc"
