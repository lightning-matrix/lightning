
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"

#include <QKeyEvent>
#include <QKeySequence>
#include <QList>
#include <QPair>
#include <QSet>
#include <QSettings>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QVector>
#include <QtTest>

namespace {

QHash<QString, QString> resolvedById(const ShortcutRegistry &registry)
{
    QHash<QString, QString> out;
    for (int row = 0; row < registry.rowCount(); ++row) {
        const QModelIndex idx = registry.index(row);
        out.insert(registry.data(idx, ShortcutRegistry::IdRole).toString(),
                   registry.data(idx, ShortcutRegistry::CurrentSequenceRole)
                       .toString());
    }
    return out;
}

QString roleFor(const ShortcutRegistry &registry, const QString &actionId,
                int role)
{
    for (int row = 0; row < registry.rowCount(); ++row) {
        const QModelIndex idx = registry.index(row);
        if (registry.data(idx, ShortcutRegistry::IdRole).toString() == actionId)
            return registry.data(idx, role).toString();
    }
    return QStringLiteral("<no such action>");
}

bool paletteOnly(const QString &id)
{
    if (id.startsWith(QStringLiteral("replies.")))
        return true;
    static const QStringList ids = {
        QStringLiteral("nav.threadsActivity"),
        QStringLiteral("view.toggleLayoutPreset"),
        QStringLiteral("thread.togglePlacement"),
        QStringLiteral("thread.openRootInRoom"),
        QStringLiteral("thread.close"),
        QStringLiteral("composer.toggleHeight"),
        QStringLiteral("timeline.jumpToLatestAndCompose"),
        QStringLiteral("call.toggleCamera"),
        QStringLiteral("pane.close"),
        QStringLiteral("pane.openInNew"),
    };
    return ids.contains(id);
}

bool allowsUnboundDefault(const QString &id, int context)
{
    return context == ShortcutRegistry::SettingsContext || paletteOnly(id)
           || id == QStringLiteral("dialog.activate")
           || id == QStringLiteral("dialog.submit");
}

bool saveTestAccount(SettingsManager &settings, const QString &userId)
{
    return settings.saveSession(QStringLiteral("https://example.invalid"), userId,
                                QStringLiteral("DEV"), QString());
}
}

class ShortcutRegistryTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void readerModeIsRegisteredWithItsDefault()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("timeline.readerMode");
        QCOMPARE(registry.defaultSequenceFor(id), QStringLiteral("Ctrl+Alt+R"));
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+R"));
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::GlobalContext)));
        QCOMPARE(registry.conflictCount(), 0);
        QCOMPARE(registry.setBinding(id, QStringLiteral("Ctrl+Alt+Shift+R")),
                 QString());
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+Shift+R"));
    }

    void roomListCompactIsRegisteredAndRebindable()
    {
        SettingsManager settings;
        const QString id = QStringLiteral("shell.toggleRoomListCompact");
        {
            ShortcutRegistry registry(&settings);
            QCOMPARE(registry.defaultSequenceFor(id), QStringLiteral("Ctrl+Alt+B"));
            QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+B"));
            QCOMPARE(roleFor(registry, id, ShortcutRegistry::CategoryRole),
                     roleFor(registry, QStringLiteral("shell.toggleRoomList"),
                             ShortcutRegistry::CategoryRole));
            QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                     QString::number(int(ShortcutRegistry::GlobalContext)));
            QCOMPARE(registry.conflictCount(), 0);
            const int revision = registry.bindingRevision();
            QCOMPARE(registry.setBinding(id, QStringLiteral("Ctrl+Alt+Shift+B")), QString());
            QVERIFY(registry.bindingRevision() > revision);
            QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+Shift+B"));
            QVERIFY(!registry.validationError(QStringLiteral("app.quit"),
                                               QStringLiteral("Ctrl+Alt+Shift+B")).isEmpty());
        }
        ShortcutRegistry reopened(&settings);
        QCOMPARE(reopened.sequenceFor(id), QStringLiteral("Ctrl+Alt+Shift+B"));
        QCOMPARE(reopened.resetToDefault(id), QString());
        QCOMPARE(reopened.sequenceFor(id), QStringLiteral("Ctrl+Alt+B"));
        QCOMPARE(reopened.sequenceFor(QStringLiteral("shell.toggleRoomList")),
                 QStringLiteral("Ctrl+B"));
    }

    void streamInfoCanBeRebound()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("call.toggleStreamInfo");
        QCOMPARE(registry.defaultSequenceFor(id), QStringLiteral("Ctrl+Shift+F9"));
        QVERIFY(!roleFor(registry, id, ShortcutRegistry::DescriptionRole).isEmpty());
        QCOMPARE(registry.validationError(id, QStringLiteral("Ctrl+Shift+F9")), QString());
        QCOMPARE(registry.setBinding(id, QStringLiteral("Ctrl+F11")), QString());
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+F11"));
        QCOMPARE(registry.setBinding(QStringLiteral("nav.activityCenter"),
                                     QStringLiteral("Ctrl+F12")), QString());
        QVERIFY(!registry.validationError(id, QStringLiteral("Ctrl+F12")).isEmpty());
        registry.resetToDefault(QStringLiteral("nav.activityCenter"));
        registry.resetToDefault(id);
    }

    void newNavigationActionsRefuseConflictsAndReservedKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QStringList ids = {
            QStringLiteral("nav.threadsActivity"),
            QStringLiteral("view.toggleLayoutPreset"),
            QStringLiteral("thread.togglePlacement"),
            QStringLiteral("thread.openRootInRoom"),
            QStringLiteral("composer.toggleHeight")
        };
        for (const QString &id : ids) {
            QVERIFY2(roleFor(registry, id, ShortcutRegistry::DescriptionRole)
                         != QStringLiteral("<no such action>"), qPrintable(id));
            QVERIFY(!registry.validationError(id, QStringLiteral("Esc")).isEmpty());
        }
        QCOMPARE(registry.setBinding(QStringLiteral("nav.threadsActivity"),
                                     QStringLiteral("Ctrl+Shift+F8")), QString());
        QVERIFY(!registry.validationError(QStringLiteral("view.toggleLayoutPreset"),
                                           QStringLiteral("Ctrl+Shift+F8")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("composer.toggleHeight"),
                                           QStringLiteral("Ctrl+Alt+Shift+D")).isEmpty());
        QCOMPARE(registry.sequenceFor(QStringLiteral("view.toggleLayoutPreset")),
                 QString());
    }

    void closeThreadAcceptsCopyOnlyWhereTheMenuCannotBeOpen()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("thread.close");
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::DescriptionRole),
                 QStringLiteral("Close the thread"));
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::CategoryRole),
                 roleFor(registry, QStringLiteral("thread.openRootInRoom"),
                         ShortcutRegistry::CategoryRole));
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::GlobalContext)));
        QCOMPARE(registry.defaultSequenceFor(id), QString());
        QCOMPARE(registry.sequenceFor(id), QString());
        QVERIFY(!registry.validationError(id, QStringLiteral("Esc")).isEmpty());
        QVERIFY(registry.isReserved(QStringLiteral("Esc")));

        // The menu owns Ctrl+C only while its popup is open, which blocks a
        // window shortcut: the thread may take the same key.
        QCOMPARE(registry.setBinding(id, QStringLiteral("Ctrl+C")), QString());
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+C"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.copyText")),
                 QStringLiteral("Ctrl+C"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.copyMessageText")),
                 QStringLiteral("Ctrl+C"));
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY2(roleFor(registry, id, ShortcutRegistry::OverlapNoteRole)
                     .contains(QStringLiteral("menu is open")),
                 qPrintable(roleFor(registry, id,
                                    ShortcutRegistry::OverlapNoteRole)));

        // A message-menu action may not take it from the menu's own Copy.
        const QString refused = registry.setBinding(QStringLiteral("menu.reply"),
                                                    QStringLiteral("Ctrl+C"));
        QVERIFY2(refused.contains(QStringLiteral("already used for")), qPrintable(refused));
        QVERIFY2(refused.contains(QStringLiteral("Ctrl+C")), qPrintable(refused));
        QVERIFY2(refused.contains(QStringLiteral("Copy accelerator")), qPrintable(refused));
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.reply")), QStringLiteral("R"));

        // Another Global action still treats Ctrl+C as the hard-reserved key.
        QVERIFY(!registry.setBinding(QStringLiteral("nav.savedMessages"),
                                     QStringLiteral("Ctrl+C")).isEmpty());
        QVERIFY(registry.isReserved(QStringLiteral("Ctrl+C")));
    }

    void dialogBindingsAreScopedAndHaveNoFalseCopyConflict()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.dialogActionForKey(Qt::Key_K, Qt::ControlModifier),
                 QStringLiteral("dialog.previousItem"));
        QCOMPARE(registry.dialogActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("dialog.nextItem"));
        QCOMPARE(registry.dialogActionForKey(Qt::Key_C, Qt::ControlModifier),
                 QStringLiteral("dialog.close"));
        QVERIFY(registry.dialogActionForKey(Qt::Key_C, Qt::ControlModifier, true).isEmpty());
        QVERIFY(roleFor(registry, QStringLiteral("dialog.close"),
                        ShortcutRegistry::ConflictsWithRole).isEmpty());
        QCOMPARE(registry.conflictCount(), 0);
        QCOMPARE(registry.validationError(QStringLiteral("dialog.close"),
                                          QStringLiteral("Ctrl+C")), QString());
        QVERIFY(!registry.validationError(QStringLiteral("app.quit"),
                                           QStringLiteral("Ctrl+C")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("dialog.nextItem"),
                                           QStringLiteral("Ctrl+C")).isEmpty());
        QCOMPARE(registry.setBinding(QStringLiteral("dialog.nextItem"),
                                     QStringLiteral("Ctrl+U")), QString());
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(!registry.validationError(QStringLiteral("dialog.previousItem"),
                                           QStringLiteral("Ctrl+U")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("dialog.nextItem"),
                                           QStringLiteral("J")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("dialog.nextItem"),
                                           QStringLiteral("Ctrl+X, Ctrl+Y")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("dialog.close"),
                                           QStringLiteral("Esc")).isEmpty());
    }

    void dialogActionsHaveScopedDefaultsAndPersistOverrides()
    {
        SettingsManager settings;
        const QString activate = QStringLiteral("dialog.activate");
        const QString focus = QStringLiteral("dialog.focusInput");
        const QString submit = QStringLiteral("dialog.submit");
        {
            ShortcutRegistry registry(&settings);
            const auto context = QString::number(int(ShortcutRegistry::DialogContext));
            QCOMPARE(roleFor(registry, activate, ShortcutRegistry::ContextRole), context);
            QCOMPARE(roleFor(registry, focus, ShortcutRegistry::ContextRole), context);
            QCOMPARE(roleFor(registry, submit, ShortcutRegistry::ContextRole), context);
            QVERIFY(registry.defaultSequenceFor(activate).isEmpty());
            QVERIFY(registry.defaultSequenceFor(submit).isEmpty());
            QCOMPARE(registry.defaultSequenceFor(focus), QStringLiteral("Ctrl+L"));
            QCOMPARE(registry.dialogActionForKey(Qt::Key_L, Qt::ControlModifier), focus);
            QCOMPARE(registry.sequenceFor(QStringLiteral("composer.focus")), QStringLiteral("Ctrl+L"));
            QVERIFY(!registry.validationError(focus, QStringLiteral("J")).isEmpty());
            QVERIFY(!registry.validationError(submit, QStringLiteral("Return")).isEmpty());
            QCOMPARE(registry.setBinding(activate, QStringLiteral("Alt+Return")), QString());
            QCOMPARE(registry.setBinding(focus, QStringLiteral("Alt+F")), QString());
            QCOMPARE(registry.setBinding(submit, QStringLiteral("Ctrl+Return")), QString());
            QVERIFY(!registry.validationError(submit, QStringLiteral("Alt+Return")).isEmpty());
        }
        ShortcutRegistry reopened(&settings);
        QCOMPARE(reopened.dialogActionForKey(Qt::Key_Return, Qt::AltModifier), activate);
        QCOMPARE(reopened.dialogActionForKey(Qt::Key_F, Qt::AltModifier), focus);
        QCOMPARE(reopened.dialogActionForKey(Qt::Key_Return, Qt::ControlModifier), submit);
        QVERIFY(reopened.dialogActionForKey(Qt::Key_F, Qt::AltModifier, true).isEmpty());
        QVERIFY(reopened.settingsActionForKey(Qt::Key_Return, Qt::AltModifier).isEmpty());
        QVERIFY(reopened.settingsActionForKey(Qt::Key_Return, Qt::ControlModifier).isEmpty());
        QCOMPARE(reopened.settingsActionForKey(Qt::Key_F, Qt::AltModifier), focus);
        QCOMPARE(reopened.repliesPopupActionForKey(Qt::Key_Return, Qt::AltModifier), activate);
        QVERIFY(reopened.repliesPopupActionForKey(Qt::Key_Return, Qt::ControlModifier).isEmpty());
        QVERIFY(reopened.repliesPopupActionForKey(Qt::Key_F, Qt::AltModifier).isEmpty());
    }

    void dialogShortcutsHaveDistinctLabelsAndHelp()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.previousItem")),
                 QStringLiteral("Select previous item"));
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.nextItem")),
                 QStringLiteral("Select next item"));
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.activate")),
                 QStringLiteral("Activate selected item"));
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.submit")),
                 QStringLiteral("Submit primary action"));
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.focusInput")),
                 QStringLiteral("Focus text field"));
        QCOMPARE(registry.descriptionFor(QStringLiteral("dialog.close")),
                 QStringLiteral("Dismiss current dialog, popup or menu"));
        for (const auto *id : {"dialog.previousItem", "dialog.nextItem", "dialog.focusInput", "dialog.close"}) {
            const QString help = roleFor(registry, QString::fromLatin1(id), ShortcutRegistry::ShadowNoteRole);
            QVERIFY(!help.isEmpty());
            QVERIFY(!help.contains(QStringLiteral("In dialogs")));
        }
        QCOMPARE(roleFor(registry, QStringLiteral("dialog.activate"), ShortcutRegistry::ShadowNoteRole),
                 QStringLiteral("An optional alternative to Enter. Acts on the highlighted item or focused button. "
                                "Enter may do something different depending on where focus is."));
        QCOMPARE(roleFor(registry, QStringLiteral("dialog.focusInput"), ShortcutRegistry::ShadowNoteRole),
                 QStringLiteral("Focuses the search or input field without changing its text or moving the caret."));
        QCOMPARE(roleFor(registry, QStringLiteral("dialog.submit"), ShortcutRegistry::ShadowNoteRole),
                 QStringLiteral("Run the primary action without moving focus. "
                                "Required choices and confirmations still apply.\n"
                                "With Delete/Remove confirmation open, Submit confirms even when Cancel has focus."));
    }

    void repliesPopupInheritsDialogKeysUntilOverridden()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.repliesPopupActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("replies.nextItem"));
        QCOMPARE(registry.setBinding(QStringLiteral("replies.nextItem"),
                                     QStringLiteral("J")), QString());
        QVERIFY(registry.repliesPopupActionForKey(Qt::Key_J, Qt::ControlModifier).isEmpty());
        QCOMPARE(registry.repliesPopupActionForKey(Qt::Key_J, Qt::NoModifier),
                 QStringLiteral("replies.nextItem"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_J, Qt::NoModifier),
                 QStringLiteral("timeline.newerMessage"));
        QCOMPARE(registry.dialogActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("dialog.nextItem"));
        QCOMPARE(registry.setBinding(QStringLiteral("replies.close"),
                                     QStringLiteral("X")), QString());
        const QString error = registry.setBinding(QStringLiteral("replies.close"),
                                                  QStringLiteral("J"));
        QVERIFY2(error.contains(QStringLiteral("Select the next reply")), qPrintable(error));
        QCOMPARE(registry.repliesPopupActionForKey(Qt::Key_X, Qt::NoModifier),
                 QStringLiteral("replies.close"));
    }

    void dialogRebindingsPersistAndLeaveOtherContextsAlone()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("dialog.nextItem"),
                                     QStringLiteral("Ctrl+N")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("dialog.close"),
                                     QStringLiteral("Alt+L")), QString());
        ShortcutRegistry restored(&settings);
        QVERIFY(restored.dialogActionForKey(Qt::Key_J, Qt::ControlModifier).isEmpty());
        QCOMPARE(restored.dialogActionForKey(Qt::Key_N, Qt::ControlModifier),
                 QStringLiteral("dialog.nextItem"));
        QCOMPARE(restored.dialogActionForKey(Qt::Key_L, Qt::AltModifier, false),
                 QStringLiteral("dialog.close"));
        QVERIFY(restored.editorActionForKey(Qt::Key_N, Qt::ControlModifier).isEmpty());
        QCOMPARE(restored.messageSelectionActionForKey(Qt::Key_K, Qt::NoModifier),
                 QStringLiteral("timeline.olderMessage"));
        QCOMPARE(restored.sequenceFor(QStringLiteral("nav.quickSwitcher")),
                 QStringLiteral("Ctrl+K"));
    }

    void messageSelectionDefaultsAndLookupAreSeparateFromComposerPaging()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.selectLatestMessage")),
                 QStringLiteral("Ctrl+Shift+Space"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.resumeMessageSelection")),
                 QStringLiteral("Ctrl+Shift+W"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_K, Qt::NoModifier),
                 QStringLiteral("timeline.olderMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_J, Qt::NoModifier),
                 QStringLiteral("timeline.newerMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_U, Qt::NoModifier),
                 QStringLiteral("timeline.halfPageUp"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_D, Qt::NoModifier),
                 QStringLiteral("timeline.halfPageDown"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_R, Qt::NoModifier),
                 QStringLiteral("timeline.reply"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_T, Qt::NoModifier),
                 QStringLiteral("timeline.replyInThread"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_G, Qt::NoModifier),
                 QStringLiteral("timeline.showReplies"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_E, Qt::NoModifier),
                 QStringLiteral("timeline.editMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_A, Qt::NoModifier),
                 QStringLiteral("timeline.reactToMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_P, Qt::NoModifier),
                 QStringLiteral("timeline.pinMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_F, Qt::NoModifier),
                 QStringLiteral("timeline.forwardMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_Delete, Qt::NoModifier),
                 QStringLiteral("timeline.deleteMessage"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_C, Qt::NoModifier),
                 QStringLiteral("timeline.copyMessageLink"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_C, Qt::ControlModifier),
                 QStringLiteral("timeline.copyMessageText"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_V, Qt::NoModifier),
                 QStringLiteral("timeline.viewMessageSource"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_K, Qt::ShiftModifier),
                 QStringLiteral("timeline.extendSelectionOlder"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_J, Qt::ShiftModifier),
                 QStringLiteral("timeline.extendSelectionNewer"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_C, Qt::ShiftModifier),
                 QStringLiteral("timeline.copyMessages"));
        QVERIFY(registry.timelineActionForKey(Qt::Key_K, Qt::NoModifier).isEmpty());
        QCOMPARE(registry.timelineActionForKey(Qt::Key_PageUp, Qt::NoModifier),
                 QStringLiteral("timeline.pageUp"));
        QVERIFY(registry.messageSelectionActionForKey(Qt::Key_PageUp, Qt::NoModifier).isEmpty());
        QCOMPARE(registry.conflictCount(), 0);
    }

    void jumpToRepliedMessageCanBeReboundButNotToAConflictingKey()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("timeline.jumpToRepliedMessage");
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("O"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_O, Qt::NoModifier), id);
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.reply"),
                                     QStringLiteral("Y")), QString());
        const QString error = registry.setBinding(id, QStringLiteral("Y"));
        QVERIFY2(error.contains(QStringLiteral("Reply to the selected message")),
                 qPrintable(error));
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("O"));
        QCOMPARE(registry.setBinding(id, QStringLiteral("B")), QString());
        QVERIFY(registry.messageSelectionActionForKey(Qt::Key_O, Qt::NoModifier).isEmpty());
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_B, Qt::NoModifier), id);
        QVERIFY(registry.editorActionForKey(Qt::Key_B, Qt::NoModifier).isEmpty());
    }

    void timelineCopyFormatsAreAdjacentInSettings()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QStringList ids;
        for (int row = 0; row < registry.rowCount(); ++row)
            ids.append(registry.data(registry.index(row), ShortcutRegistry::IdRole).toString());
        const int bodies = ids.indexOf(QStringLiteral("timeline.copyMessageText"));
        QVERIFY(bodies >= 0);
        QCOMPARE(ids.value(bodies + 1), QStringLiteral("timeline.copyMessages"));
    }

    void noSelectionDefaultTakesAKeyAnotherContextHolds()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QHash<QString, QStringList> bySequence;
        QStringList selection;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const QString seq =
                registry.data(idx, ShortcutRegistry::CurrentSequenceRole).toString();
            const QString id = registry.data(idx, ShortcutRegistry::IdRole).toString();
            const int ctx = registry.data(idx, ShortcutRegistry::ContextRole).toInt();
            if (ctx == ShortcutRegistry::DialogContext
                || ctx == ShortcutRegistry::MessageMenuContext)
                continue;
            bySequence[seq].append(id);
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                == ShortcutRegistry::MessageSelectionContext)
                selection.append(id);
        }
        QCOMPARE(selection.size(), 23);
        for (const QString &id : selection) {
            const QString seq = registry.sequenceFor(id);
            if (id == QStringLiteral("timeline.focusComposerFromSelection"))
                QCOMPARE(bySequence.value(seq).size(), 3);
            else
                QCOMPARE(bySequence.value(seq).size(), 1);
            if (id == QStringLiteral("thread.targetSelectedMessage"))
                QCOMPARE(seq, QStringLiteral("Ctrl+Shift+T"));
            else if (id != QStringLiteral("timeline.copyMessageText")
                     && !seq.startsWith(QStringLiteral("Shift+")))
                QVERIFY2(!seq.contains(QLatin1Char('+')), qPrintable(id + QStringLiteral(" ") + seq));
            const QString shadow = roleFor(registry, id, ShortcutRegistry::ShadowNoteRole);
            if (id == QStringLiteral("timeline.copyMessageText"))
                QVERIFY(!shadow.isEmpty());
            else
                QVERIFY(shadow.isEmpty());
        }
        const QString resume =
            registry.sequenceFor(QStringLiteral("timeline.resumeMessageSelection"));
        QVERIFY(!resume.contains(QStringLiteral("Alt")));
        QCOMPARE(bySequence.value(resume).size(), 1);
        QVERIFY(registry.sequenceFor(QStringLiteral("timeline.olderMessage"))
                != QStringLiteral("Ctrl+K"));
        QVERIFY(registry.sequenceFor(QStringLiteral("timeline.halfPageUp"))
                != QStringLiteral("Ctrl+U"));
    }

    void plainMessageKeysAreSafeOnlyInTheSelectionContext()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("H")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.newerMessage"),
                                     QStringLiteral("Shift+N")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.reply"),
                                     QStringLiteral("Y")), QString());
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_Y, Qt::NoModifier),
                 QStringLiteral("timeline.reply"));
        QVERIFY(registry.timelineActionForKey(Qt::Key_Y, Qt::NoModifier).isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_Y, Qt::NoModifier).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.pageUp"),
                                           QStringLiteral("K")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("composer.bold"),
                                           QStringLiteral("K")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.reply"),
                                           QStringLiteral("Esc")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.reply"),
                                           QStringLiteral("Space")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.reply"),
                                           QStringLiteral("Ctrl+X, Ctrl+Y")).isEmpty());
        registry.reload();
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_H, Qt::NoModifier),
                 QStringLiteral("timeline.olderMessage"));
    }

    void selectionRefusesFocusAndNavigationKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        for (const char *key : { "Tab", "Backtab", "Shift+Tab", "F6", "Shift+F6",
                                 "Return", "Enter", "Up", "Down", "Left", "Right",
                                 "Shift+Up", "Backspace", "Esc", "Space",
                                 "Shift+Space" }) {
            const QString seq = QString::fromLatin1(key);
            const QString error = registry.validationError(
                QStringLiteral("timeline.olderMessage"), seq);
            QVERIFY2(!error.isEmpty(), key);
            QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"), seq),
                     error);
            QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.olderMessage")),
                     QStringLiteral("K"));
        }
        QVERIFY(registry.validationError(QStringLiteral("timeline.olderMessage"),
                                         QStringLiteral("Ctrl+Tab")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("room.find"),
                                          QStringLiteral("Tab")).isEmpty());
    }

    void selectionOnMenuLetterIsNotReportedAsAConflict()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.replyInThread"),
                                     QStringLiteral("Y")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.editMessage"),
                                     QStringLiteral("G")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("T")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.newerMessage"),
                                     QStringLiteral("E")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.reply")),
                 QStringLiteral("R"));
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("timeline.reply"),
                        ShortcutRegistry::ConflictsWithRole).isEmpty());
        QVERIFY(registry.validationError(QStringLiteral("room.find"),
                                         QStringLiteral("R")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.pageUp"),
                                          QStringLiteral("R")).isEmpty());
    }

    void selectionKeysConflictWithSharedTimelineKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.pageUp"),
                                     QStringLiteral("F5")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("Q")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.jumpToStart"),
                                     QStringLiteral("Ctrl+F2")), QString());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.olderMessage"),
                                           QStringLiteral("F5")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.pageUp"),
                                           QStringLiteral("Q")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.pageUp"),
                                           QStringLiteral("Ctrl+F2")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.newerMessage"),
                                           QStringLiteral("Ctrl+F2")).isEmpty());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("Ctrl+K")), QString());
        QVERIFY(roleFor(registry, QStringLiteral("nav.quickSwitcher"),
                        ShortcutRegistry::ShadowNoteRole).contains(QStringLiteral("timeline")));
        QCOMPARE(registry.conflictCount(), 0);
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("Ctrl+N")), QString());
        QVERIFY(registry.messageSelectionActionForKey(Qt::Key_K, Qt::ControlModifier).isEmpty());
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_N, Qt::ControlModifier),
                 QStringLiteral("timeline.olderMessage"));
    }

    void settingsOverridesAllowPageTabsAndKeepDialogKeysSeparate()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QVERIFY(registry.sequenceFor(QStringLiteral("settings.nextPage")).isEmpty());
        QCOMPARE(registry.settingsActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("dialog.nextItem"));
        QCOMPARE(registry.setBinding(QStringLiteral("settings.nextPage"), QStringLiteral("Tab")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("settings.previousPage"), QStringLiteral("Shift+Tab")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("settings.nextSubsection"), QStringLiteral("Ctrl+J")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("settings.previousSubsection"), QStringLiteral("Ctrl+K")), QString());
        QCOMPARE(registry.settingsActionForKey(Qt::Key_Tab, Qt::NoModifier),
                 QStringLiteral("settings.nextPage"));
        QCOMPARE(registry.settingsActionForKey(Qt::Key_Backtab, Qt::ShiftModifier),
                 QStringLiteral("settings.previousPage"));
        QCOMPARE(registry.settingsActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("settings.nextSubsection"));
        QCOMPARE(registry.dialogActionForKey(Qt::Key_J, Qt::ControlModifier),
                 QStringLiteral("dialog.nextItem"));
        QVERIFY(!registry.validationError(QStringLiteral("settings.nextSubsection"), QStringLiteral("Tab")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("settings.nextPage"), QStringLiteral("J")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("settings.nextPage"), QStringLiteral("Ctrl+J")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("dialog.close"), QStringLiteral("Ctrl+J")).isEmpty());
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("settings.nextPage"),
                        ShortcutRegistry::ShadowNoteRole).contains(QStringLiteral("Tab")));
        ShortcutRegistry restored(&settings);
        QCOMPARE(restored.sequenceFor(QStringLiteral("settings.nextPage")), QStringLiteral("Tab"));
        QCOMPARE(restored.resetToDefault(QStringLiteral("settings.nextPage")), QString());
        QVERIFY(restored.sequenceFor(QStringLiteral("settings.nextPage")).isEmpty());
        QCOMPARE(ShortcutRegistry::normalize(QStringLiteral("Shift+Backtab")), QStringLiteral("Shift+Tab"));
    }

    void roomShortcutAssignsPersistsAndRemovesPerAccount()
    {
        SettingsManager settings;
        const QString alice = QStringLiteral("@alice:one.example");
        QVERIFY(saveTestAccount(settings, alice));
        settings.setActiveAccountUserId(alice);
        ShortcutRegistry registry(&settings);
        const QString room = QStringLiteral("!savedthings:one.example");
        const QString id = registry.roomShortcutActionId(room);
        QCOMPARE(id, QStringLiteral("room.open.!savedthings:one.example"));
        QVERIFY(registry.isRoomShortcutAction(id));
        QVERIFY(!registry.isRoomShortcutAction(QStringLiteral("app.quit")));
        QCOMPARE(registry.sequenceForRoom(room), QString());
        QCOMPARE(registry.conflictCount(), 0);

        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+1")), QString());
        QCOMPARE(registry.sequenceForRoom(room), QStringLiteral("Ctrl+Alt+1"));
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+1"));
        QCOMPARE(registry.actionForSequence(QStringLiteral("Ctrl+Alt+1")), id);
        QCOMPARE(registry.descriptionFor(id), QStringLiteral("Open Saved things"));
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::GlobalContext)));
        QVERIFY(registry.categories().contains(registry.categoryFor(id)));
        QCOMPARE(registry.conflictCount(), 0);

        {
            ShortcutRegistry reopened(&settings);
            QCOMPARE(reopened.sequenceForRoom(room), QStringLiteral("Ctrl+Alt+1"));
            QCOMPARE(reopened.descriptionFor(id),
                     QStringLiteral("Open Saved things"));
        }

        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QString()), QString());
        QCOMPARE(registry.sequenceForRoom(room), QString());
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::IdRole),
                 QStringLiteral("<no such action>"));
    }

    void roomShortcutRefusesModifierLessReservedAndConflictingKeys()
    {
        SettingsManager settings;
        const QString alice = QStringLiteral("@alice:one.example");
        QVERIFY(saveTestAccount(settings, alice));
        settings.setActiveAccountUserId(alice);
        ShortcutRegistry registry(&settings);
        const QString room = QStringLiteral("!savedthings:one.example");

        QVERIFY(!registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("A")).isEmpty());
        QVERIFY(!registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("F5")).isEmpty());
        QVERIFY(!registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Esc")).isEmpty());
        QCOMPARE(registry.sequenceForRoom(room), QString());

        QCOMPARE(registry.setBinding(QStringLiteral("nav.quickSwitcher"),
                                     QStringLiteral("Ctrl+Alt+9")), QString());
        const QString refused = registry.setRoomShortcut(
            room, QStringLiteral("Saved things"), QStringLiteral("Ctrl+Alt+9"));
        QVERIFY2(refused.contains(QStringLiteral("already used for")),
                 qPrintable(refused));
        QVERIFY2(refused.contains(QStringLiteral("Open the quick switcher")),
                 qPrintable(refused));
        QCOMPARE(registry.sequenceForRoom(room), QString());

        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+1")), QString());
        const QString other = QStringLiteral("!otherroom:one.example");
        const QString roomVsRoom = registry.setRoomShortcut(
            other, QStringLiteral("Other room"), QStringLiteral("Ctrl+Alt+1"));
        QVERIFY2(roomVsRoom.contains(QStringLiteral("Open Saved things")),
                 qPrintable(roomVsRoom));
        QCOMPARE(registry.sequenceForRoom(other), QString());

        // A built-in holding the key only by default yields, and says so.
        const QString taker = QStringLiteral("!taker:one.example");
        QCOMPARE(registry.setRoomShortcut(taker, QStringLiteral("Taker room"),
                                          QStringLiteral("Ctrl+B")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("shell.toggleRoomList")),
                 QString());
        QVERIFY(roleFor(registry, QStringLiteral("shell.toggleRoomList"),
                        ShortcutRegistry::OverlapNoteRole)
                    .contains(QStringLiteral("Open Taker room")));

        // Alt+V is reserved only while the emoji picker popup is open,
        // which blocks window shortcuts, so a first-time room binding may
        // take it and the row says so.
        const QString popupRoom = QStringLiteral("!popuproom:one.example");
        QCOMPARE(registry.setRoomShortcut(popupRoom, QStringLiteral("Popup room"),
                                          QStringLiteral("Alt+V")), QString());
        QCOMPARE(registry.sequenceForRoom(popupRoom), QStringLiteral("Alt+V"));
        QVERIFY2(roleFor(registry, registry.roomShortcutActionId(popupRoom),
                         ShortcutRegistry::OverlapNoteRole)
                     .contains(QStringLiteral("emoji picker")),
                 qPrintable(roleFor(registry,
                                    registry.roomShortcutActionId(popupRoom),
                                    ShortcutRegistry::OverlapNoteRole)));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void roomShortcutsSwapWithAccountAndDropWithRemovalAndReset()
    {
        SettingsManager settings;
        const QString alice = QStringLiteral("@alice:one.example");
        const QString bob = QStringLiteral("@bob:one.example");
        QVERIFY(saveTestAccount(settings, alice));
        QVERIFY(saveTestAccount(settings, bob));
        const QString room = QStringLiteral("!savedthings:one.example");
        const QString id = QStringLiteral("room.open.!savedthings:one.example");

        settings.setActiveAccountUserId(alice);
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+1")), QString());

        settings.setActiveAccountUserId(bob);
        registry.reload();
        QCOMPARE(registry.sequenceForRoom(room), QString());
        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+2")), QString());
        QCOMPARE(registry.sequenceForRoom(room), QStringLiteral("Ctrl+Alt+2"));

        settings.setActiveAccountUserId(alice);
        registry.reload();
        QCOMPARE(registry.sequenceForRoom(room), QStringLiteral("Ctrl+Alt+1"));

        QSettings raw;
        raw.sync();
        QVERIFY(!raw.contains(QStringLiteral("shortcuts/rooms/bindings")));

        QCOMPARE(registry.resetToDefault(id), QString());
        QCOMPARE(registry.sequenceForRoom(room), QString());

        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+3")), QString());
        registry.resetAll();
        QCOMPARE(registry.sequenceForRoom(room), QString());

        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+4")), QString());
        QVERIFY(settings.clearSessionForAccount(alice));
        QVERIFY(saveTestAccount(settings, alice));
        settings.setActiveAccountUserId(alice);
        registry.reload();
        QCOMPARE(registry.sequenceForRoom(room), QString());
    }

    void settingsOutlineAndSearchListBoundRooms()
    {
        SettingsManager settings;
        const QString alice = QStringLiteral("@alice:one.example");
        QVERIFY(saveTestAccount(settings, alice));
        settings.setActiveAccountUserId(alice);
        ShortcutRegistry registry(&settings);
        const QString room = QStringLiteral("!savedthings:one.example");
        QCOMPARE(registry.setRoomShortcut(room, QStringLiteral("Saved things"),
                                          QStringLiteral("Ctrl+Alt+5")), QString());

        const QString category = registry.categoryFor(
            registry.roomShortcutActionId(room));
        QVERIFY(!category.isEmpty());
        bool inOutline = false;
        for (const QVariant &entry : registry.categoryOutline()) {
            if (entry.toMap().value(QStringLiteral("label")).toString() == category)
                inOutline = true;
        }
        QVERIFY(inOutline);

        bool inSearch = false;
        for (const QVariant &entry : registry.searchEntries()) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("id")).toString()
                == registry.roomShortcutActionId(room)) {
                inSearch = true;
                QCOMPARE(map.value(QStringLiteral("description")).toString(),
                         QStringLiteral("Open Saved things"));
                QCOMPARE(map.value(QStringLiteral("sequence")).toString(),
                         QStringLiteral("Ctrl+Alt+5"));
                QCOMPARE(map.value(QStringLiteral("category")).toString(), category);
            }
        }
        QVERIFY(inSearch);

        registry.removeRoomShortcut(room);
        QCOMPARE(registry.sequenceForRoom(room), QString());
    }

    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("shortcut-registry-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void noTwoActionsShipOnTheSameDefaultInOneContext()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QHash<QString, QHash<QString, QString>> seenPerContext;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const QString ctx =
                registry.data(idx, ShortcutRegistry::ContextRole).toString();
            const QString seq =
                registry.data(idx, ShortcutRegistry::DefaultSequenceRole)
                    .toString();
            const QString id =
                registry.data(idx, ShortcutRegistry::IdRole).toString();
            if (seq.isEmpty()) {
                QVERIFY2(allowsUnboundDefault(id, ctx.toInt()), qPrintable(id));
                continue;
            }
            auto &seen = seenPerContext[ctx];
            const bool designedShare =
                seen.contains(seq)
                && QSet<QString>({ seen.value(seq), id })
                       == QSet<QString>({ QStringLiteral("room.findPrevious"),
                                          QStringLiteral("composer.gifPicker") });
            QVERIFY2(!seen.contains(seq) || designedShare,
                     qPrintable(QStringLiteral(
                                    "%1 and %2 both default to %3 in context "
                                    "%4 — Qt would fire neither")
                                    .arg(seen.value(seq), id, seq, ctx)));
            seen.insert(seq, id);
        }
        QCOMPARE(registry.conflictCount(), 0);
    }

    void everySeededDefaultAvoidsTheHardCodedKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const QString seq =
                registry.data(idx, ShortcutRegistry::DefaultSequenceRole)
                    .toString();
            const QString id = registry.data(idx, ShortcutRegistry::IdRole).toString();
            if (id == QStringLiteral("dialog.close"))
                continue;
            const int ctx = registry.data(idx, ShortcutRegistry::ContextRole).toInt();
            // Esc is mode-scoped in the composers and on the timeline: the
            // find bar and panels are not listening there.
            if (seq == QStringLiteral("Esc")
                && (ctx == ShortcutRegistry::ComposerInsertContext
                    || ctx == ShortcutRegistry::ComposerNormalContext
                    || id == QStringLiteral("timeline.focusComposerFromSelection")))
                continue;
            if ((ctx == ShortcutRegistry::MessageSelectionContext
                 || ctx == ShortcutRegistry::MessageMenuContext)
                && (seq == QStringLiteral("R") || seq == QStringLiteral("T")
                    || seq == QStringLiteral("E")
                    || seq == QStringLiteral("Ctrl+C")))
                continue;
            QVERIFY2(!registry.isReserved(seq),
                     qPrintable(QStringLiteral("default %1 is reserved for %2")
                                    .arg(seq, registry.reservedOwner(seq))));
        }
        QVERIFY(registry.isReserved(QStringLiteral("Esc")));
        QVERIFY(registry.isReserved(QStringLiteral("Escape")));
        QVERIFY(registry.isReserved(QStringLiteral("Alt+V")));
        QVERIFY(registry.isReserved(QStringLiteral("Ctrl+C")));
        QVERIFY(registry.isReserved(QStringLiteral("Space")));
    }

    void theMessageMenuShipsUniqueRebindableLetters()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QHash<QString, QString> expected = {
            { QStringLiteral("menu.reply"), QStringLiteral("R") },
            { QStringLiteral("menu.replyInThread"), QStringLiteral("T") },
            { QStringLiteral("menu.edit"), QStringLiteral("E") },
            { QStringLiteral("menu.save"), QStringLiteral("S") },
            { QStringLiteral("menu.copyText"), QStringLiteral("Ctrl+C") },
            { QStringLiteral("menu.copyMessages"), QStringLiteral("Shift+C") },
            { QStringLiteral("menu.copyImage"), QStringLiteral("C") },
            { QStringLiteral("menu.copyUserId"), QStringLiteral("U") },
            { QStringLiteral("menu.viewDetails"), QStringLiteral("I") },
            { QStringLiteral("menu.viewSource"), QStringLiteral("V") },
            { QStringLiteral("menu.forward"), QStringLiteral("F") },
            { QStringLiteral("menu.quote"), QStringLiteral("Q") },
        };
        QHash<QString, QString> menu;
        QString category;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                != ShortcutRegistry::MessageMenuContext)
                continue;
            menu.insert(registry.data(idx, ShortcutRegistry::IdRole).toString(),
                        registry.data(idx, ShortcutRegistry::CurrentSequenceRole).toString());
            category = registry.data(idx, ShortcutRegistry::CategoryRole).toString();
        }
        QCOMPARE(menu, expected);
        QCOMPARE(QSet<QString>(menu.cbegin(), menu.cend()).size(), menu.size());
        QVERIFY(registry.categories().contains(category));
        QCOMPARE(registry.conflictCount(), 0);

        // Another menu item's chosen key is refused; a default one moves over.
        QCOMPARE(registry.setBinding(QStringLiteral("menu.forward"), QStringLiteral("W")),
                 QString());
        QVERIFY(!registry.setBinding(QStringLiteral("menu.viewSource"), QStringLiteral("W"))
                     .isEmpty());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.viewSource")), QStringLiteral("V"));
        QCOMPARE(registry.setBinding(QStringLiteral("menu.viewSource"), QStringLiteral("R")),
                 QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.reply")), QString());
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("menu.reply"),
                        ShortcutRegistry::OverlapNoteRole)
                    .contains(registry.descriptionFor(QStringLiteral("menu.viewSource"))));
        QVERIFY(roleFor(registry, QStringLiteral("menu.viewSource"),
                        ShortcutRegistry::OverlapNoteRole)
                    .contains(registry.descriptionFor(QStringLiteral("menu.reply"))));

        // Global and selection keys are not menu conflicts: the menu scope is
        // active only while it is open.
        QCOMPARE(registry.setBinding(QStringLiteral("menu.copyUserId"),
                                     QStringLiteral("Ctrl+K")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.quickSwitcher")),
                 QStringLiteral("Ctrl+K"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("timeline.forwardMessage")),
                 QStringLiteral("F"));
        QCOMPARE(registry.setBinding(QStringLiteral("room.markAllRead"), QStringLiteral("I")),
                 QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.viewDetails")), QStringLiteral("I"));
        QCOMPARE(registry.conflictCount(), 0);

        // One key, and not one the menu itself navigates with.
        QVERIFY(!registry.setBinding(QStringLiteral("menu.forward"), QStringLiteral("F, G"))
                     .isEmpty());
        QVERIFY(!registry.setBinding(QStringLiteral("menu.forward"), QStringLiteral("Down"))
                     .isEmpty());
        QVERIFY(!registry.setBinding(QStringLiteral("menu.forward"), QStringLiteral("Return"))
                     .isEmpty());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.forward")), QStringLiteral("W"));

        QCOMPARE(registry.resetToDefault(QStringLiteral("menu.forward")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.forward")), QStringLiteral("F"));
        QCOMPARE(registry.resetToDefault(QStringLiteral("menu.viewSource")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.reply")), QStringLiteral("R"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("menu.viewSource")), QStringLiteral("V"));
    }

    void everySeededDefaultSurvivesThePortableTextRoundTrip()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const QString id =
                registry.data(idx, ShortcutRegistry::IdRole).toString();
            const QString seq =
                registry.data(idx, ShortcutRegistry::DefaultSequenceRole)
                    .toString();
            if (seq.isEmpty() && allowsUnboundDefault(
                    id, registry.data(idx, ShortcutRegistry::ContextRole).toInt()))
                continue;
            QVERIFY2(!seq.isEmpty(),
                     qPrintable(QStringLiteral("%1 has an unparseable default")
                                    .arg(id)));
            QCOMPARE(ShortcutRegistry::normalize(seq), seq);
            QCOMPARE(registry.data(idx, ShortcutRegistry::CurrentSequenceRole)
                         .toString(),
                     seq);
        }
    }

    void everySeededDefaultCarriesARealModifier()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        int checkedRows = 0;
        int selectionRows = 0;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            const QString id =
                registry.data(idx, ShortcutRegistry::IdRole).toString();
            const QString seq =
                registry.data(idx, ShortcutRegistry::DefaultSequenceRole)
                    .toString();
            if (seq.isEmpty() && allowsUnboundDefault(
                    id, registry.data(idx, ShortcutRegistry::ContextRole).toInt()))
                continue;
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                    == ShortcutRegistry::MessageMenuContext) {
                ++checkedRows;
                QVERIFY2(registry.validationError(id, seq).isEmpty(),
                         qPrintable(id + QStringLiteral(" ships ") + seq));
                continue;
            }
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                    == ShortcutRegistry::MessageSelectionContext) {
                ++checkedRows;
                ++selectionRows;
                QVERIFY2(registry.validationError(id, seq).isEmpty(),
                         qPrintable(id + QStringLiteral(" ships ") + seq));
                continue;
            }
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                    == ShortcutRegistry::TimelineContext
                && (seq == QStringLiteral("PgUp")
                    || seq == QStringLiteral("PgDown"))) {
                ++checkedRows;
                continue;
            }
            ++checkedRows;
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                    == ShortcutRegistry::ComposerInsertContext
                || registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                       == ShortcutRegistry::ComposerNormalContext) {
                QCOMPARE(seq, QStringLiteral("Esc"));
                QVERIFY(registry.validationError(id, seq).isEmpty());
                continue;
            }
            const QKeySequence parsed =
                QKeySequence::fromString(seq, QKeySequence::PortableText);
            QVERIFY2(parsed.count() == 1,
                     qPrintable(QStringLiteral("unparseable: ") + seq));
            const Qt::KeyboardModifiers mods = parsed[0].keyboardModifiers();
            QVERIFY2(mods.testFlag(Qt::ControlModifier)
                         || mods.testFlag(Qt::AltModifier)
                         || mods.testFlag(Qt::MetaModifier),
                     qPrintable(QStringLiteral(
                                    "%1 ships %2, which carries no Ctrl/Alt/"
                                    "Meta — it would be eaten before any text "
                                    "field saw the key")
                                    .arg(id, seq)));
        }
        QVERIFY2(checkedRows > 0, "no rows at all — the sweep is inert");
        QCOMPARE(selectionRows, 22);
    }

    void theDiscordStyleAdditionsShipOnExactlyTheseKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);

        const QVector<QPair<QString, QString>> expected = {
            { QStringLiteral("app.shortcutsHelp"), QStringLiteral("Ctrl+/") },
            { QStringLiteral("app.openSettings"), QStringLiteral("Ctrl+,") },
            { QStringLiteral("room.togglePeople"), QStringLiteral("Ctrl+U") },
            { QStringLiteral("room.togglePinned"),
              QStringLiteral("Ctrl+Shift+P") },
            { QStringLiteral("composer.emojiPicker"),
              QStringLiteral("Ctrl+Shift+E") },
            { QStringLiteral("composer.gifPicker"),
              QStringLiteral("Ctrl+Shift+G") },
            { QStringLiteral("composer.attach"),
              QStringLiteral("Ctrl+Shift+O") },
            { QStringLiteral("call.toggleCamera"), QString() },
            { QStringLiteral("call.returnToCall"),
              QStringLiteral("Ctrl+Alt+A") },
        };
        for (const auto &row : expected) {
            QVERIFY2(resolved.contains(row.first),
                     qPrintable(QStringLiteral("%1 is not a row at all — every "
                                               "sweep in this file would skip "
                                               "it silently")
                                    .arg(row.first)));
            QCOMPARE(resolved.value(row.first), row.second);
        }
        QCOMPARE(registry.conflictCount(), 0);

        QVERIFY(!resolved.contains(QStringLiteral("app.settingsSearch")));
    }

    void roomHistoryShipsOnAltLeftAndAltRight()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);
        QVERIFY(resolved.contains(QStringLiteral("nav.historyBack")));
        QVERIFY(resolved.contains(QStringLiteral("nav.historyForward")));
        QCOMPARE(resolved.value(QStringLiteral("nav.historyBack")),
                 QStringLiteral("Alt+Left"));
        QCOMPARE(resolved.value(QStringLiteral("nav.historyForward")),
                 QStringLiteral("Alt+Right"));
        QCOMPARE(registry.conflictCount(), 0);
        int left = 0, right = 0;
        for (auto it = resolved.cbegin(); it != resolved.cend(); ++it) {
            left += it.value() == QStringLiteral("Alt+Left");
            right += it.value() == QStringLiteral("Alt+Right");
        }
        QCOMPARE(left, 1);
        QCOMPARE(right, 1);
    }

    void roomCyclingShipsOnCtrlTabAndCtrlShiftTab()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);
        QCOMPARE(resolved.value(QStringLiteral("nav.nextRoom")),
                 QStringLiteral("Ctrl+Tab"));
        QCOMPARE(resolved.value(QStringLiteral("nav.previousRoom")),
                 QStringLiteral("Ctrl+Shift+Tab"));
        QCOMPARE(registry.conflictCount(), 0);
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Backtab,
                                               Qt::ControlModifier | Qt::ShiftModifier),
                 QStringLiteral("Ctrl+Shift+Tab"));
        QCOMPARE(registry.setBinding(QStringLiteral("nav.nextRoom"),
                                     QStringLiteral("Alt+Down")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.nextRoom")),
                 QStringLiteral("Alt+Down"));
    }

    void accountCyclingShipsOnCtrlBacktick()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);
        QCOMPARE(resolved.value(QStringLiteral("nav.nextAccount")), QStringLiteral("Ctrl+`"));
        QCOMPARE(resolved.value(QStringLiteral("nav.previousAccount")),
                 QStringLiteral("Ctrl+Shift+`"));
        QCOMPARE(registry.conflictCount(), 0);
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_QuoteLeft, Qt::ControlModifier),
                 QStringLiteral("Ctrl+`"));
        QCOMPARE(registry.setBinding(QStringLiteral("nav.nextAccount"),
                                     QStringLiteral("Ctrl+Alt+Down")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.nextAccount")),
                 QStringLiteral("Ctrl+Alt+Down"));
    }

    void theDiscordAuditAdditionsShipOnExactlyTheseKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);

        const QVector<QPair<QString, QString>> expected = {
            { QStringLiteral("nav.newDirectMessage"), QStringLiteral("Ctrl+N") },
            { QStringLiteral("nav.activityCenter"),
              QStringLiteral("Ctrl+Shift+I") },
            { QStringLiteral("room.markAllRead"),
              QStringLiteral("Ctrl+Shift+A") },
            { QStringLiteral("room.markUnread"),
              QStringLiteral("Ctrl+Shift+R") },
            { QStringLiteral("call.startCall"),
              QStringLiteral("Ctrl+Shift+C") },
            { QStringLiteral("call.leave"), QStringLiteral("Ctrl+Shift+Y") },
            { QStringLiteral("call.toggleScreenShare"),
              QStringLiteral("Ctrl+Shift+S") },
            { QStringLiteral("media.focusPlayer"),
              QStringLiteral("Ctrl+Shift+J") },
        };
        for (const auto &row : expected) {
            QVERIFY2(resolved.contains(row.first),
                     qPrintable(QStringLiteral("%1 is not a row at all — every "
                                               "sweep in this file would skip "
                                               "it silently")
                                    .arg(row.first)));
            QCOMPARE(resolved.value(row.first), row.second);
        }
        QCOMPARE(registry.conflictCount(), 0);

        QCOMPARE(resolved.value(QStringLiteral("composer.bold")),
                 QStringLiteral("Ctrl+B"));
        QCOMPARE(resolved.value(QStringLiteral("shell.toggleRoomList")),
                 QStringLiteral("Ctrl+B"));
    }

    void screenSharePauseHasItsOwnReachableShortcut()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFor(
                     QStringLiteral("call.toggleScreenSharePause")),
                 QStringLiteral("Ctrl+Alt+Shift+S"));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void theMessageBoxSurfaceActionsAreGlobalRatherThanEditorFormats()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        for (const QString &id : { QStringLiteral("composer.emojiPicker"),
                                   QStringLiteral("composer.gifPicker"),
                                   QStringLiteral("composer.attach") }) {
            QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                     QString::number(int(ShortcutRegistry::GlobalContext)));
        }
        const int shiftCtrl = int(Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(registry.editorActionForKey(Qt::Key_E, shiftCtrl).isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_G, shiftCtrl).isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_O, shiftCtrl).isEmpty());
        QCOMPARE(registry.editorActionForKey(Qt::Key_E, Qt::ControlModifier),
                 QStringLiteral("composer.code"));
    }

    void ctrlUIsTheSecondDeliberateDualBindingAndBothRowsSaySo()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);

        QCOMPARE(resolved.value(QStringLiteral("composer.underline")),
                 QStringLiteral("Ctrl+U"));
        QCOMPARE(resolved.value(QStringLiteral("room.togglePeople")),
                 QStringLiteral("Ctrl+U"));

        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("room.togglePeople"),
                        ShortcutRegistry::ConflictsWithRole)
                    .isEmpty());
        QVERIFY(!roleFor(registry, QStringLiteral("room.togglePeople"),
                         ShortcutRegistry::ShadowNoteRole)
                     .isEmpty());
        QVERIFY(!roleFor(registry, QStringLiteral("composer.underline"),
                         ShortcutRegistry::ShadowNoteRole)
                     .isEmpty());
        QCOMPARE(registry.editorActionForKey(Qt::Key_U, Qt::ControlModifier),
                 QStringLiteral("composer.underline"));
    }

    void ctrlBReachesThePanelToggleFromAnEmptyComposerSelection()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const int ctrl = int(Qt::ControlModifier);

        QVERIFY(registry.editorOverrideFor(Qt::Key_B, ctrl, false).isEmpty());
        QCOMPARE(registry.editorOverrideFor(Qt::Key_B, ctrl, true),
                 QStringLiteral("composer.bold"));
        QCOMPARE(registry.editorOverrideFor(Qt::Key_E, ctrl, false),
                 QStringLiteral("composer.code"));
        QVERIFY(registry.editorOverrideFor(Qt::Key_K, ctrl, true).isEmpty());
    }

    void shadowNotesSayTheEditorWinsOnlyOverASelection()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        for (const QString &id : { QStringLiteral("composer.bold"),
                                   QStringLiteral("composer.underline"),
                                   QStringLiteral("room.togglePeople"),
                                   QStringLiteral("shell.toggleRoomList") }) {
            const QString note = roleFor(registry, id,
                                         ShortcutRegistry::ShadowNoteRole);
            QVERIFY2(note.contains(QStringLiteral("selected")),
                     qPrintable(id + QStringLiteral(": ") + note));
        }
    }

    void theOnlyCrossContextSharesAreTheDesignedOnes()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QHash<QString, QStringList> idsBySequence;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row);
            if (registry.data(idx, ShortcutRegistry::CurrentSequenceRole).toString().isEmpty()
                || registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                       == ShortcutRegistry::MessageMenuContext)
                continue;
            idsBySequence[registry
                              .data(idx,
                                    ShortcutRegistry::CurrentSequenceRole)
                              .toString()]
                .append(registry.data(idx, ShortcutRegistry::IdRole)
                            .toString());
        }
        QStringList shared;
        for (auto it = idsBySequence.cbegin(); it != idsBySequence.cend();
             ++it) {
            if (it.value().size() > 1)
                shared.append(it.key());
        }
        shared.sort();
        QCOMPARE(shared,
                 QStringList({ QStringLiteral("Ctrl+B"),
                               QStringLiteral("Ctrl+C"),
                               QStringLiteral("Ctrl+K"),
                               QStringLiteral("Ctrl+L"),
                               QStringLiteral("Ctrl+Shift+G"),
                               QStringLiteral("Ctrl+U"),
                               QStringLiteral("Esc") }));
        QCOMPARE(idsBySequence.value(QStringLiteral("Esc")).size(), 3);
        auto focusIds = idsBySequence.value(QStringLiteral("Ctrl+L"));
        focusIds.sort();
        QCOMPARE(focusIds, (QStringList{QStringLiteral("composer.focus"),
                                        QStringLiteral("dialog.focusInput")}));
        QCOMPARE(idsBySequence.value(QStringLiteral("Ctrl+U")).size(), 2);
        QCOMPARE(idsBySequence.value(QStringLiteral("Ctrl+C")).size(), 2);
        QCOMPARE(idsBySequence.value(QStringLiteral("Ctrl+K")).size(), 2);
    }

    void theTimelineAndFindKeysShipOnExactlyTheseKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QHash<QString, QString> resolved = resolvedById(registry);
        QCOMPARE(resolved.value(QStringLiteral("timeline.pageUp")),
                 QStringLiteral("PgUp"));
        QCOMPARE(resolved.value(QStringLiteral("timeline.pageDown")),
                 QStringLiteral("PgDown"));
        QCOMPARE(resolved.value(QStringLiteral("timeline.jumpToStart")),
                 QStringLiteral("Ctrl+Up"));
        QCOMPARE(resolved.value(QStringLiteral("timeline.jumpToEnd")),
                 QStringLiteral("Ctrl+Down"));
        QCOMPARE(resolved.value(QStringLiteral("room.findNext")),
                 QStringLiteral("Ctrl+G"));
        QCOMPARE(resolved.value(QStringLiteral("room.findPrevious")),
                 QStringLiteral("Ctrl+Shift+G"));
        QCOMPARE(resolved.value(QStringLiteral("composer.gifPicker")),
                 QStringLiteral("Ctrl+Shift+G"));
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("room.findPrevious"),
                        ShortcutRegistry::ConflictsWithRole).isEmpty());
        for (auto it = resolved.cbegin(); it != resolved.cend(); ++it) {
            QVERIFY2(it.value() != QStringLiteral("Up")
                         && it.value() != QStringLiteral("Down"),
                     qPrintable(it.key()));
        }
    }

    void aTimelineActionAcceptsBarePageKeysAndFKeysOnly()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("timeline.pageUp");
        QVERIFY(registry.validationError(id, QStringLiteral("PgDown")).isEmpty());
        QVERIFY(registry.validationError(id, QStringLiteral("F5")).isEmpty());
        QVERIFY(registry.validationError(id, QStringLiteral("Ctrl+Left"))
                    .isEmpty());
        QVERIFY(!registry.validationError(id, QStringLiteral("X")).isEmpty());
        QVERIFY(!registry.validationError(id, QStringLiteral("Up")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("room.find"),
                                          QStringLiteral("PgUp")).isEmpty());
    }

    void aTimelineSequenceConflictsAcrossContexts()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("shell.toggleRoomList"),
                                     QStringLiteral("Ctrl+F2")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.jumpToStart"),
                                     QStringLiteral("Ctrl+F3")), QString());
        QVERIFY(!registry.validationError(QStringLiteral("timeline.pageUp"),
                                          QStringLiteral("Ctrl+F2")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("room.find"),
                                          QStringLiteral("Ctrl+F3")).isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("composer.bold"),
                                          QStringLiteral("Ctrl+F3")).isEmpty());
        QVERIFY(registry.isReserved(QStringLiteral("Shift+PgUp")));
        QVERIFY(!registry.isReserved(QStringLiteral("PgUp")));
    }

    void timelineActionForKeyAnswersTimelineBindingsAndFollowsARebind()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.timelineActionForKey(Qt::Key_PageUp, Qt::NoModifier),
                 QStringLiteral("timeline.pageUp"));
        QCOMPARE(registry.timelineActionForKey(Qt::Key_Down, Qt::ControlModifier),
                 QStringLiteral("timeline.jumpToEnd"));
        QVERIFY(registry.timelineActionForKey(Qt::Key_Up, Qt::NoModifier)
                    .isEmpty());
        QVERIFY(registry.timelineActionForKey(Qt::Key_PageUp, Qt::ShiftModifier)
                    .isEmpty());
        QVERIFY(registry.timelineActionForKey(Qt::Key_B, Qt::ControlModifier)
                    .isEmpty());
        QVERIFY(registry.timelineActionForKey(Qt::Key_G, Qt::ControlModifier)
                    .isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_Up, Qt::ControlModifier)
                    .isEmpty());

        QVERIFY(registry.setBinding(QStringLiteral("timeline.pageUp"),
                                    QStringLiteral("F6")).isEmpty());
        QCOMPARE(registry.timelineActionForKey(Qt::Key_F6, Qt::NoModifier),
                 QStringLiteral("timeline.pageUp"));
        QVERIFY(registry.timelineActionForKey(Qt::Key_PageUp, Qt::NoModifier)
                    .isEmpty());
    }

    void theGifFindShareIsNotAGeneralLoophole()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("composer.gifPicker"),
                                     QStringLiteral("Ctrl+F2")), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("composer.attach"),
                                     QStringLiteral("Ctrl+F3")), QString());
        QVERIFY(!registry.validationError(QStringLiteral("room.findNext"),
                                          QStringLiteral("Ctrl+F2"))
                     .isEmpty());
        QVERIFY(!registry.validationError(QStringLiteral("room.findPrevious"),
                                          QStringLiteral("Ctrl+F3"))
                     .isEmpty());
        QVERIFY(registry.validationError(QStringLiteral("room.findPrevious"),
                                         QStringLiteral("Ctrl+F2"))
                    .isEmpty());
    }

    void aGlobalActionAcceptsASingleKeyOnItsOwn()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString mute = QStringLiteral("call.toggleMute");
        for (const QString &key : { QStringLiteral("B"), QStringLiteral("."),
                                    QStringLiteral("7"), QStringLiteral("F5"),
                                    QStringLiteral("Num+."), QStringLiteral("Num+5"),
                                    QStringLiteral("Pause") }) {
            QCOMPARE(registry.setBinding(mute, key), QString());
            QCOMPARE(registry.sequenceFor(mute), key);
        }
        QCOMPARE(registry.conflictCount(), 0);
    }

    void aGlobalSingleKeyRefusesShiftAloneAndNavigationKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString mute = QStringLiteral("call.toggleMute");
        const QString shiftError = registry.validationError(mute, QStringLiteral("Shift+B"));
        QVERIFY2(shiftError.contains(QStringLiteral("Shift alone changes the character")),
                 qPrintable(shiftError));
        const QString chordError = registry.validationError(mute, QStringLiteral("A, B"));
        QVERIFY2(chordError.contains(QStringLiteral("Shift alone changes the character")),
                 qPrintable(chordError));
        for (const char *key : { "Space", "Tab", "Return", "Enter",
                                 "Num+Enter", "Up", "Num+Left", "Home", "End",
                                 "PgUp", "PgDown", "Backspace", "Del", "Num+Del",
                                 "Ins", "Esc", "F6", "Menu" }) {
            const QString error = registry.setBinding(mute, QString::fromLatin1(key));
            QVERIFY2(error.contains(QStringLiteral("moves focus, navigates or edits text")),
                     qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(key), error)));
        }
        QCOMPARE(registry.sequenceFor(mute), QStringLiteral("Ctrl+Shift+M"));
        QVERIFY(!registry.anyCustomised());
    }

    void aGlobalSingleKeyStillMeetsTheReservedTableAndConflicts()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString mute = QStringLiteral("call.toggleMute");
        const QString deafen = QStringLiteral("call.toggleDeafen");

        const QString reserved = registry.setBinding(mute, QStringLiteral("Ctrl+C"));
        QVERIFY2(reserved.contains(QStringLiteral("Copy accelerator"))
                     && reserved.contains(QStringLiteral("Two shortcuts on one key")),
                 qPrintable(reserved));

        QCOMPARE(registry.setBinding(mute, QStringLiteral("M")), QString());
        const QString clash = registry.setBinding(deafen, QStringLiteral("M"));
        QVERIFY2(clash.contains(registry.descriptionFor(mute)), qPrintable(clash));
        QCOMPARE(registry.sequenceFor(deafen), QStringLiteral("Ctrl+Shift+D"));

        QCOMPARE(registry.setBinding(QStringLiteral("timeline.pageUp"),
                                     QStringLiteral("F5")), QString());
        const QString timelineClash = registry.setBinding(deafen, QStringLiteral("F5"));
        QVERIFY2(timelineClash.contains(registry.descriptionFor(
                     QStringLiteral("timeline.pageUp"))),
                 qPrintable(timelineClash));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void aNumpadKeyIsDistinctFromItsMainKeyboardTwin()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString mute = QStringLiteral("call.toggleMute");
        const QString deafen = QStringLiteral("call.toggleDeafen");
        QCOMPARE(registry.setBinding(mute, QStringLiteral("Num+.")), QString());
        QCOMPARE(registry.setBinding(deafen, QStringLiteral(".")), QString());
        QCOMPARE(registry.sequenceFor(mute), QStringLiteral("Num+."));
        QCOMPARE(registry.sequenceFor(deafen), QStringLiteral("."));
        QCOMPARE(registry.conflictCount(), 0);
        const QString clash = registry.setBinding(QStringLiteral("call.leave"),
                                                  QStringLiteral("Num+."));
        QVERIFY2(clash.startsWith(QStringLiteral("Num . is already used for"))
                     && clash.contains(registry.descriptionFor(mute)),
                 qPrintable(clash));
    }

    void aLoneCharacterKeyYieldsToTypingAndOtherKeysDoNot()
    {
        for (const char *key : { "M", ".", "7", "Num+.", "Num+5", "/" })
            QVERIFY2(ShortcutRegistry::yieldsToTyping(QString::fromLatin1(key)), key);
        for (const char *key : { "F5", "Pause", "Ctrl+M", "Shift+M", "Space", "" })
            QVERIFY2(!ShortcutRegistry::yieldsToTyping(QString::fromLatin1(key)), key);
    }

    void aNumpadSequenceIsShownWithASpace()
    {
        QCOMPARE(ShortcutRegistry::displayText(QStringLiteral("Num+.")),
                 QStringLiteral("Num ."));
        QCOMPARE(ShortcutRegistry::displayText(QStringLiteral("Num++")),
                 QStringLiteral("Num +"));
        QCOMPARE(ShortcutRegistry::displayText(QStringLiteral("Ctrl+Shift+U")),
                 QStringLiteral("Ctrl+Shift+U"));
    }

    void shiftAloneIsNotAModifier()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QVERIFY(!registry
                     .validationError(QStringLiteral("nav.quickSwitcher"),
                                      QStringLiteral("Shift+F7"))
                     .isEmpty());
        QVERIFY(registry
                    .validationError(QStringLiteral("nav.quickSwitcher"),
                                     QStringLiteral("Ctrl+Shift+F7"))
                    .isEmpty());
    }

    void aConflictingBindingIsRefusedRatherThanStored()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QCOMPARE(registry.setBinding(QStringLiteral("nav.quickSwitcher"),
                                     QStringLiteral("Ctrl+F2")), QString());
        const QString error = registry.setBinding(
            QStringLiteral("nav.messageSearch"), QStringLiteral("Ctrl+F2"));
        QVERIFY(!error.isEmpty());
        QVERIFY2(error.contains(registry.descriptionFor(
                     QStringLiteral("nav.quickSwitcher"))),
                 "the refusal must name what already owns the key");
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.messageSearch")),
                 QStringLiteral("Ctrl+Shift+F"));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void theAuditedDefaultsShipOnExactlyTheseKeys()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto resolved = resolvedById(registry);
        const QVector<QPair<QString, QString>> expected = {
            { QStringLiteral("call.toggleMute"), QStringLiteral("Ctrl+Shift+M") },
            { QStringLiteral("call.toggleDeafen"), QStringLiteral("Ctrl+Shift+D") },
            { QStringLiteral("call.toggleCamera"), QString() },
            { QStringLiteral("call.toggleStreamInfo"), QStringLiteral("Ctrl+Shift+F9") },
            { QStringLiteral("room.markRead"), QStringLiteral("Ctrl+R") },
            { QStringLiteral("room.markUnread"), QStringLiteral("Ctrl+Shift+R") },
            { QStringLiteral("nav.newDirectMessage"), QStringLiteral("Ctrl+N") },
            { QStringLiteral("nav.newConversation"), QStringLiteral("Ctrl+Shift+N") },
            { QStringLiteral("nav.nextUnreadRoom"), QStringLiteral("Alt+Shift+Down") },
            { QStringLiteral("nav.previousUnreadRoom"), QStringLiteral("Alt+Shift+Up") },
            { QStringLiteral("thread.targetSelectedMessage"), QStringLiteral("Ctrl+Shift+T") },
            { QStringLiteral("thread.resetComposerTarget"), QStringLiteral("Ctrl+Alt+Shift+T") },
        };
        for (const auto &row : expected) {
            QVERIFY2(resolved.contains(row.first), qPrintable(row.first));
            QCOMPARE(resolved.value(row.first), row.second);
        }
        for (const char *gone : { "Ctrl+Shift+U", "Ctrl+Shift+V", "Ctrl+Shift+H",
                                  "Ctrl+F9" }) {
            for (auto it = resolved.cbegin(); it != resolved.cend(); ++it)
                QVERIFY2(it.value() != QLatin1String(gone), qPrintable(it.key()));
        }
        QCOMPARE(registry.conflictCount(), 0);
    }

    void aCustomisedBindingSurvivesAChangedDefault()
    {
        // Written as an older build would have left them: only overrides are stored.
        {
            SettingsManager old;
            old.setShortcutSequence(QStringLiteral("call.toggleDeafen"),
                                    QStringLiteral("Ctrl+Shift+F5"));
            old.setShortcutSequence(QStringLiteral("room.markUnread"),
                                    QStringLiteral("Ctrl+K"));
        }
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFor(QStringLiteral("call.toggleDeafen")),
                 QStringLiteral("Ctrl+Shift+F5"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("call.toggleMute")),
                 registry.defaultSequenceFor(QStringLiteral("call.toggleMute")));
        QCOMPARE(registry.sequenceFor(QStringLiteral("room.markUnread")),
                 QStringLiteral("Ctrl+K"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.quickSwitcher")), QString());
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("nav.quickSwitcher"),
                        ShortcutRegistry::OverlapNoteRole)
                    .contains(registry.descriptionFor(QStringLiteral("room.markUnread"))));
        QCOMPARE(settings.shortcutSequence(QStringLiteral("nav.quickSwitcher")), QString());
    }

    void anOverlapWarnsAndResolvesDeterministically()
    {
        SettingsManager settings;
        const QString deafen = QStringLiteral("call.toggleDeafen");
        const QString switcher = QStringLiteral("nav.quickSwitcher");
        {
            ShortcutRegistry registry(&settings);
            QCOMPARE(registry.setBinding(deafen, QStringLiteral("Ctrl+K")), QString());
            QCOMPARE(registry.sequenceFor(deafen), QStringLiteral("Ctrl+K"));
            QCOMPARE(registry.sequenceFor(switcher), QString());
            QCOMPARE(registry.conflictCount(), 0);
            QVERIFY(roleFor(registry, deafen, ShortcutRegistry::ConflictsWithRole).isEmpty());
            QVERIFY(roleFor(registry, switcher, ShortcutRegistry::OverlapNoteRole)
                        .contains(registry.descriptionFor(deafen)));
            QVERIFY(roleFor(registry, deafen, ShortcutRegistry::OverlapNoteRole)
                        .contains(registry.descriptionFor(switcher)));
            const QString taken = registry.setBinding(QStringLiteral("nav.activityCenter"),
                                                      QStringLiteral("Ctrl+K"));
            QVERIFY2(taken.contains(registry.descriptionFor(deafen)), qPrintable(taken));
            QVERIFY(!registry.resetToDefault(switcher).isEmpty());
            QCOMPARE(registry.sequenceFor(switcher), QString());
        }
        ShortcutRegistry again(&settings);
        QCOMPARE(again.sequenceFor(deafen), QStringLiteral("Ctrl+K"));
        QCOMPARE(again.sequenceFor(switcher), QString());
        again.resetToDefault(deafen);
        QCOMPARE(again.sequenceFor(switcher), QStringLiteral("Ctrl+K"));
        QVERIFY(roleFor(again, switcher, ShortcutRegistry::OverlapNoteRole).isEmpty());
    }

    void aPopupKeyMayBeSharedWithAWarningButNotByAnAppWideAction()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString saved = QStringLiteral("nav.savedMessages");
        QCOMPARE(registry.setBinding(saved, QStringLiteral("Alt+V")), QString());
        QVERIFY(roleFor(registry, saved, ShortcutRegistry::OverlapNoteRole)
                    .contains(QStringLiteral("emoji picker is open")));
        QVERIFY(roleFor(registry, saved, ShortcutRegistry::ConflictsWithRole).isEmpty());
        QCOMPARE(registry.setBinding(QStringLiteral("room.markAllRead"), QStringLiteral("R")),
                 QString());
        QVERIFY(roleFor(registry, QStringLiteral("room.markAllRead"),
                        ShortcutRegistry::OverlapNoteRole)
                    .contains(QStringLiteral("menu is open")));
        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(!registry.setBinding(QStringLiteral("app.quit"), QStringLiteral("Alt+V"))
                     .isEmpty());
        QVERIFY(!registry.setBinding(QStringLiteral("composer.bold"), QStringLiteral("Alt+V"))
                     .isEmpty());
    }

    void theHardReservedKeysAreStillRefused()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("nav.savedMessages");
        for (const char *key : { "Esc", "Space", "Home", "End", "Shift+PgUp", "Ctrl+C",
                                 "Ctrl+Alt+Shift+D" }) {
            QVERIFY2(!registry.setBinding(id, QString::fromLatin1(key)).isEmpty(), key);
        }
        for (const char *key : { "Ctrl+C", "Ctrl+Alt+Shift+D" }) {
            const QString error = registry.setBinding(id, QString::fromLatin1(key));
            QVERIFY2(error.contains(QStringLiteral("already used for")), qPrintable(error));
        }
        QVERIFY(!registry.anyCustomised());
    }

    void aReservedSequenceIsRefusedAndSaysWhatOwnsIt()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString error = registry.setBinding(QStringLiteral("app.quit"),
                                                  QStringLiteral("Ctrl+C"));
        QVERIFY(!error.isEmpty());
        QVERIFY(error.contains(QStringLiteral("Ctrl+C")));
        QVERIFY(error.contains(QStringLiteral("Copy")));
        QCOMPARE(registry.sequenceFor(QStringLiteral("app.quit")),
                 QStringLiteral("Ctrl+Q"));
    }

    void aGlobalAndAnEditorActionMayShareASequenceAndSaySo()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        const auto resolved = resolvedById(registry);
        QCOMPARE(resolved.value(QStringLiteral("composer.bold")),
                 QStringLiteral("Ctrl+B"));
        QCOMPARE(resolved.value(QStringLiteral("shell.toggleRoomList")),
                 QStringLiteral("Ctrl+B"));

        QCOMPARE(registry.conflictCount(), 0);
        QVERIFY(roleFor(registry, QStringLiteral("composer.bold"),
                        ShortcutRegistry::ConflictsWithRole)
                    .isEmpty());
        QVERIFY(!roleFor(registry, QStringLiteral("composer.bold"),
                         ShortcutRegistry::ShadowNoteRole)
                     .isEmpty());
        QVERIFY(!roleFor(registry, QStringLiteral("shell.toggleRoomList"),
                         ShortcutRegistry::ShadowNoteRole)
                     .isEmpty());
    }

    void aBindingSurvivesANewRegistryOverTheSameSettings()
    {
        SettingsManager settings;
        {
            ShortcutRegistry registry(&settings);
            QCOMPARE(registry.setBinding(QStringLiteral("nav.messageSearch"),
                                         QStringLiteral("Ctrl+Alt+F")),
                     QString());
            QVERIFY(registry.anyCustomised());
        }
        ShortcutRegistry reopened(&settings);
        QCOMPARE(reopened.sequenceFor(QStringLiteral("nav.messageSearch")),
                 QStringLiteral("Ctrl+Alt+F"));
        QVERIFY(reopened.anyCustomised());
    }

    void bindingBackToTheDefaultClearsTheOverride()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QCOMPARE(registry.setBinding(QStringLiteral("view.zoomReset"),
                                     QStringLiteral("Ctrl+Alt+0")),
                 QString());
        QVERIFY(registry.anyCustomised());

        QCOMPARE(registry.setBinding(QStringLiteral("view.zoomReset"),
                                     QStringLiteral("Ctrl+0")),
                 QString());
        QVERIFY(!registry.anyCustomised());
        QSettings raw;
        QVERIFY2(!raw.contains(QStringLiteral("shortcuts/view.zoomReset")),
                 "an override equal to the default must not be stored");
    }

    void anUnparseableStoredValueDegradesToTheDefault()
    {
        {
            QSettings raw;
            raw.setValue(QStringLiteral("shortcuts/nav.quickSwitcher"),
                         QStringLiteral("!!! not a key !!!"));
            raw.sync();
        }
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.quickSwitcher")),
                 QStringLiteral("Ctrl+K"));
    }

    void anUnsafeActionIdReachesNoOtherSettingsGroup()
    {
        SettingsManager settings;
        settings.setShortcutSequence(QStringLiteral("../session/accessToken"),
                                     QStringLiteral("Ctrl+Alt+Z"));
        QSettings raw;
        QVERIFY(!raw.contains(QStringLiteral("session/accessToken")));
        QCOMPARE(settings.shortcutSequence(
                     QStringLiteral("../session/accessToken")),
                 QString());
    }

    void resetAllReturnsEveryActionToItsDefault()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.setBinding(QStringLiteral("nav.commandMode"),
                                     QStringLiteral("Ctrl+Alt+P")),
                 QString());
        QCOMPARE(registry.setBinding(QStringLiteral("composer.italic"),
                                     QStringLiteral("Ctrl+Alt+I")),
                 QString());
        QVERIFY(registry.anyCustomised());

        registry.resetAll();
        QVERIFY(!registry.anyCustomised());
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.commandMode")),
                 QStringLiteral("Ctrl+Shift+K"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("composer.italic")),
                 QStringLiteral("Ctrl+I"));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void everyChangeBumpsARevisionQmlCanBindTo()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QSignalSpy spy(&registry, &ShortcutRegistry::bindingsChanged);
        const int before = registry.bindingRevision();

        QCOMPARE(registry.setBinding(QStringLiteral("room.markRead"),
                                     QStringLiteral("Ctrl+Alt+R")),
                 QString());
        QCOMPARE(spy.count(), 1);
        QVERIFY(registry.bindingRevision() > before);

        registry.resetToDefault(QStringLiteral("room.markRead"));
        QCOMPARE(spy.count(), 2);
    }

    void resetRefusesADefaultThatWouldDuplicateAnotherBinding()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString back = QStringLiteral("nav.historyBack");
        const QString fwd = QStringLiteral("nav.historyForward");
        const QString def = registry.sequenceFor(back);
        QCOMPARE(registry.setBinding(back, QStringLiteral("Ctrl+Alt+Shift+B")), QString());
        QCOMPARE(registry.setBinding(fwd, def), QString());
        QVERIFY(!registry.resetToDefault(back).isEmpty());
        QCOMPARE(registry.sequenceFor(back), QStringLiteral("Ctrl+Alt+Shift+B"));
        QCOMPARE(registry.conflictCount(), 0);
    }

    void aBareModifierPressIsNotACapturedSequence()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Control,
                                               Qt::ControlModifier),
                 QString());
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Shift,
                                               Qt::ShiftModifier),
                 QString());
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_B,
                                               Qt::ControlModifier),
                 QStringLiteral("Ctrl+B"));
    }

    void theKeypadModifierIsStrippedFromACapturedChord()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFromKeyEvent(
                     Qt::Key_0, Qt::ControlModifier | Qt::KeypadModifier),
                 QStringLiteral("Ctrl+0"));
    }

    void aLoneNumpadKeyIsCapturedAsANumpadKey()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Period, Qt::KeypadModifier),
                 QStringLiteral("Num+."));
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Period, Qt::NoModifier),
                 QStringLiteral("."));
    }

    void aNumpadPressStillReachesAMainKeyboardBinding()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_Delete, Qt::KeypadModifier),
                 QStringLiteral("timeline.deleteMessage"));
        QCOMPARE(registry.timelineActionForKey(Qt::Key_PageUp, Qt::KeypadModifier),
                 QStringLiteral("timeline.pageUp"));
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("Num+8")), QString());
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_8, Qt::KeypadModifier),
                 QStringLiteral("timeline.olderMessage"));
        QVERIFY(registry.messageSelectionActionForKey(Qt::Key_8, Qt::NoModifier).isEmpty());
    }

    void everyRowCarriesACategoryAndACategoryListCoversThemAll()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QStringList categories = registry.categories();
        QVERIFY(!categories.isEmpty());
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QString category =
                registry.data(registry.index(row),
                              ShortcutRegistry::CategoryRole)
                    .toString();
            QVERIFY(!category.isEmpty());
            QVERIFY2(categories.contains(category),
                     "a row in a category the page never draws is invisible");
        }
    }

    void roleNamesAreNamespacedAwayFromTheDelegatesOwnProperties()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QHash<int, QByteArray> roles = registry.roleNames();
        for (const QByteArray &name : roles)
            QVERIFY(name.startsWith("shortcut"));
        QVERIFY(roles.values().contains(QByteArray("shortcutId")));
        QVERIFY(roles.values().contains(QByteArray("shortcutCurrent")));
    }

    void shiftedSymbolsAreNotTranslatedToDigits()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;

        QVERIFY(registry.editorActionForKey(Qt::Key_ParenLeft, ctrlShift)
                != QStringLiteral("composer.quote"));
        QVERIFY(registry.editorActionForKey(Qt::Key_ParenLeft, ctrlShift)
                    .isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_Asterisk, ctrlShift)
                    .isEmpty());
        QCOMPARE(registry.editorActionForKey(Qt::Key_8, ctrlShift),
                 QStringLiteral("composer.list"));
    }

    void jumpToLatestAndComposeIsAnUnboundRebindableGlobalAction()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString id = QStringLiteral("timeline.jumpToLatestAndCompose");
        QCOMPARE(registry.defaultSequenceFor(id), QString());
        QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::GlobalContext)));
        QVERIFY(registry.validationError(id, QStringLiteral("Ctrl+K")).isEmpty());
        QVERIFY(!registry.validationError(id, QStringLiteral("Esc")).isEmpty());
        QCOMPARE(registry.setBinding(id, QStringLiteral("Ctrl+Alt+L")), QString());
        QCOMPARE(registry.sequenceFor(id), QStringLiteral("Ctrl+Alt+L"));
        registry.resetToDefault(id);
        QCOMPARE(registry.sequenceFor(id), QString());
    }

    void physicalDigitKeyMapsTheMainRowOnEveryPlatform()
    {
        using P = ShortcutRegistry::KeyboardPlatform;
        const quint32 macRow[10] = {0x1D, 0x12, 0x13, 0x14, 0x15,
                                    0x17, 0x16, 0x1A, 0x1C, 0x19};
        for (int d = 0; d <= 9; ++d) {
            const int want = Qt::Key_0 + d;
            const quint32 xkb = d == 0 ? 19 : 9 + d;
            const quint32 win = d == 0 ? 0x0B : 0x01 + d;
            QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Xkb, xkb, 0), want);
            QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Windows, win, 0), want);
            QCOMPARE(ShortcutRegistry::physicalDigitKey(P::MacOS, 0, macRow[d]), want);
            QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Unknown, xkb, macRow[d]), 0);
        }
        // Keypad 8, Minus and the extended (0x100) variant of a row code.
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Xkb, 80, 0), 0);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Xkb, 20, 0), 0);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Windows, 0x48, 0), 0);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Windows, 0x109, 0), 0);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::MacOS, 0x5B, 0), 0);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::MacOS, 0x1C, 0x1C), Qt::Key_8);
        QCOMPARE(ShortcutRegistry::physicalDigitKey(P::Windows, 0, 0x38), 0);
    }

    void aShiftedDigitMatchesItsBindingByPhysicalKey()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QObject target;
        const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;
        using P = ShortcutRegistry::KeyboardPlatform;
        struct Press {
            P platform;
            int key;
            quint32 scan;
            quint32 vk;
            const char *action;
        };
        // US "*" and German "(" on the 8 key, US "(" on the 9 key, French
        // delivering the digit itself, on each platform's own key numbering.
        const Press presses[] = {
            {P::Xkb, Qt::Key_Asterisk, 17, 0x2a, "composer.list"},
            {P::Xkb, Qt::Key_ParenLeft, 17, 0x28, "composer.list"},
            {P::Xkb, Qt::Key_ParenLeft, 18, 0x28, "composer.quote"},
            {P::Xkb, Qt::Key_8, 17, 0x38, "composer.list"},
            {P::Windows, Qt::Key_ParenLeft, 0x09, 0x38, "composer.list"},
            {P::Windows, Qt::Key_ParenLeft, 0x0A, 0x39, "composer.quote"},
            {P::MacOS, Qt::Key_ParenLeft, 0, 0x1C, "composer.list"},
            {P::MacOS, Qt::Key_ParenRight, 0, 0x19, "composer.quote"},
        };
        for (const Press &p : presses) {
            registry.setKeyboardPlatformForTesting(p.platform);
            QKeyEvent override(QEvent::ShortcutOverride, p.key, ctrlShift,
                               p.scan, p.vk, 0);
            registry.eventFilter(&target, &override);
            QCOMPARE(registry.editorOverrideFor(p.key, ctrlShift, false),
                     QString::fromLatin1(p.action));
            QKeyEvent press(QEvent::KeyPress, p.key, ctrlShift, p.scan, p.vk, 0);
            registry.eventFilter(&target, &press);
            QCOMPARE(registry.editorActionForKey(p.key, ctrlShift),
                     QString::fromLatin1(p.action));
            // Another key or other modifiers than the recorded press do not
            // borrow its physical digit.
            QVERIFY(registry.editorActionForKey(Qt::Key_BraceLeft, ctrlShift).isEmpty());
            if (p.key != Qt::Key_8)
                QVERIFY(registry.editorActionForKey(p.key, Qt::ControlModifier)
                            .isEmpty());
            QKeyEvent release(QEvent::KeyRelease, p.key, ctrlShift, p.scan, p.vk, 0);
            registry.eventFilter(&target, &release);
            if (p.key != Qt::Key_8)
                QVERIFY(registry.editorActionForKey(p.key, ctrlShift).isEmpty());
        }
    }

    void aShiftedSymbolIsCapturedAsTheKeyQtMatchesAtRuntime()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QObject target;
        const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;
        // US xkb: "~" on the ` key, "!" on 1; German: "?" on the ß key.
        const QHash<int, int> base = { { Qt::Key_AsciiTilde, Qt::Key_QuoteLeft },
                                       { Qt::Key_Exclam, Qt::Key_1 },
                                       { Qt::Key_Question, Qt::Key_ssharp } };
        registry.setKeyMapperForTesting([&base](const QKeyEvent *e) {
            return QList<QKeyCombination>{
                QKeyCombination(e->modifiers(), Qt::Key(base.value(e->key(), e->key()))),
                QKeyCombination(e->modifiers() & ~Qt::ShiftModifier, Qt::Key(e->key())) };
        });
        const QVector<QPair<int, QString>> presses = {
            { Qt::Key_AsciiTilde, QStringLiteral("Ctrl+Shift+`") },
            { Qt::Key_Exclam, QStringLiteral("Ctrl+Shift+1") },
            { Qt::Key_Question, QStringLiteral("Ctrl+Shift+\u00DF") },
        };
        for (const auto &p : presses) {
            QKeyEvent press(QEvent::KeyPress, p.first, ctrlShift, 49, 0, 0);
            registry.eventFilter(&target, &press);
            QCOMPARE(registry.sequenceFromKeyEvent(p.first, ctrlShift), p.second);
            QKeyEvent release(QEvent::KeyRelease, p.first, ctrlShift, 49, 0, 0);
            registry.eventFilter(&target, &release);
        }
        QKeyEvent press(QEvent::KeyPress, Qt::Key_AsciiTilde, ctrlShift, 49, 0, 0);
        registry.eventFilter(&target, &press);
        QCOMPARE(registry.setBinding(QStringLiteral("nav.nextAccount"),
                                     registry.sequenceFromKeyEvent(Qt::Key_AsciiTilde,
                                                                   ctrlShift)),
                 QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("nav.nextAccount")),
                 QStringLiteral("Ctrl+Shift+`"));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_AsciiTilde, ctrlShift), QString());
        QCOMPARE(registry.setBinding(QStringLiteral("timeline.olderMessage"),
                                     QStringLiteral("Ctrl+Shift+`")), QString());
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_AsciiTilde, ctrlShift),
                 QStringLiteral("timeline.olderMessage"));
        // A letter, and a press the mapper was not asked about, stay literal.
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_Exclam, ctrlShift),
                 QStringLiteral("Ctrl+Shift+!"));
        QKeyEvent letter(QEvent::KeyPress, Qt::Key_A, ctrlShift, 38, 0, 0);
        registry.eventFilter(&target, &letter);
        QCOMPARE(registry.sequenceFromKeyEvent(Qt::Key_A, ctrlShift),
                 QStringLiteral("Ctrl+Shift+A"));
    }

    void aLiteralSymbolBindingWinsOverThePhysicalDigit()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QObject target;
        const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;
        QCOMPARE(registry.setBinding(QStringLiteral("composer.code"),
                                     QStringLiteral("Ctrl+Shift+(")),
                 QString());
        registry.setKeyboardPlatformForTesting(ShortcutRegistry::KeyboardPlatform::Xkb);
        QKeyEvent press(QEvent::KeyPress, Qt::Key_ParenLeft, ctrlShift, 17, 0x28, 0);
        registry.eventFilter(&target, &press);
        QCOMPARE(registry.editorActionForKey(Qt::Key_ParenLeft, ctrlShift),
                 QStringLiteral("composer.code"));
    }

    void anUnknownPlatformNeverTranslatesAPress()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        QObject target;
        const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;
        registry.setKeyboardPlatformForTesting(ShortcutRegistry::KeyboardPlatform::Unknown);
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Asterisk, ctrlShift, 17, 0x1C, 0);
        registry.eventFilter(&target, &press);
        QVERIFY(registry.editorActionForKey(Qt::Key_Asterisk, ctrlShift).isEmpty());
    }

    void editorActionForKeyAnswersEveryEditorBindingAndNothingElse()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);

        QCOMPARE(registry.editorActionForKey(Qt::Key_B, Qt::ControlModifier),
                 QStringLiteral("composer.bold"));
        QCOMPARE(registry.editorActionForKey(Qt::Key_I, Qt::ControlModifier),
                 QStringLiteral("composer.italic"));

        int editorRows = 0;
        for (int row = 0; row < registry.rowCount(); ++row) {
            const QModelIndex idx = registry.index(row, 0);
            if (registry.data(idx, ShortcutRegistry::ContextRole).toInt()
                != int(ShortcutRegistry::EditorContext))
                continue;
            ++editorRows;
            const QString id =
                registry.data(idx, ShortcutRegistry::IdRole).toString();
            const QString seq =
                registry.data(idx, ShortcutRegistry::CurrentSequenceRole)
                    .toString();
            if (seq.isEmpty() && paletteOnly(id))
                continue;
            const QKeySequence parsed =
                QKeySequence::fromString(seq, QKeySequence::PortableText);
            QVERIFY2(parsed.count() == 1,
                     qPrintable(QStringLiteral("unparseable: ") + seq));
            const int combo = parsed[0].toCombined();
            const int key = combo & ~int(Qt::KeyboardModifierMask);
            const int mods = combo & int(Qt::KeyboardModifierMask);
            QCOMPARE(registry.editorActionForKey(key, mods), id);
        }
        QVERIFY2(editorRows > 0, "no EditorContext rows -- the sweep is inert");

        QVERIFY(registry.editorActionForKey(Qt::Key_K, Qt::ControlModifier)
                    .isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_Q, Qt::ControlModifier)
                    .isEmpty());
        QVERIFY(registry.editorActionForKey(Qt::Key_B, Qt::NoModifier)
                    .isEmpty());
    }

    void editorActionForKeyFollowsARebind()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString error =
            registry.setBinding(QStringLiteral("composer.bold"),
                                QStringLiteral("Ctrl+Alt+B"));
        QCOMPARE(error, QString());
        QCOMPARE(registry.editorActionForKey(
                     Qt::Key_B, Qt::ControlModifier | Qt::AltModifier),
                 QStringLiteral("composer.bold"));
        QVERIFY(registry.editorActionForKey(Qt::Key_B, Qt::ControlModifier)
                    .isEmpty());
    }

    void paneActionsAreRegisteredRebindableAndConflictFree()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QStringList ids = {
            QStringLiteral("pane.focusNext"),
            QStringLiteral("pane.focusPrevious"),
            QStringLiteral("pane.close"),
            QStringLiteral("pane.openInNew"),
        };
        for (const QString &id : ids) {
            QVERIFY2(!roleFor(registry, id, ShortcutRegistry::DescriptionRole)
                          .isEmpty(), qPrintable(id));
            QCOMPARE(roleFor(registry, id, ShortcutRegistry::ContextRole),
                     QString::number(int(ShortcutRegistry::GlobalContext)));
        }
        QCOMPARE(registry.defaultSequenceFor(QStringLiteral("pane.focusNext")),
                 QStringLiteral("Ctrl+F6"));
        QCOMPARE(registry.defaultSequenceFor(QStringLiteral("pane.focusPrevious")),
                 QStringLiteral("Ctrl+Shift+F6"));
        QCOMPARE(registry.defaultSequenceFor(QStringLiteral("pane.close")),
                 QString());
        QCOMPARE(registry.defaultSequenceFor(QStringLiteral("pane.openInNew")),
                 QString());
        QCOMPARE(registry.conflictCount(), 0);

        QCOMPARE(registry.setBinding(QStringLiteral("pane.focusNext"),
                                     QStringLiteral("Ctrl+F7")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("pane.focusNext")),
                 QStringLiteral("Ctrl+F7"));
        QVERIFY(!registry.validationError(QStringLiteral("pane.focusPrevious"),
                                          QStringLiteral("Ctrl+F7")).isEmpty());
        QCOMPARE(registry.setBinding(QStringLiteral("pane.close"),
                                     QStringLiteral("Ctrl+Alt+F6")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("pane.close")),
                 QStringLiteral("Ctrl+Alt+F6"));
        QCOMPARE(registry.setBinding(QStringLiteral("pane.openInNew"),
                                     QStringLiteral("Ctrl+Meta+F6")), QString());
        QCOMPARE(registry.sequenceFor(QStringLiteral("pane.openInNew")),
                 QKeySequence(QKeyCombination(Qt::ControlModifier | Qt::MetaModifier,
                                              Qt::Key_F6))
                     .toString(QKeySequence::PortableText));
        QCOMPARE(registry.conflictCount(), 0);

        registry.resetAll();
        QCOMPARE(registry.sequenceFor(QStringLiteral("pane.focusNext")),
                 QStringLiteral("Ctrl+F6"));
        QCOMPARE(registry.sequenceFor(QStringLiteral("pane.close")), QString());
    }

    void vimActionsAreScopedToTheirModes()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        const QString insert = QStringLiteral("composer.vimInsertEscape");
        const QString normal = QStringLiteral("composer.vimNormalEscape");
        const QString selection = QStringLiteral("timeline.focusComposerFromSelection");

        QCOMPARE(registry.defaultSequenceFor(insert), QStringLiteral("Esc"));
        QCOMPARE(registry.defaultSequenceFor(normal), QStringLiteral("Esc"));
        QCOMPARE(registry.defaultSequenceFor(selection), QStringLiteral("Esc"));
        QCOMPARE(roleFor(registry, insert, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::ComposerInsertContext)));
        QCOMPARE(roleFor(registry, normal, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::ComposerNormalContext)));
        QCOMPARE(roleFor(registry, selection, ShortcutRegistry::ContextRole),
                 QString::number(int(ShortcutRegistry::MessageSelectionContext)));
        QCOMPARE(registry.messageSelectionActionForKey(Qt::Key_Escape,
                                                       Qt::NoModifier),
                 selection);
        QVERIFY(registry.isReserved(QStringLiteral("Esc")));
        QCOMPARE(registry.validationError(selection, QStringLiteral("Esc")),
                 QString());
        QCOMPARE(registry.validationError(insert, QStringLiteral("Esc")),
                 QString());
        QCOMPARE(registry.conflictCount(), 0);

        // Insert and Normal are exclusive, so one key may do both jobs.
        QCOMPARE(registry.setBinding(insert, QStringLiteral("Ctrl+[")),
                 QString());
        QCOMPARE(registry.setBinding(normal, QStringLiteral("Ctrl+[")),
                 QString());
        QCOMPARE(registry.sequenceFor(insert), QStringLiteral("Ctrl+["));
        QCOMPARE(registry.sequenceFor(normal), QStringLiteral("Ctrl+["));
        QCOMPARE(registry.conflictCount(), 0);

        // The modes are exclusive, so the same key is still allowed there.
        QCOMPARE(registry.setBinding(normal, QStringLiteral("Ctrl+]")),
                 QString());
        QCOMPARE(registry.validationError(insert, QStringLiteral("Ctrl+]")),
                 QString());

        // Only Insert supports the two-key entry sequence.
        QCOMPARE(registry.validationError(insert, QStringLiteral("J, K")),
                 QString());
        QVERIFY(!registry.validationError(normal, QStringLiteral("J, K"))
                     .isEmpty());
        QCOMPARE(registry.sequenceChords(QStringLiteral("J, K")),
                 (QStringList{ QStringLiteral("J"), QStringLiteral("K") }));

        // A Global binding is shadowed by the composer, not a conflict.
        QCOMPARE(registry.setBinding(
                     insert, registry.sequenceFor(QStringLiteral("room.find"))),
                 QString());
        QCOMPARE(registry.conflictCount(), 0);

        // The non-Vim editor is the same surface, so it does conflict.
        QCOMPARE(registry.setBinding(QStringLiteral("composer.code"),
                                     QStringLiteral("Ctrl+Alt+B")), QString());
        QVERIFY(!registry.validationError(insert, QStringLiteral("Ctrl+Alt+B"))
                     .isEmpty());
        QVERIFY(!registry.validationError(normal, QStringLiteral("Ctrl+Alt+B"))
                     .isEmpty());
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_GUILESS_MAIN(ShortcutRegistryTest)
#include "ShortcutRegistryTest.moc"
