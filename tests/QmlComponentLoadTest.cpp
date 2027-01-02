// Every component in this list must actually load.
//
// A load-time QML error (such as assigning `font.families`) is invisible to
// qmlformat, qmlcachegen and source-text contract scans, and makes the
// component and every parent unavailable.
//
// # Adding a component
//
// Put its name in kComponents. If it cannot load standalone (it needs a
// required property, a parent, or is a delegate), list it in kNotLoadable
// with the reason rather than leaving it out silently.
//
// # This proves loading, not correctness
//
// A failure inside a `Loader`'s `sourceComponent` still leaves the root
// loading fine.

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QDir>
#include <QFile>
#include <QtTest/QtTest>

#include "app/AppController.h"
#include "app/ModerationQueueController.h"
#include "app/SettingsManager.h"
#include "matrix/MatrixClient.h"
#include "auth/AccountManager.h"
#include "auth/AuthManager.h"
#include "models/RoomListModel.h"
#include "models/SpaceChannelModel.h"
#include "spaces/RailLayoutStore.h"

#include <memory>

namespace {

class ModerationQueueFakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

    quint64 spaceCommunityAction(const QString &room, const QString &action,
                                 const QVariantMap &payload) override
    {
        lastRoom = room;
        lastAction = action;
        lastPayload = payload;
        return ++counter;
    }
    void finish(bool ok, const QVariantMap &result)
    {
        Q_EMIT spaceCommunityFinished(counter, lastRoom, lastAction, ok, result);
    }
    QString lastRoom;
    QString lastAction;
    QVariantMap lastPayload;
    quint64 counter = 0;
};

constexpr const char *kComponents[] = {
    "SelectionBar",
    "SelectionBarAction",
    "ComposerCover",
    "StickerPackEditor",
    "QrLoginDialog",
    "AboutToolsSection",
    "DeveloperToolsSection",
    "UserClientsInfo",
    "LogExportCard",
    "UpdatesSettingsSection",
    "PolicyListDialog",
    "ModerationQueueDialog",
    "RoomCard",
    "CreateCardDialog",
    "AddWidgetDialog",
    "MemberProfilePopover",
    "SpaceColourDialog",
    "CallPipWindow",
    "CallDeviceMenu",
    "CallDeviceSettings",
    "CallPreflightPanel",
    "CallQualitySettings",
    "NotificationRulesSettings",
    "AudioLevelBar",
    "NoiseSuppressionSelector",
    "GameActivitySettings",
    "MusicActivitySettings",
    "ShareAudioAppList",
    "ShareAudioAppsDialog",
    "CallShareOptionsMenu",
    "SoftwareVideoNotice",
    "ScreenSharePicker",
    "MediaBrowser",
    "ContextView",
    "ForwardSelectionDialog",
    "EmojiCompletionPopup",
    "StreamInfoOverlay",
    "CallStage",
    "CallCaptions",
    "SettingsScreen",
    "RoomInfoPanel",
    "JoinRequestList",
    "HiddenEventLines",
    "GifPicker",
    "StickerPicker",
    "PackChipStrip",
    "EmojiPicker",
    "QuickSwitcher",
    "MessageSearchDialog",
    "ReportDialog",
    "MessageBacklinksDialog",
    "SavedMessagesPanel",
    "SearchIndexEmptyState",
    "ThemeEditorDialog",
    "IncomingCallPrompt",
    "PromptCard",
    "EncryptionBrokenPrompt",
    "IndexAllPrompt",
    "BackgroundSyncPrompt",
    "CallHeaderBar",
    "CallFormatMenu",
    "LegacyCallVideo",
    "ActivityCenterPanel",
    "OutboxList",
    "ScratchpadPanel",
    "JumpToDateDialog",
    "WidgetOpenSheet",
    "HomePane",
    "CollapsedEmbedRow",
    "LinkMediaCard",
    "ImageGroupToggle",
    "SelectionHold",
    "TextFileViewer",
    "RowGeometryTrace",
    "MessageFoldToggle",
    "ThreadFormatBar",
    "SpaceLobby",
    "SpacePlacement",
    "SpaceMemberActionDialog",
    "RoomCloseDialog",
    "ChangePasswordSection",
    "PhotoMetadataSetting",
    "StickerPacksSettings",
    "RoomPackCreateRow",
    "RoomKeyExportSection",
    "TopicText",
    "VoiceMiniPlayer",
    "VoicePlayerBar",
    "VoiceSeekBar",
    "VoiceSpeedChip",
    "MediaDownloadProgress",
    "DownloadsCard",
    "PaneDownloadsCard",
    "NativeFileDialog",
    "FileChooserDialog",
    "RoomListSortMenu",
    "RecoveryKeyEntry",
    "RecoveryCenterSection",
    "CrossSigningSetupCard",
    "VerifySessionPrompt",
    "ChatBackdrop",
    "ThemedSurface",
    "ChatBackgroundEditor",
    "ChatBackgroundSettings",
    "SettingsBackupSection",
    "MediaPreviewSettings",
    "NetworkRouteSettings",
    "GradientEditor",
    "ThemeEditorButton",
    "ThemeEditorCheckBox",
    "ThemeEditorField",
    "ThemeEditorScrollBar",
    "ThemeEditorSegments",
    "ThemeLevelSwitch",
    "ThemeToast",
    "ThemeLinkRow",
    "ThemeSimplePanel",
    "ThemePresetPrompt",
    "ThemePopover",
    "ThemeMenuPanel",
    "ThemeSharePanel",
    "ThemeReadabilityPanel",
    "ChatBackgroundDialog",
    "SettingsPercentBox",
    "SettingsNeedsBadge",
    "SwitchTrack",
    "SettingsSwitch",
    "SettingsCheckBox",
    "SettingsHint",
    "SettingsChoiceRow",
    "SettingsNavGroupLabel",
    "SettingsButton",
    "SettingsCard",
    "SettingsComboBox",
    "SettingsEditField",
    "SettingsFocusRing",
    "SettingsHeading",
    "SettingsLabel",
    "SettingsRadioGroup",
    "SettingsSeparator",
    "SettingsSlider",
    "SettingsSwitchRow",
    "SettingsTextField",
    "SettingsNavOutline",
    "BadgeNumber",
    "LeaveRoomConfirmDialog",
    "WorkspacePanes",
    "PaneUnavailable",
    "WorkspaceNameDialog",
    "WorkspaceDeleteDialog",
    "InvitePreviewCard",
    "ReportDialog",
    "LabsConcurrentAccountsCard",
    "LocalAiSettings",
    "LocalAiResultBlock",
    "LocalAiResultLoaders",
    "LocalAiTranslationResultBar",
    "SummaryCard",
    "AccountActivityBadge",
    "AccountActivityFeed",
    "UnifiedInboxSection",
    "CatchUpCard",
    "FollowUpsList",
    "CallAgendaPanel",
    "AutomationPanel",
};

