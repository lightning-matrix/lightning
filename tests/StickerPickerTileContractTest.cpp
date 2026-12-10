// StickerPicker tile contract: two silent failures the component-load gate
// cannot see (it never builds a tile).
//
// 1. A `required property` the model cannot supply by name makes
//    QQuickDelegateModel build no delegate at all while `count` stays
//    correct, so every required property must be a served role.
//
// 2. The picker compares MediaBridge's cache keys as strings (the
//    `animatedMediaReady(cacheKey)` and `mediaCached(cacheKey)` signals carry
//    nothing else), so a prefix rename would silently never match.
//
// Both cases guard their own sweep (found > 0) so they cannot pass
// vacuously.

#include "stickers/StickerImageModel.h"
#include "stickers/StickerPackModel.h"

#include <QByteArray>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QtTest/QtTest>

namespace {

QString readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(file.readAll());
}

QString pickerQml()
{
    return readFile(QStringLiteral(QML_DIR "/StickerPicker.qml"));
}

QString chipStripQml()
{
    return readFile(QStringLiteral(QML_DIR "/PackChipStrip.qml"));
}

QString mediaBridgeCpp()
{
    return readFile(QStringLiteral(LIGHTNING_SRC_DIR "/media/MediaBridge.cpp"));
}

QString editorQml()
{
    return readFile(QStringLiteral(QML_DIR "/StickerPackEditor.qml"));
}

QString settingsQml()
{
    return readFile(QStringLiteral(QML_DIR "/StickerPacksSettings.qml"));
}

}

class StickerPickerTileContractTest : public QObject
{
    Q_OBJECT

private slots:
    void everyRequiredPropertyOfAPickerTileIsARoleSomeModelServes()
    {
        const QString strip = chipStripQml();
        QVERIFY2(!strip.isEmpty(), "PackChipStrip.qml could not be read");
        const QString qml = pickerQml() + strip;
        QVERIFY2(!pickerQml().isEmpty(), "StickerPicker.qml could not be read");

        QSet<QString> served{ QStringLiteral("index") };
        const auto collect = [&served](const QHash<int, QByteArray> &roles) {
            for (const QByteArray &name : roles)
                served.insert(QString::fromUtf8(name));
        };
        collect(StickerImageModel().roleNames());
        collect(StickerPackModel().roleNames());

        static const QRegularExpression re(
            QStringLiteral(R"(required\s+property\s+\w+\s+(\w+))"));
        int found = 0;
        auto it = re.globalMatch(qml);
        while (it.hasNext()) {
            const QString name = it.next().captured(1);
            ++found;
            QVERIFY2(served.contains(name),
                     qPrintable(QStringLiteral(
                         "StickerPicker.qml declares `required property … %1`, "
                         "but neither StickerImageModel nor StickerPackModel "
                         "serves a role by that name. QQuickDelegateModel "
                         "answers that by building ZERO delegates while the "
                         "view's count stays right, so the picker would show "
                         "the correct number of empty tiles.")
                                 .arg(name)));
        }
        QVERIFY2(found >= 10,
                 qPrintable(QStringLiteral("only %1 required properties matched "
                                           "— the scan regex has drifted")
                                .arg(found)));
    }

    void thePickerAndTheBridgeAgreeOnTheCacheKeyPrefixes()
    {
        const QString qml = pickerQml();
        const QString bridge = mediaBridgeCpp();
        QVERIFY2(!qml.isEmpty(), "StickerPicker.qml could not be read");
        QVERIFY2(!bridge.isEmpty(), "MediaBridge.cpp could not be read");

        QVERIFY2(bridge.contains(QStringLiteral("\"mxcanim:\"")),
                 "MediaBridge.cpp no longer builds an \"mxcanim:\" cache key; "
                 "StickerPicker.qml's animatedCacheKey comparison can then "
                 "never match and animated stickers silently stop animating "
                 "in the picker");
        QVERIFY2(qml.contains(QStringLiteral("\"mxcanim:\"")),
                 "StickerPicker.qml no longer builds the \"mxcanim:\" key it "
                 "compares onAnimatedMediaReady against");

        QVERIFY2(bridge.contains(QStringLiteral("mxcimg:%1:%2")),
                 "MediaBridge.cpp no longer builds \"mxcimg:<edge>:<mxc>\"; "
                 "StickerPicker.qml's stillCacheKey would stop matching and "
                 "a tile would never pick up its thumbnail bytes");
        QVERIFY2(qml.contains(QStringLiteral("\"mxcimg:\"")),
                 "StickerPicker.qml no longer builds the \"mxcimg:\" key");
    }

