
#include <QtTest/QtTest>

#include <QFile>

class AboutLogUiContractTest : public QObject
{
    Q_OBJECT

    static QString read(const QString &name)
    {
        QFile file(QStringLiteral(QML_DIR "/") + name);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(file.readAll());
    }

private Q_SLOTS:
    void logCardFollowsTheLogWhileOpen()
    {
        const QString q = read(QStringLiteral("LogExportCard.qml"));
        QVERIFY(!q.isEmpty());
        QVERIFY(q.contains(QStringLiteral("logExportRefreshTimer")));
        QVERIFY(q.contains(QStringLiteral("repeat: true")));
        QVERIFY(q.contains(QStringLiteral("interval: 30000")));
        QVERIFY(q.contains(QStringLiteral("preview.preparing")));
        QVERIFY(q.contains(QStringLiteral("root.statusText = \"\"\n            refresh()")));
    }

    void deletingLogsNeedsConfirmation()
    {
        const QString q = read(QStringLiteral("LogExportCard.qml"));
        QVERIFY(q.contains(QStringLiteral("logExportDeleteConfirm")));
        QVERIFY(q.contains(QStringLiteral("onClicked: logDeleteConfirm.open()")));
        const int btn = q.indexOf(QStringLiteral("objectName: \"logExportDelete\""));
        const int dlg = q.indexOf(QStringLiteral("id: logDeleteConfirm"));
        QVERIFY(btn >= 0 && dlg > btn);
        QVERIFY(!q.mid(btn, dlg - btn).contains(QStringLiteral("deleteSavedLogs")));
    }

    void bundleFilesAreReviewableBeforeExport()
    {
        const QString q = read(QStringLiteral("LogExportCard.qml"));
        QVERIFY(q.contains(QStringLiteral("logExportReviewButton")));
        QVERIFY(q.contains(QStringLiteral("logExportReviewDialog")));
        QVERIFY(q.contains(QStringLiteral("previewEntry")));
        QVERIFY(q.contains(QStringLiteral("Nothing is sent or shared")));
        const int button = q.indexOf(QStringLiteral("objectName: \"logExportReviewButton\""));
        const int dialog = q.indexOf(QStringLiteral("id: reviewDialog"));
        QVERIFY(button >= 0 && dialog > button);
        QVERIFY(!q.mid(button, dialog - button).contains(QStringLiteral("exportTo")));
    }

    void featureTipsNeverTakeComposerFocus()
    {
        const QString q = read(QStringLiteral("LogExportCard.qml"));
        const int start = q.indexOf(QStringLiteral("objectName: \"logExportFeatureTip\""));
        const int end = q.indexOf(QStringLiteral("SettingsCard {"), start);
        QVERIFY(start >= 0 && end > start);
        const QString tip = q.mid(start, end - start);
        QVERIFY(!tip.contains(QStringLiteral("forceActiveFocus")));
        QVERIFY(!tip.contains(QStringLiteral("activeFocusOnTab")));

        const QString guide = read(QStringLiteral("AboutToolsSection.qml"));
        QVERIFY(guide.contains(QStringLiteral("featureGuideCard")));
        QVERIFY(guide.contains(QStringLiteral("featureGuideSearch")));
        QVERIFY(guide.contains(QStringLiteral("featureGuideReset")));
        QVERIFY(guide.contains(QStringLiteral("root.about.featureTips")));
    }

    void dismissedFailureIsExplained()
    {
        const QString q = read(QStringLiteral("UpdatesSettingsSection.qml"));
        QVERIFY(q.contains(QStringLiteral("updateFailureDismissedNote")));
    }

    void resetDialogManagesFocus()
    {
        const QString q = read(QStringLiteral("AboutToolsSection.qml"));
        QVERIFY(q.contains(QStringLiteral("ConfirmDialog {\n        id: resetCacheConfirm")));
        QVERIFY(read(QStringLiteral("ConfirmDialog.qml")).contains(
            QStringLiteral("onOpened: cancelButton.forceActiveFocus(Qt.TabFocusReason)")));
        QVERIFY(q.contains(QStringLiteral("resetOpener.forceActiveFocus(Qt.TabFocusReason)")));
    }

    void versionValuesAreBidiIsolated()
    {
        const QString q = read(QStringLiteral("AboutToolsSection.qml"));
        QVERIFY(q.contains(QStringLiteral("function isolateValues")));
        QVERIFY(q.contains(QStringLiteral("root.isolateValues(root.about.versionSummary)")));
        QVERIFY(q.contains(QStringLiteral("\\u2066")));
        QVERIFY(q.contains(QStringLiteral("\\u2069")));
    }
};

QTEST_APPLESS_MAIN(AboutLogUiContractTest)
#include "AboutLogUiContractTest.moc"