struct Excluded { const char *name; const char *why; };
constexpr Excluded kNotLoadable[] = {
    { "LocalAiCapabilityCard",
      "requires a capability supplied by LocalAiSettings; LocalAiSettingsQmlTest loads it there" },
    { "LocalAiTranscriptionOptions",
      "requires its owning capability card; LocalAiSettingsQmlTest loads the model picker" },
    { "LocalAiOcrOptions",
      "requires its owning capability card; LocalAiSettingsQmlTest loads the language picker" },
    { "LocalAiTranslationOptions",
      "requires its owning capability card; LocalAiTranslationQmlTest loads it there" },
    { "LocalAiDictationOptions",
      "requires its owning capability card; LocalAiSettingsQmlTest covers shared speech models" },
    { "MessageDelegate", "a timeline delegate: required properties come from "
                         "the model, and TimelinePaneQmlTest drives it for real" },
    { "MediaBrowserTile", "a GridView delegate with required properties" },
    { "MediaBrowserRow", "a ListView delegate with required properties" },
    { "RoomDelegate", "a room-list delegate with required properties" },
    { "CallParticipantTile", "a call-grid delegate; CallUiContractTest covers it" },
    { "Main", "the application window; StartupSessionTest loads it" },
};

struct PackEditorFixture
{
    QQmlApplicationEngine engine;
    std::unique_ptr<QObject> root;
    QObject *editor = nullptr;
    QQuickItem *content = nullptr;

    void open()
    {
        QQmlComponent component(&engine);
        component.setData(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 700; height: 760
    visible: true
    property QtObject app: QtObject { function defaultFileDialogFolder() { return "" } }
    property alias editor: ed
    StickerPackEditor {
        id: ed
        stickers: QtObject {
            signal transferFinished(string kind, bool ok, string category, int added, int skipped, int failed, string name)
            signal migrationFinished(bool ok, string category, var detail)
            signal editFinished(bool ok, string category, string shortcode)
            property string editorPackId: ""
            property bool editing: false
            property bool transferring: false
            property string transferKind: ""
            property int transferDone: 0
            property int transferTotal: 4
            property int cancelCalls: 0
            property bool migrating: false
            property int revision: 0
            property var editorImages: ListModel {}
            function packInfo(id) { return ({ namespace: "stable" }) }
            function packImageMap(id) { return ({}) }
            function comparePack(id, base) { return ({ any: false }) }
            function failedUploadCount() { return 2 }
            function shareLink(id) { return "matrix.to-link" }
            function copyShareText(id) { return true }
            function removePack(id) {}
            function deletePack(id) {}
            function cancelTransfer() {
                ++cancelCalls
                finishExport(false, "cancelled")
            }
            function finishExport(ok, category) {
                transferring = false
                transferKind = ""
                transferFinished("export", ok, category, ok ? transferTotal : 0, 0, 0, "Cats")
            }
            function transferMessage(kind, ok, category, added, skipped, failed, name) {
                return ok ? "Saved " + added : "Result " + category
            }
        }
    }
}
)QML", QUrl());
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        root.reset(component.create());
        QVERIFY(root);
        editor = root->property("editor").value<QObject *>();
        QVERIFY(editor);

        QVERIFY(QMetaObject::invokeMethod(
            editor, "openFor", Q_ARG(QVariant, QStringLiteral("room:!r:example.org:")),
            Q_ARG(QVariant, QStringLiteral("Cats")), Q_ARG(QVariant, true)));
        QTRY_VERIFY(editor->property("opened").toBool());

        content = editor->property("contentItem").value<QQuickItem *>();
    }
};

}

class QmlComponentLoadTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void theOfflinePackControllerIsExposedToQml()
    {
        AppController controller(AppController::MockBackend);
        QObject *packs =
            controller.property("offlinePacks").value<QObject *>();
        QVERIFY2(packs, "the offline pack controller is not exposed to QML");
        QVERIFY(packs->property("available").isValid());
        QVERIFY(packs->property("packs").toList().isEmpty());
    }

    void everyPackEditorActionStaysInsideTheDialogWhileConfirming()
    {
        PackEditorFixture fixture;
        fixture.open();
        auto *content = fixture.content;
        auto *editor = fixture.editor;
        QVERIFY(content);
        const QStringList states = { QString(), QStringLiteral("confirmingDelete"),
                                     QStringLiteral("confirmingRemove") };
        for (const QString &state : states) {
            editor->setProperty("confirmingDelete", state == QLatin1String("confirmingDelete"));
            editor->setProperty("confirmingRemove", state == QLatin1String("confirmingRemove"));
            QTest::qWait(50);
            int checked = 0;
            for (QQuickItem *item : content->findChildren<QQuickItem *>()) {
                const QString name = item->objectName();
                if (!name.startsWith(QLatin1String("stickerPack"))
                    || !name.endsWith(QLatin1String("Button")) || !item->isVisible())
                    continue;
                ++checked;
                const QRectF box = item->mapRectToItem(
                    content, QRectF(0, 0, item->width(), item->height()));
                QVERIFY2(box.left() >= -0.5 && box.right() <= content->width() + 0.5
                             && box.top() >= -0.5 && box.bottom() <= content->height() + 0.5,
                         qPrintable(QStringLiteral("%1 leaves the dialog (state '%2'): %3,%4 %5x%6 in %7x%8")
                                        .arg(name, state).arg(box.x()).arg(box.y())
                                        .arg(box.width()).arg(box.height())
                                        .arg(content->width()).arg(content->height())));
            }
            QVERIFY2(checked >= 5, "the editor's action buttons were not found");
        }
        QVERIFY2(content->findChild<QQuickItem *>(QStringLiteral("stickerPackRemoveButton")),
                 "a manageable room pack has no Remove pack button");
    }

    void packEditorShowsExportProgressAndResult_data()
    {
        QTest::addColumn<QString>("category");
        QTest::newRow("cancel") << QStringLiteral("cancelled");
        QTest::newRow("archive-limit") << QStringLiteral("too_large");
        QTest::newRow("success") << QString();
    }

    void packEditorShowsExportProgressAndResult()
    {
        QFETCH(QString, category);
        PackEditorFixture fixture;
        fixture.open();
        QVERIFY(fixture.content);
        auto *manager = fixture.editor->property("stickers").value<QObject *>();
        QVERIFY(manager);
        auto *progress = fixture.content->findChild<QQuickItem *>("stickerPackExportProgress");
        auto *cancel = fixture.content->findChild<QQuickItem *>("stickerPackCancelExportButton");
        auto *notice = fixture.content->findChild<QQuickItem *>("stickerPackEditorNotice");
        QVERIFY(progress && cancel && notice);
        QVERIFY(!progress->isVisible() && !cancel->isVisible());
        manager->setProperty("transferKind", "import");
        manager->setProperty("transferring", true);
        QVERIFY(!progress->isVisible() && !cancel->isVisible());
        manager->setProperty("transferring", false);
        manager->setProperty("transferKind", "export");
        manager->setProperty("transferring", true);
        QTRY_VERIFY(progress->isVisible() && cancel->isVisible() && cancel->isEnabled());
        QCOMPARE(progress->property("to").toInt(), 4);
        QCOMPARE(progress->property("value").toInt(), 0);
        manager->setProperty("transferDone", 2);
        QTRY_COMPARE(progress->property("value").toInt(), 2);

        const bool cancelled = category == QLatin1String("cancelled");
        if (cancelled) {
            auto *window = cancel->window();
            QVERIFY(window && QTest::qWaitForWindowExposed(window));
            cancel->parentItem()->ensurePolished();
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                              cancel->mapToScene(cancel->boundingRect().center()).toPoint());
        } else {
            QVERIFY(QMetaObject::invokeMethod(manager, "finishExport",
                                              Q_ARG(QVariant, category.isEmpty()),
                                              Q_ARG(QVariant, category)));
        }
        QCOMPARE(manager->property("cancelCalls").toInt(), cancelled ? 1 : 0);
        QTRY_VERIFY(!progress->isVisible() && !cancel->isVisible() && notice->isVisible());
        QCOMPARE(notice->property("text").toString(), category.isEmpty()
                 ? QStringLiteral("Saved 4") : QStringLiteral("Result ") + category);
        QCOMPARE(fixture.editor->property("noticeIsError").toBool(),
                 !category.isEmpty() && !cancelled);
    }

    void packEditorCancelsABulkUpload()
    {
        PackEditorFixture fixture;
        fixture.open();
        QVERIFY(fixture.content);
        auto *manager = fixture.editor->property("stickers").value<QObject *>();
        QVERIFY(manager);
        auto *progress = fixture.content->findChild<QQuickItem *>("stickerPackExportProgress");
        auto *cancel = fixture.content->findChild<QQuickItem *>("stickerPackCancelExportButton");
        QVERIFY(progress && cancel);
        manager->setProperty("transferKind", "upload");
        manager->setProperty("transferDone", 1);
        manager->setProperty("transferring", true);
        QTRY_VERIFY(progress->isVisible() && cancel->isVisible() && cancel->isEnabled());
        QCOMPARE(progress->property("value").toInt(), 1);
        bool labelled = false;
        for (QQuickItem *item : fixture.content->findChildren<QQuickItem *>())
            labelled = labelled
                || (item->isVisible()
                    && item->property("text").toString() == QStringLiteral("Adding images (1 of 4)"));
        QVERIFY(labelled);

        auto *window = cancel->window();
        QVERIFY(window && QTest::qWaitForWindowExposed(window));
        cancel->parentItem()->ensurePolished();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          cancel->mapToScene(cancel->boundingRect().center()).toPoint());
        QCOMPARE(manager->property("cancelCalls").toInt(), 1);
    }

    void moderationQueueDialogShowsAStaleBanRefusal()
    {
        ModerationQueueFakeClient client;
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        auto *queue = controller.moderationQueue();
        QVERIFY(queue);
        queue->setClient(&client);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &error : errors)
                        warnings << error.toString();
                });
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 800
    height: 600
    visible: true
    property alias queueDialog: dlg
    ModerationQueueDialog { id: dlg }
}
)QML"), QUrl(QStringLiteral("qrc:/moderationqueuetest.qml")));
        QVERIFY2(component.errors().isEmpty(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window && QTest::qWaitForWindowExposed(window));
        auto *dialog = owner->property("queueDialog").value<QObject *>();
        QVERIFY(dialog);

        QVERIFY(QMetaObject::invokeMethod(dialog, "openFor",
                                          Q_ARG(QVariant, QStringLiteral("!room:example.org")),
                                          Q_ARG(QVariant, QStringLiteral("ModRoom"))));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(client.lastAction, QStringLiteral("mod_cases"));
        const QVariantMap spam{
            {QStringLiteral("user"), QStringLiteral("@spam:evil.org")},
            {QStringLiteral("status"), QStringLiteral("open")},
            {QStringLiteral("evidence"), QVariantList{QVariantMap{
                {QStringLiteral("list"), QStringLiteral("!list:example.org")},
                {QStringLiteral("kind"), QStringLiteral("user")},
                {QStringLiteral("entity"), QStringLiteral("@spam:evil.org")},
                {QStringLiteral("reason"), QStringLiteral("spam")}}}}};
        client.finish(true, {{QStringLiteral("cases"), QVariantList{spam}},
                             {QStringLiteral("can_ban"), true},
                             {QStringLiteral("lists"), 1}});
        QTRY_COMPARE(queue->cases().size(), 1);

        QVERIFY(queue->requestBan(QStringLiteral("@spam:evil.org")));
        QVERIFY(queue->confirmBan(QStringLiteral("@spam:evil.org"), QStringLiteral("spam")));
        // The covering rule was removed while the queue was open: Rust refuses.
        client.finish(false, {{QStringLiteral("category"), QStringLiteral("stale")}});
        QCOMPARE(client.lastAction, QStringLiteral("mod_cases"));
        client.finish(true, {{QStringLiteral("cases"), QVariantList{}},
                             {QStringLiteral("can_ban"), true},
                             {QStringLiteral("lists"), 1}});
        QTRY_VERIFY(queue->cases().isEmpty());

        auto findByName = [](auto &&self, QQuickItem *node, const QString &name) -> QQuickItem * {
            if (node->objectName() == name)
                return node;
            for (auto *child : node->childItems())
                if (auto *found = self(self, child, name))
                    return found;
            return nullptr;
        };
        QQuickItem *label = findByName(findByName, window->contentItem(),
                                       QStringLiteral("moderationQueueMessage"));
        if (!label)
            label = dialog->findChild<QQuickItem *>(QStringLiteral("moderationQueueMessage"));
        if (!label)
            for (QQuickItem *item : owner->findChildren<QQuickItem *>())
                if (item->objectName() == QStringLiteral("moderationQueueMessage")) {
                    label = item;
                    break;
                }
        QVERIFY2(label, "the queue dialog lost its status/message label");
        QTRY_VERIFY(label->isVisible());
        QTRY_VERIFY(label->property("text").toString()
                        .contains(QStringLiteral("no followed list")));
        for (const QString &warning : warnings)
            QVERIFY2(!warning.contains(QStringLiteral("Binding loop")), qPrintable(warning));
    }

    void streamInfoPollsOnlyWhileTheSurfaceIsVisible()
    {
        QQmlApplicationEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    width: 480; height: 320
    visible: false
    property alias requests: fake.requests
    property alias resets: fake.resets
    QtObject {
        id: fake
        property bool streamInfoVisible: true
        property int requests: 0
        property int resets: 0
        function refreshStreamInfo() { ++requests }
        function resetStreamInfoRates() { ++resets }
    }
    StreamInfoOverlay { anchors.fill: parent; controller: fake }
}
)QML", QUrl());
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.create());
        QVERIFY(root);
        QQuickWindow window;
        window.resize(480, 320);
        auto *item = qobject_cast<QQuickItem *>(root.get());
        QVERIFY(item);
        item->setParentItem(window.contentItem());
        window.show();
        QTest::qWait(30);
        QCOMPARE(root->property("requests").toInt(), 0);
        root->setProperty("visible", true);
        QTRY_VERIFY(root->property("requests").toInt() >= 2);
        QCOMPARE(root->property("resets").toInt(), 1);
        root->setProperty("visible", false);
        const int before = root->property("requests").toInt();
        QTest::qWait(1150);
        QCOMPARE(root->property("requests").toInt(), before);
        root->setProperty("visible", true);
        QCOMPARE(root->property("resets").toInt(), 2);
        QVERIFY(root->property("requests").toInt() > before);
        item->setParentItem(nullptr);
    }

    void streamInfoPopulatedDelegateLoadsAsPlainText()
    {
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &error : errors) warnings << error.toString();
                });
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("StreamInfoOverlay"));
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        const QVariantMap track{
            {"participant", "<b>Alice</b>"}, {"outgoing", true}, {"screen", true},
            {"codec", "VP8"}, {"encoder", "vp8enc"}, {"source", "pipewiresrc"},
            {"scaling", "GPU"}, {"width", 1920}, {"height", 1080},
            {"fps", 30.0}, {"kbps", 1200.0}, {"packets", 120},
            {"encrypted", true}, {"decrypted", 0}, {"dropped", 0}};
        std::unique_ptr<QObject> root(component.createWithInitialProperties(
            {{"stats", QVariantList{track}}, {"width", 460}, {"height", 300}}));
        QVERIFY(root);
        QQuickWindow window;
        window.resize(480, 320);
        auto *item = qobject_cast<QQuickItem *>(root.get());
        QVERIFY(item);
        item->setParentItem(window.contentItem());
        window.show();
        QTest::qWait(30);
        auto findRow = [](auto &&self, QQuickItem *node) -> QQuickItem * {
            if (node->objectName() == QStringLiteral("streamInfoRow")) return node;
            for (auto *child : node->childItems())
                if (auto *found = self(self, child)) return found;
            return nullptr;
        };
        QQuickItem *row = findRow(findRow, item);
        QVERIFY2(row, qPrintable(warnings.join('\n')));
        const QString text = row->property("text").toString();
        QVERIFY(text.contains(QStringLiteral("<b>Alice</b>")));
        QVERIFY(text.contains(QStringLiteral("1920")));
        QVERIFY(text.contains(QStringLiteral("vp8enc")));
        QCOMPARE(row->property("textFormat").toInt(), 0);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        item->setParentItem(nullptr);
    }

    void streamInfoNamesLossAndRecoveryPerTrack()
    {
        QQmlApplicationEngine engine;
        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("StreamInfoOverlay"));
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        const QVariantMap received{
            {"participant", "Bob"}, {"outgoing", false}, {"screen", true},
            {"codec", "VP8"}, {"encoder", "vp8dec"}, {"width", 1920}, {"height", 1080},
            {"fps", 30.0}, {"kbps", 2900.0}, {"packets", 9000}, {"lost", 7},
            {"nack", 12}, {"jitterMs", 0.75}, {"keyframes", 4},
            {"keyframeRequests", 3}, {"encrypted", true}, {"decrypted", 900},
            {"dropped", 0}};
        const QVariantMap sent{
            {"participant", "You"}, {"outgoing", true}, {"screen", true},
            {"codec", "VP8"}, {"encoder", "vp8enc"}, {"source", "ximagesrc"},
            {"scaling", "CPU"}, {"width", 1920}, {"height", 1080}, {"fps", 30.0},
            {"kbps", 3000.0}, {"packets", 500}, {"keyframes", 9},
            {"keyframeRequests", 2}, {"encrypted", true}};
        std::unique_ptr<QObject> root(component.createWithInitialProperties(
            {{"stats", QVariantList{received, sent}}, {"width", 460}, {"height", 400}}));
        QVERIFY(root);
        QQuickWindow window;
        window.resize(480, 420);
        auto *item = qobject_cast<QQuickItem *>(root.get());
        item->setParentItem(window.contentItem());
        window.show();
        QTest::qWait(30);
        QStringList rows;
        auto collect = [&rows](auto &&self, QQuickItem *node) -> void {
            if (node->objectName() == QStringLiteral("streamInfoRow"))
                rows << node->property("text").toString();
            for (auto *child : node->childItems()) self(self, child);
        };
        collect(collect, item);
        QCOMPARE(rows.size(), 2);
        QVERIFY2(rows[0].contains(QStringLiteral("Decoder: vp8dec · RTP packets: 9000 · Lost: 7 · Jitter: 0.8 ms")),
                 qPrintable(rows[0]));
        QVERIFY2(rows[0].contains(QStringLiteral("Keyframes: 4 · Keyframes asked for: 3 · Resend requests: 12")),
                 qPrintable(rows[0]));
        QVERIFY2(rows[1].contains(QStringLiteral("RTP packets sent: — · Lost on the way to the server: —")),
                 qPrintable(rows[1]));
        QVERIFY2(rows[1].contains(QStringLiteral("Keyframes encoded: 9 · Keyframe requests: 2 · Resend requests: —")),
                 qPrintable(rows[1]));
        item->setParentItem(nullptr);
    }

    void streamInfoHealthExplainsFailuresAndOffersScopedAction()
    {
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &error : errors) warnings << error.toString();
                });
        QQmlComponent fakeComponent(&engine);
        fakeComponent.setData(R"QML(
import QtQuick
QtObject {
    property bool streamInfoVisible: false
    property int unmutes: 0
    function setMicrophoneMuted(value) { if (!value) ++unmutes }
    function callHealthReport() { return "sanitized report" }
}
)QML", QUrl());
        QTRY_VERIFY(fakeComponent.status() != QQmlComponent::Loading);
        QVERIFY2(fakeComponent.isReady(), qPrintable(fakeComponent.errorString()));
        std::unique_ptr<QObject> fake(fakeComponent.create());
        QVERIFY(fake);

        QQmlComponent component(&engine);
        component.loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("StreamInfoOverlay"));
        QTRY_VERIFY(component.status() != QQmlComponent::Loading);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        const QVariantList health{
            QVariantMap{{"direction", "outgoing"}, {"state", "muted"},
                        {"label", "Your microphone is muted, so no one can hear you."},
                        {"action", "unmute"}, {"actionLabel", "Unmute"},
                        {"detail", "Mute is on for this call."}},
            QVariantMap{{"direction", "incoming"}, {"state", "no_key"},
                        {"label", "Media from Bob can't be decrypted because this device doesn't have the call key."},
                        {"action", "copy_diagnostics"},
                        {"actionLabel", "Copy diagnostics"},
                        {"detail", "This is a key distribution problem."}},
        };
        std::unique_ptr<QObject> root(component.createWithInitialProperties(
            {{"health", health}, {"stats", QVariantList{}},
             {"controller", QVariant::fromValue(fake.get())},
             {"width", 460}, {"height", 400}}));
        QVERIFY(root);
        QQuickWindow window;
        window.resize(480, 420);
        auto *item = qobject_cast<QQuickItem *>(root.get());
        QVERIFY(item);
        item->setParentItem(window.contentItem());
        window.show();
        QTest::qWait(30);

        QList<QQuickItem *> rows;
        QList<QQuickItem *> labels;
        QList<QQuickItem *> actions;
        auto collect = [&](auto &&self, QQuickItem *node) -> void {
            if (node->objectName() == QStringLiteral("streamHealthRow"))
                rows << node;
            else if (node->objectName() == QStringLiteral("streamHealthLabel"))
                labels << node;
            else if (node->objectName() == QStringLiteral("streamHealthAction"))
                actions << node;
            for (auto *child : node->childItems()) self(self, child);
        };
        collect(collect, item);
        QCOMPARE(rows.size(), 2);
        QCOMPARE(labels.size(), 2);
        QCOMPARE(actions.size(), 2);
        const QString first = labels[0]->property("text").toString();
        const QString second = labels[1]->property("text").toString();
        QVERIFY2(first.contains(QStringLiteral("mic")), qPrintable(first));
        QVERIFY2(second.contains(QStringLiteral("call key")), qPrintable(second));
        QCOMPARE(labels[0]->property("textFormat").toInt(), 0);
        QCOMPARE(labels[1]->property("textFormat").toInt(), 0);
        QCOMPARE(actions[0]->property("text").toString(),
                 QStringLiteral("Unmute"));
        QCOMPARE(actions[1]->property("text").toString(),
                 QStringLiteral("Copy diagnostics"));
        QMetaObject::invokeMethod(actions[0], "clicked");
        QCOMPARE(fake->property("unmutes").toInt(), 1);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        item->setParentItem(nullptr);
    }

    void everyListedComponentLoads_data()
    {
        QTest::addColumn<QString>("component");
        for (const char *name : kComponents)
            QTest::newRow(name) << QString::fromUtf8(name);
    }

    void everyListedComponentLoads()
    {
        QFETCH(QString, component);

        // A logged-in mock controller: most of these read `app.<something>`
        // in a creation-time binding, and a null model there is its own
        // class of load failure.
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QStringList warnings;
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const QQmlError &e : errors)
                        warnings << e.toString();
                });
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"), component);
        if (createdSpy.isEmpty())
            QVERIFY2(createdSpy.wait(8000),
                     qPrintable(component + QStringLiteral(
                         " never finished loading")));

        QObject *root = createdSpy.at(0).at(0).value<QObject *>();
        QVERIFY2(root != nullptr,
                 qPrintable(component + QStringLiteral(
                     ".qml failed to load — the qWarning above names the "
                     "property or type that does not exist")));

        for (const QString &warning : warnings) {
            QVERIFY2(!warning.contains(QStringLiteral("Binding loop")),
                     qPrintable(component + QStringLiteral(": ") + warning));
        }
    }

    void aRelaxedPolicyIsNotShownAsStrictEligibility()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("SettingsScreen"));
        QTRY_VERIFY(!engine.rootObjects().isEmpty());
        QObject *root = engine.rootObjects().constFirst();

        const auto label = [&](const char *state) {
            QQmlExpression expr(
                qmlContext(root), root,
                QStringLiteral("qsTr(\"Strict trust: %1\").arg("
                               "sessionFactText(\"policy\", \"")
                    + QLatin1String(state) + QStringLiteral("\"))"));
            const QVariant value = expr.evaluate();
            if (expr.hasError())
                qWarning("%s", qPrintable(expr.error().toString()));
            return value.toString();
        };
        QCOMPARE(label("not_required"), QStringLiteral("Strict trust: Not required"));
        QCOMPARE(label("included"), QStringLiteral("Strict trust: Included"));
        QCOMPARE(label("excluded"), QStringLiteral("Strict trust: Not included"));
        QCOMPARE(label("unknown"), QStringLiteral("Strict trust: Unknown"));
    }

    void theHomePaneResolvesItsGreetingWithoutABindingLoop()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        const QString uid = QStringLiteral("@alice:mock.local");
        controller.settings()->setSecretStore(nullptr);
        controller.settings()->saveSession(QStringLiteral("https://mock.local"),
                                           uid, QStringLiteral("MOCKDEV"),
                                           QString());
        const auto forgetAccount = qScopeGuard([&controller, &uid] {
            controller.accounts()->removeAccount(uid);
        });
        QCOMPARE(controller.accounts()->activeUserId(), uid);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const QQmlError &e : errors)
                        warnings << e.toString();
                });
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("HomePane"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(8000));
        QObject *root = createdSpy.at(0).at(0).value<QObject *>();
        QVERIFY(root != nullptr);

        QCOMPARE(root->property("activeUserId").toString(), uid);
        QCOMPARE(root->property("displayName").toString(),
                 QStringLiteral("alice"));
        QCoreApplication::processEvents();

        for (const QString &warning : warnings) {
            QVERIFY2(!warning.contains(QStringLiteral("Binding loop")),
                     qPrintable(warning));
        }
    }

    void roomInfoMemberSectionsAreNotInsideTheAdminBlock()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("RoomInfoPanel"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(8000));
        QObject *root = createdSpy.at(0).at(0).value<QObject *>();
        QVERIFY(root != nullptr);

        auto *adminBlock =
            root->findChild<QQuickItem *>(QStringLiteral("roomAdminBlock"));
        QVERIFY2(adminBlock, "roomAdminBlock is gone: re-point this test at "
                             "whatever now gates the admin-only controls");

        int checked = 0;
        for (const QString &name : { QStringLiteral("roomProfileSection"),
                                     QStringLiteral("roomChatBackgroundEditor") }) {
            auto *section = root->findChild<QQuickItem *>(name);
            QVERIFY2(section, qPrintable(name + QStringLiteral(" not found")));
            for (QQuickItem *p = section->parentItem(); p; p = p->parentItem()) {
                QVERIFY2(p != adminBlock,
                         qPrintable(name + QStringLiteral(
                             " is inside roomAdminBlock, so a member who cannot "
                             "change the join rule never sees it")));
            }
            ++checked;
        }
        QCOMPARE(checked, 2);
    }

    void theRoomInfoPanelDoesNotPolishLoop()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));

        for (const int width : { 420 }) {
            QQmlEngine engine;
            engine.rootContext()->setContextProperty("app", &controller);
            QStringList warnings;
            connect(&engine, &QQmlEngine::warnings, this,
                    [&warnings](const QList<QQmlError> &errors) {
                        for (const QQmlError &e : errors)
                            warnings << e.toString();
                    });
            controller.openRoom(QStringLiteral("!general:mock.local"));
            QQmlComponent component(&engine);
            component.setData(QStringLiteral(R"(
import QtQuick
import QtQuick.Window
import MatrixClient

Window {
    width: %1
    height: 700
    visible: true
    RoomInfoPanel { anchors.fill: parent }
}
)").arg(width).toUtf8(), QUrl(QStringLiteral("qrc:/roominfopolishtest.qml")));
            QScopedPointer<QObject> window(component.create());
            QVERIFY2(window, qPrintable(component.errorString()));
            QTest::qWait(300);
            for (qreal w = 520; w >= 180; w -= 3.7) {
                window->setProperty("width", w);
                QTest::qWait(20);
            }
            for (const QString &warning : std::as_const(warnings)) {
                QVERIFY2(!warning.contains(QStringLiteral("polish()")),
                         qPrintable(QStringLiteral("width %1: ").arg(width)
                                    + warning));
            }
        }
    }

    void theRoomListSortMenuWritesTheSettingAndBothModelsFollow()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        controller.settings()->setRoomListSort(0);
        const auto restore = qScopeGuard(
            [&controller] { controller.settings()->setRoomListSort(0); });

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 400
    height: 300
    property alias menu: m
    RoomListSortMenu { id: m }
}
)"), QUrl(QStringLiteral("qrc:/roomlistsortmenutest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "RoomListSortMenu must instantiate");
        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        auto *activity = menu->findChild<QObject *>(
            QStringLiteral("roomSortActivityItem"));
        auto *byName = menu->findChild<QObject *>(
            QStringLiteral("roomSortNameItem"));
        QVERIFY2(activity && byName, "the menu lost one of its two sorts");

        QVERIFY(activity->property("radioSelected").toBool());
        QVERIFY(!byName->property("radioSelected").toBool());
        QCOMPARE(controller.roomList()->sortMode(), 0);

        QVERIFY(QMetaObject::invokeMethod(byName, "triggered"));
        QCOMPARE(controller.settings()->roomListSort(), 1);
        QVERIFY(byName->property("radioSelected").toBool());
        QVERIFY(!activity->property("radioSelected").toBool());
        QCOMPARE(controller.roomList()->sortMode(), 1);
        QCOMPARE(controller.spaceChannels()->sortMode(), 1);

        QVERIFY(QMetaObject::invokeMethod(activity, "triggered"));
        QCOMPARE(controller.settings()->roomListSort(), 0);
        QCOMPARE(controller.roomList()->sortMode(), 0);
        QCOMPARE(controller.spaceChannels()->sortMode(), 0);

        auto *unread = menu->findChild<QObject *>(
            QStringLiteral("roomSortUnreadItem"));
        QVERIFY2(unread, "the menu lost its Unread first sort");
        QVERIFY(QMetaObject::invokeMethod(unread, "triggered"));
        QCOMPARE(controller.settings()->roomListSort(), 3);
        QVERIFY(unread->property("radioSelected").toBool());
        QCOMPARE(controller.roomList()->sortMode(), 3);
        QCOMPARE(controller.spaceChannels()->sortMode(), 3);
    }

    void theRailSortSettingReachesTheStoreAndTheMenuOffersIt()
    {
        AppController controller(AppController::MockBackend);
        QCOMPARE(controller.railLayout()->sortMode(), 0);
        controller.settings()->setRailSort(1);
        QCOMPARE(controller.railLayout()->sortMode(), 1);
        controller.settings()->setRailSort(2);
        QCOMPARE(controller.railLayout()->sortMode(), 2);
        controller.settings()->setRailSort(0);
        QCOMPARE(controller.railLayout()->sortMode(), 0);

        QFile rail(QStringLiteral(QML_DIR "/SpacesRail.qml"));
        QVERIFY(rail.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(rail.readAll());
        for (const char *name : { "railSortManual", "railSortName",
                                  "railSortActivity" }) {
            QVERIFY2(text.contains(QStringLiteral("objectName: \"%1\"")
                                       .arg(QLatin1String(name))),
                     name);
        }
    }

    void theSoundSettingsMicrophoneTestSaysWhyItCannotRun()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(3000));
        QVERIFY(controller.audioTester() != nullptr);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &controller);
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const QQmlError &e : errors)
                        warnings << e.toString();
                });
        QQmlComponent component(&engine);
        component.setData(QByteArrayLiteral(R"(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 500
    height: 900
    property alias settings: s
    property alias menu: m
    CallDeviceSettings { id: s; width: 480 }
    CallDeviceMenu { id: m; kind: "microphone" }
}
)"), QUrl(QStringLiteral("qrc:/sounddevicetest.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner != nullptr, "CallDeviceSettings must instantiate");
        auto *settings = owner->property("settings").value<QObject *>();
        QVERIFY(settings != nullptr);

        auto *button =
            settings->findChild<QObject *>(QStringLiteral("microphoneTestButton"));
        auto *tone =
            settings->findChild<QObject *>(QStringLiteral("outputTestButton"));
        auto *notice =
            settings->findChild<QObject *>(QStringLiteral("microphoneTestNotice"));
        auto *bar =
            settings->findChild<QObject *>(QStringLiteral("microphoneTestLevel"));
        QVERIFY2(button && tone && notice && bar,
                 "the Sound & video page lost its microphone or speaker test");

        QVERIFY(!controller.audioTester()->available());
        QVERIFY(!button->property("enabled").toBool());
        QVERIFY(!tone->property("enabled").toBool());
        QVERIFY(!notice->property("text").toString().isEmpty());