    void thePackEditorAndSettingsUseTheRightSources()
    {
        const QString editor = editorQml();
        const QString settings = settingsQml();
        QVERIFY2(!editor.isEmpty(), "StickerPackEditor.qml could not be read");
        QVERIFY2(!settings.isEmpty(), "StickerPacksSettings.qml could not be read");

        QSet<QString> served{ QStringLiteral("index") };
        for (const QByteArray &name : StickerImageModel().roleNames())
            served.insert(QString::fromUtf8(name));
        static const QRegularExpression re(
            QStringLiteral(R"(required\s+property\s+\w+\s+(\w+))"));
        int found = 0;
        auto it = re.globalMatch(editor);
        while (it.hasNext()) {
            const QString name = it.next().captured(1);
            ++found;
            QVERIFY2(served.contains(name), qPrintable(name));
        }
        QVERIFY2(found >= 5, "the scan regex has drifted");

        QVERIFY2(editor.contains(QStringLiteral("stickers.editorImages")),
                 "the editor must list editorImages, not the usage-narrowed grid");
        QVERIFY2(!editor.contains(QStringLiteral("stickers.images")),
                 "the editor reads the narrowed `images` model again");
        QVERIFY2(settings.contains(QStringLiteral("canManagePack(packRow.packId)")),
                 "Settings must ask the manager whether the pack is manageable");
        QVERIFY2(!settings.contains(QStringLiteral("packRow.canManage)")),
                 "Settings passes the ROOM permission role to the editor again");
    }

    void aStalePackNoticeIsClearedWhenAnotherEditHappens()
    {
        const QString settings = settingsQml();
        QVERIFY(!settings.isEmpty());
        const int fn = settings.indexOf(QStringLiteral("function onEditFinished"));
        QVERIFY(fn >= 0);
        const int guard = settings.indexOf(QStringLiteral("if (!section.creating)"), fn);
        QVERIFY(guard >= 0);
        const int creating = settings.indexOf(QStringLiteral("section.creating = false"), guard);
        QVERIFY(creating > guard);
        QVERIFY2(settings.mid(guard, creating - guard)
                     .contains(QStringLiteral("section.notice = \"\"")),
                 "an edit that is not a pack creation leaves the old notice up");
    }

    void settingsNeverCreatesARoomPackInTheOpenRoom()
    {
        const QString settings = settingsQml();
        QVERIFY(!settings.isEmpty());
        QVERIFY2(!settings.contains(QStringLiteral("createRoomPack")),
                 "Settings creates a room pack again");
        QVERIFY2(!settings.contains(QStringLiteral("currentRoomId")),
                 "Settings targets the open room again");
    }

    void thePackListLabelsPersonalAndSharedPacks()
    {
        const QString settings = settingsQml();
        QVERIFY(!settings.isEmpty());
        QVERIFY2(settings.contains(QStringLiteral("qsTr(\"Personal\")")),
                 "a personal pack is not labelled Personal");
        QVERIFY2(settings.contains(QStringLiteral("qsTr(\"Shared in %1\").arg(")),
                 "a room pack does not name its room");
    }

    void settingsCreatesThePersonalPackAndNeverTheOpenRoom()
    {
        const QString settings = settingsQml();
        QVERIFY(!settings.isEmpty());
        QVERIFY2(settings.contains(QStringLiteral("createUserPack(")),
                 "Settings no longer offers to create the personal pack");
        QVERIFY2(settings.contains(
                     QStringLiteral("qsTr(\"Create personal pack\")")),
                 "the personal create action is not labelled");
        QVERIFY2(settings.contains(
                     QStringLiteral("private to your account")),
                 "the personal choice does not say it is only for the user");
        QVERIFY2(!settings.contains(QStringLiteral("currentRoomId")),
                 "Settings still reaches for the room that was open");
    }