#ifdef HAVE_LIGHTNING_WEBRTC
        controller.audioTester()->setRuntimeAvailable(true);
        const bool hasMicrophone = controller.callDevices()->hasMicrophone();
        QCOMPARE(button->property("enabled").toBool(), hasMicrophone);
        QVERIFY(tone->property("enabled").toBool());
        QCOMPARE(notice->property("text").toString().isEmpty(), hasMicrophone);
        if (!hasMicrophone) {
            QVERIFY2(notice->property("text").toString().contains(
                         QStringLiteral("No microphone was found")),
                     qPrintable(notice->property("text").toString()));
            QVERIFY2(!notice->property("text").toString().contains(
                         QStringLiteral("during a call")),
                     qPrintable(notice->property("text").toString()));
        }

        controller.audioTester()->setCallActive(true);
        QVERIFY(!button->property("enabled").toBool());
        QVERIFY(!tone->property("enabled").toBool());
        QVERIFY(!notice->property("text").toString().isEmpty());
        QCOMPARE(notice->property("text").toString().contains(
                     QStringLiteral("during a call")),
                 hasMicrophone);
        controller.audioTester()->setCallActive(false);
        controller.audioTester()->setRuntimeAvailable(false);
#endif

        auto *menu = owner->property("menu").value<QObject *>();
        QVERIFY(menu != nullptr);
        QVERIFY(menu->findChild<QObject *>(QStringLiteral("callMenuMicLevelRow")));
        QVERIFY(menu->findChild<QObject *>(QStringLiteral("callMenuMicLevelBar")));
        QVERIFY(!menu->property("showsLevel").toBool());

        for (const QString &warning : warnings) {
            const bool ours = warning.contains(QStringLiteral("audioTester"))
                || warning.contains(QStringLiteral("AudioLevelBar"))
                || warning.contains(QStringLiteral("microphoneLevel"))
                || warning.contains(QStringLiteral("microphoneTest"));
            QVERIFY2(!ours && !warning.contains(QStringLiteral("Binding loop")),
                     qPrintable(warning));
        }
    }

    void qmlNeverCallsTheNonInvokableContextOpen()
    {
        int scanned = 0;
        const QDir dir(QStringLiteral(QML_DIR));
        for (const QString &name : dir.entryList({ QStringLiteral("*.qml") })) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            ++scanned;
            QVERIFY2(!QString::fromUtf8(file.readAll())
                          .contains(QStringLiteral("eventContext.open(")),
                     qPrintable(name));
        }
        QVERIFY(scanned > 50);
    }

    void noInteractiveDelegateDisablesItself()
    {
        static constexpr const char *kFiles[] = {
            "PolicyListDialog.qml", "StickerPackEditor.qml",
            "ForwardSelectionDialog.qml", "MediaBrowserRow.qml",
            "MediaBrowserTile.qml", "EmojiCompletionPopup.qml",
        };
        int scanned = 0;
        QStringList offenders;
        for (const char *name : kFiles) {
            QFile file(QStringLiteral(QML_DIR "/") + QString::fromUtf8(name));
            if (!file.open(QIODevice::ReadOnly))
                continue;
            QString src;
            const QStringList lines =
                QString::fromUtf8(file.readAll()).split(u'\n');
            for (const QString &line : lines) {
                const QString trimmed = line.trimmed();
                if (trimmed.startsWith(QStringLiteral("//")))
                    continue;
                src += line;
                src += u'\n';
            }
            ++scanned;
            int at = src.indexOf(QStringLiteral("delegate:"));
            while (at >= 0) {
                const int next =
                    src.indexOf(QStringLiteral("delegate:"), at + 1);
                const QString block =
                    src.mid(at, (next < 0 ? src.size() : next) - at);
                const bool disables =
                    block.contains(QStringLiteral("enabled: false"));
                const bool hasControl =
                    block.contains(QStringLiteral("AppButton"))
                    || block.contains(QStringLiteral("AppTextField"))
                    || block.contains(QStringLiteral("IconButton"));
                if (disables && hasControl) {
                    offenders << QString::fromUtf8(name);
                }
                at = next;
            }
        }
        QVERIFY2(scanned >= 4,
                 "the scan found almost no files — a rename has made it "
                 "sweep nothing, which passes for the wrong reason");
        QVERIFY2(offenders.isEmpty(),
                 qPrintable(QStringLiteral(
                     "a delegate sets `enabled: false` while containing a "
                     "control: enabled PROPAGATES, so that control is dead. "
                     "Offenders: %1").arg(offenders.join(u", "))));
    }

    void everyExclusionCarriesItsReason()
    {
        for (const Excluded &e : kNotLoadable) {
            QVERIFY2(e.why != nullptr && qstrlen(e.why) > 20,
                     qPrintable(QStringLiteral(
                         "%1 is excluded without a real reason")
                         .arg(QString::fromUtf8(e.name))));
        }
    }
};

QTEST_MAIN(QmlComponentLoadTest)
#include "QmlComponentLoadTest.moc"