    void aRoomPackEditorBatchesItsChangesAndCanCancelThem()
    {
        const QString editor = editorQml();
        QVERIFY(!editor.isEmpty());
        QVERIFY2(editor.contains(QStringLiteral("root.isRoomPack")),
                 "the editor does not tell a room pack from a personal one");
        QVERIFY2(editor.contains(
                     QStringLiteral("stageRoomPackEdit(root.packId")),
                 "a room-pack change is not collected before Save");
        QVERIFY2(editor.contains(
                     QStringLiteral("saveRoomPackEdits(root.packId)")),
                 "the editor has no Save that writes the collected changes");
        QVERIFY2(editor.contains(
                     QStringLiteral("discardRoomPackEdits(root.packId)")),
                 "the editor has no Cancel that drops the collected changes");
        QVERIFY2(editor.contains(QStringLiteral("qsTr(\"Saving to %1…\")")),
                 "the editor never says it is saving to the room");
    }

    void aRoomPackIsCreatedOnlyFromAnExplicitRoomAndSaysWhoSeesIt()
    {
        const QString row = readFile(QStringLiteral(QML_DIR "/RoomPackCreateRow.qml"));
        QVERIFY(!row.isEmpty());
        QVERIFY2(row.contains(QStringLiteral("createRoomPack(root.roomId,")),
                 "the room pack is not created in the room it was opened for");
        QVERIFY2(!row.contains(QStringLiteral("currentRoomId")),
                 "the room pack targets the open room implicitly");
        QVERIFY2(row.contains(QStringLiteral("Every member of %1 can see")),
                 "the shared pack does not say that every member sees it");
        QVERIFY2(readFile(QStringLiteral(QML_DIR "/RoomInfoPanel.qml"))
                     .contains(QStringLiteral("roomId: app.roomInfo.roomId")),
                 "RoomInfoPanel does not hand the row its own room");
    }

    void theKeyboardPathsAreWired()
    {
        const QString editor = editorQml();
        const QString picker = pickerQml();
        QVERIFY(!editor.isEmpty() && !picker.isEmpty());
        QVERIFY(editor.contains(QStringLiteral("Keys.onEscapePressed")));
        QVERIFY(editor.contains(QStringLiteral("restoreTo.forceActiveFocus")));
        QVERIFY(editor.contains(QStringLiteral("positionViewAtIndex")));
        QVERIFY(picker.contains(QStringLiteral("Keys.onSpacePressed")));
        QVERIFY(picker.contains(QStringLiteral("Qt.Key_PageDown")));
        QVERIFY(picker.contains(QStringLiteral("Qt.Key_End")));
        QVERIFY(chipStripQml().contains(QStringLiteral("chip.visualFocus")));
        QVERIFY(picker.contains(QStringLiteral("Keys.onShortcutOverride")));
    }

    void theTileScreenReaderPressSendsTheSticker()
    {
        const QString picker = pickerQml();
        QVERIFY(!picker.isEmpty());
        const int tile = picker.indexOf(QStringLiteral("id: tile"));
        QVERIFY(tile >= 0);
        const int mouse = picker.indexOf(QStringLiteral("MouseArea {"), tile);
        QVERIFY(mouse > tile);
        const QString block = picker.mid(tile, mouse - tile);
        QVERIFY(block.contains(QStringLiteral(
            "Accessible.role: Accessible.Button")));
        QVERIFY2(block.contains(QStringLiteral(
                     "Accessible.onPressAction: picker.choose(tile.snapshot())")),
                 "a screen reader's press does nothing on a sticker tile; "
                 "the tile has Button role but no press action");
        const int choose = picker.indexOf(
            QStringLiteral("function choose(imageOrRow)"));
        QVERIFY(choose >= 0);
        QVERIFY(picker.mid(choose, 600).contains(
            QStringLiteral("stickerChosen")));
    }
};

QTEST_MAIN(StickerPickerTileContractTest)
#include "StickerPickerTileContractTest.moc"
