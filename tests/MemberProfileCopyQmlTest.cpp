// MemberProfilePopover: the Matrix ID's double-click copy, with a real mouse.
// Selection goes through the shared
// UserPicker's userSelected signal (as the production handler is wired),
// bypassing search debounce and network, against a real
// AppController(MockBackend). The invited ids are absent from the mock
// room's member map, so the already-member pre-check never engages.

#include <QtTest/QtTest>

#include <QBuffer>
#include <QClipboard>
#include <QImage>
#include <QMimeData>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQmlExpression>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>

#include <memory>

#include "app/AppController.h"
#include "app/ConversationController.h"
#include "app/DownloadsController.h"
#include "app/RoomInfoController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "media/MediaBridge.h"
#include "media/MediaImageProvider.h"
#include "presence/PresenceManager.h"
#include "matrix/MockMatrixClient.h"
#include "profile/ProfileBioManager.h"
#include "profile/ProfileFieldsManager.h"
#include "ZoneDataForTests.h"
#include "support/SettledClick.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

class FakeBioClient : public MockMatrixClient
{
public:
    bool supportsProfileBios() const override { return true; }
    void fetchProfileBio(const QString &userId, quint64 opId) override
    {
        lastUser = userId;
        lastOp = opId;
    }
    QString lastUser;
    quint64 lastOp = 0;
};

class FakeFieldsClient : public MockMatrixClient
{
public:
    bool supportsProfileFields() const override { return true; }
    void fetchProfileFields(const QString &userId, quint64 opId) override
    {
        lastUser = userId;
        lastOp = opId;
    }
    QString lastUser;
    quint64 lastOp = 0;
};

class FakeJoinClient : public MockMatrixClient
{
public:
    quint64 fetchMemberJoinDate(const QString &roomId,
                                const QString &userId) override
    {
        lastRoom = roomId;
        lastUser = userId;
        return ++lastOp;
    }
    QString lastRoom;
    QString lastUser;
    quint64 lastOp = 0;
};

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 900
    height: 700
    visible: true
    color: AppTheme.background

    MemberProfilePopover {
        objectName: "profile"
        parent: Overlay.overlay
    }
}
)QML";

const char *kAvatarScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 900
    height: 700
    visible: true
    color: AppTheme.background
    property alias panel: info
    property alias card: card

    RoomInfoPanel {
        id: info
        width: 360
        height: 700
    }
    MemberProfilePopover {
        id: card
        parent: Overlay.overlay
    }
}
)QML";

QByteArray imageBytes(const QColor &color, const char *format)
{
    QImage image(48, 48, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, format);
    return bytes;
}

}

class MemberProfileCopyQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_engine = nullptr;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
    QObject *m_dialog = nullptr;
    QStringList m_warnings;

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }

    QQuickItem *item(const char *name) const
    {
        if (auto *hit = m_window->findChild<QQuickItem *>(QLatin1String(name)))
            return hit;
        return findItem(m_window->contentItem(), QLatin1String(name));
    }

    QColor themeUserColor(const QString &userId) const
    {
        QQmlExpression expr(qmlContext(m_window), m_window,
                            QStringLiteral("AppTheme.userColor(\"%1\")")
                                .arg(userId));
        return expr.evaluate().value<QColor>();
    }

    ConversationController *conversations() const
    {
        return m_controller->conversations();
    }

    static QObject *openViewer(QObject *root)
    {
        const auto popups = root->findChildren<QObject *>(
            QStringLiteral("imageViewerOverlay"));
        for (QObject *popup : popups) {
            if (popup->property("opened").toBool())
                return popup;
        }
        return nullptr;
    }

    // Opens the picture through the avatar's own view action, then copies it
    // and downloads it from the viewer exactly as its menu and toolbar do.
    void copyAndSaveFromTheViewer(QObject *root, QQuickItem *avatar,
                                  const QString &mxc, const QByteArray &bytes,
                                  const QString &mime, const QString &extension)
    {
        QVERIFY(avatar);
        auto *action = findItem(avatar, QStringLiteral("avatarViewAction"));
        QVERIFY(action);
        QCOMPARE(avatar->property("mxc").toString(), mxc);
        QTRY_COMPARE(avatar->property("presentationState").toString(),
                     QStringLiteral("ready"));
        QVERIFY(action->property("available").toBool());
        QVERIFY(QMetaObject::invokeMethod(action, "activate"));
        QObject *viewer = nullptr;
        QTRY_VERIFY((viewer = openViewer(root)) != nullptr);
        QCOMPARE(viewer->property("currentMxc").toString(), mxc);

        auto *copy = viewer->findChild<QObject *>(QStringLiteral("viewerCopyImage"));
        auto *save = viewer->findChild<QObject *>(QStringLiteral("viewerSaveImage"));
        QVERIFY(copy && save);
        QVERIFY(copy->property("enabled").toBool());
        QVERIFY(save->property("enabled").toBool());

        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        QVERIFY(QMetaObject::invokeMethod(copy, "triggered"));
        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), true);
        const QMimeData *clip = QGuiApplication::clipboard()->mimeData();
        QVERIFY(clip);
        QCOMPARE(clip->data(mime), bytes);

        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        m_controller->settings()->setDownloadFolder(folder.path());
        QSignalSpy saved(m_controller->mediaBridge(), &MediaBridge::saveCompleted);
        QVERIFY(QMetaObject::invokeMethod(viewer, "saveCurrent",
                                          Q_ARG(QVariant, QVariant(false))));
        QTRY_COMPARE(saved.count(), 1);
        QCOMPARE(saved.at(0).at(0).toString(), mxc);
        const QString path = saved.at(0).at(1).toString();
        QVERIFY2(path.startsWith(folder.path()), qPrintable(path));
        QCOMPARE(QFileInfo(path).suffix(), extension);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), bytes);
        m_controller->settings()->setDownloadFolder(QString());

        QVERIFY(QMetaObject::invokeMethod(viewer, "close"));
        QTRY_VERIFY(!openViewer(root));
    }

    void createAvatarScene(std::unique_ptr<QObject> &root)
    {
        if (!m_engine->imageProvider(QStringLiteral("lightning-media")))
            m_engine->addImageProvider(QStringLiteral("lightning-media"),
                                       new MediaImageProvider(m_controller->mediaBridge()));
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kAvatarScene),
                          QUrl(QStringLiteral("avatar-scene.qml")));
        root.reset(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
    }

private slots:
    void initTestCase()
    {
        ensureZoneDataForTests();
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("member-profile-copy-qml-test"));
        QSettings().clear();
        m_controller = new AppController(AppController::MockBackend);
        // A run inside a Flatpak sandbox would otherwise ask the host portal where to save.
        m_controller->downloads()->setSandboxForTest({});
        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
        QQmlComponent component(m_engine);
        component.setData(QByteArray(kScene), QUrl(QStringLiteral("scene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        component.setParent(m_root);
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
        m_dialog = m_root->findChild<QObject *>(QStringLiteral("profile"));
        QVERIFY(m_dialog);
    }

    void cleanupTestCase()
    {
        delete m_root;
        delete m_controller;
    }

    void copyUserIdWritesTheClipboard()
    {
        QVariantMap member;
        member.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "copyUserId"));
        QCOMPARE(QGuiApplication::clipboard()->text(),
                 QStringLiteral("@bob:mock.local"));
    }

    void theOverflowMenuShowsWhenTheMemberJoinedOnlyWhenKnown()
    {
        FakeJoinClient client;
        auto *info = m_controller->roomInfo();
        auto *original = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(original);
        const QString originalRoom = m_controller->currentRoomId();
        const auto restore = qScopeGuard([&] {
            QMetaObject::invokeMethod(m_dialog, "close");
            info->setClient(original);
            m_controller->setCurrentRoomId(originalRoom);
        });
        // The card closes when its room changes, so the room comes first.
        const QString room = QStringLiteral("!general:mock.local");
        m_controller->setCurrentRoomId(room);
        info->setClient(&client);
        info->setRoomId(room);
        QCOMPARE(info->roomId(), room);
        QVariantMap member;
        member.insert(QStringLiteral("userId"),
                      QStringLiteral("@bob:mock.local"));
        member.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        auto *known = m_dialog->findChild<QObject *>(
            QStringLiteral("profileJoinedInfo"));
        QVERIFY(known);
        QVERIFY(!known->property("visible").toBool());

        auto *more = item("profileOverflowButton");
        QVERIFY(more);
        QVERIFY(QMetaObject::invokeMethod(more, "clicked"));
        QCOMPARE(client.lastRoom, room);
        QCOMPARE(client.lastUser, QStringLiteral("@bob:mock.local"));
        QVERIFY(client.lastOp != 0);
        QVERIFY(!known->property("visible").toBool());

        Q_EMIT client.memberJoinDateReceived(
            client.lastOp, room, QStringLiteral("@bob:mock.local"),
            1700000000000, true);
        QCoreApplication::processEvents();
        QVERIFY(known->property("visible").toBool());
        QVERIFY(!known->property("enabled").toBool());
        const QString text = known->property("text").toString();
        QVERIFY2(text.startsWith(QStringLiteral("Joined this room "))
                     && text.size() > 17,
                 qPrintable(text));

        QVERIFY(QMetaObject::invokeMethod(more, "clicked"));
        QVERIFY(!known->property("visible").toBool());
        Q_EMIT client.memberJoinDateReceived(
            client.lastOp, room, QStringLiteral("@bob:mock.local"),
            1700000000000, false);
        QCoreApplication::processEvents();
        QVERIFY2(known->property("text").toString().startsWith(
                     QStringLiteral("Joined this room by ")),
                 qPrintable(known->property("text").toString()));

        QVERIFY(QMetaObject::invokeMethod(more, "clicked"));
        QVERIFY(!known->property("visible").toBool());
        Q_EMIT client.memberJoinDateReceived(
            client.lastOp, room, QStringLiteral("@bob:mock.local"), 0, false);
        QCoreApplication::processEvents();
        QVERIFY(!known->property("visible").toBool());
    }

    void theBannerIsNotLayeredWhereNoEffectCanBeDrawn()
    {
        QVariantMap member;
        member.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(m_dialog->property("visible").toBool());
        auto *banner = item("profileBanner");
        auto *clip = item("profileBannerClip");
        QVERIFY(banner && clip);
        const bool software = m_window->rendererInterface()->graphicsApi()
                              == QSGRendererInterface::Software;
        QCOMPARE(banner->property("maskable").toBool(), !software);
        QCOMPARE(QQmlProperty(clip, QStringLiteral("layer.enabled"))
                     .read().toBool(), !software);
    }

    void doubleClickOnTheMatrixIdCopiesIt()
    {
        QVariantMap member;
        member.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        member.insert(QStringLiteral("displayName"), QStringLiteral("Bob"));
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(m_dialog->property("visible").toBool());
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));

        auto *id = item("profileUserId");
        QVERIFY(id);
        QTRY_VERIFY(id->isVisible() && id->width() > 0);
        QPointF p;
        QVERIFY(testsupport::settledScenePoint(m_window, id, &p));
        const qreal height = m_dialog->property("height").toReal();
        const qreal y = m_dialog->property("y").toReal();
        QTest::mouseDClick(m_window, Qt::LeftButton, Qt::NoModifier, p.toPoint());
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     QStringLiteral("@bob:mock.local"));
        auto *notice = item("profileCopiedNotice");
        QVERIFY(notice);
        QVERIFY(notice->isVisible());
        QCOMPARE(notice->property("text").toString(),
                 QStringLiteral("Matrix ID copied"));
        // A card that grows does so with the next frames.
        QTest::qWait(300);
        QVERIFY(notice->isVisible());
        QPointF after;
        QVERIFY(testsupport::settledScenePoint(m_window, id, &after));
        QCOMPARE(after, p);
        QCOMPARE(m_dialog->property("height").toReal(), height);
        QCOMPARE(m_dialog->property("y").toReal(), y);
        QTRY_VERIFY(!notice->isVisible());
    }
    void aLongBioScrollsInsideACappedBoxAndKeepsTheActionsOnTheCard()
    {
        FakeBioClient bioClient;
        m_controller->bio()->setClient(&bioClient);
        const auto restore = qScopeGuard([this] {
            m_controller->bio()->setClient(nullptr);
        });

        QVERIFY(QMetaObject::invokeMethod(m_dialog, "close"));
        QTRY_VERIFY(!m_dialog->property("visible").toBool());
        const QString user = QStringLiteral("@longbio:mock.local");
        QVariantMap member;
        member.insert(QStringLiteral("userId"), user);
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(m_dialog->property("opened").toBool());
        QTRY_COMPARE(bioClient.lastUser, user);
        QStringList paragraphs;
        for (int i = 0; i < 40; ++i)
            paragraphs << QStringLiteral("Paragraph %1 of a long biography, long "
                                         "enough to wrap onto a second line.").arg(i);
        Q_EMIT bioClient.profileBioReceived(bioClient.lastOp, user,
                                            paragraphs.join(QLatin1Char('\n')),
                                            true);

        auto *box = item("profileBioBox");
        auto *flick = item("profileBioFlick");
        auto *text = item("profileBioText");
        auto *bar = item("profileBioScrollBar");
        auto *actions = item("profileActionRow");
        QVERIFY(box && flick && text && bar && actions);
        QTRY_VERIFY(text->implicitHeight() > 2 * box->height());

        auto *card = m_dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(card);
        QTRY_VERIFY(m_dialog->property("y").toReal()
                        + m_dialog->property("height").toReal()
                    <= m_window->height());
        const auto rectIn = [card](QQuickItem *child) {
            return child->mapRectToItem(card, child->boundingRect());
        };
        const auto inside = [card, rectIn](QQuickItem *child) {
            const QRectF r = rectIn(child);
            return r.top() >= 0 && r.bottom() <= card->height() + 0.5
                && r.left() >= 0 && r.right() <= card->width() + 0.5;
        };
        const auto describe = [card, rectIn](QQuickItem *child) {
            const QRectF r = rectIn(child);
            return QStringLiteral("%1,%2 %3x%4 in card %5x%6")
                .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                .arg(card->width()).arg(card->height());
        };
        // The layout settles in a later polish pass than the bio's arrival.
        QTRY_VERIFY2(inside(box), qPrintable(describe(box)));
        QTRY_VERIFY2(inside(actions), qPrintable(describe(actions)));
        QVERIFY(actions->height() > 0);
        const QRectF fr = flick->mapRectToItem(box, flick->boundingRect());
        QVERIFY(fr.top() >= 0 && fr.bottom() <= box->height());

        QVERIFY(flick->property("contentHeight").toReal()
                > flick->height() * 2);
        QVERIFY(bar->isVisible());
        QCOMPARE(flick->property("contentY").toReal(), 0.0);

        const QPointF local(flick->width() / 2, flick->height() / 2);
        const QPointF scenePos = flick->mapToScene(local);
        QWheelEvent wheel(scenePos, m_window->mapToGlobal(scenePos), QPoint(),
                          QPoint(0, -120), Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(m_window, &wheel);
        QTRY_VERIFY(flick->property("contentY").toReal() > 0);
        QVERIFY(m_dialog->property("visible").toBool());

        text->forceActiveFocus();
        QTRY_VERIFY(text->hasActiveFocus());
        const qreal beforePage = flick->property("contentY").toReal();
        QTest::keyClick(m_window, Qt::Key_PageDown);
        QTRY_VERIFY(flick->property("contentY").toReal() > beforePage);
        QTest::keyClick(m_window, Qt::Key_End);
        QTRY_COMPARE(flick->property("contentY").toReal(),
                     flick->property("contentHeight").toReal() - flick->height());
        QVERIFY(m_dialog->property("visible").toBool());
    }
    void theCardShowsPronounsLocalTimeAndColoursOnlyWhileTheyAreAllowed()
    {
        FakeFieldsClient client;
        auto *fields = m_controller->profileFields();
        auto *settings = m_controller->settings();
        fields->setClient(&client);
        const bool original = settings->showProfileColors();
        const auto restore = qScopeGuard([=] {
            fields->setClient(nullptr);
            settings->setShowProfileColors(original);
        });
        settings->setShowProfileColors(true);

        QVERIFY(QMetaObject::invokeMethod(m_dialog, "close"));
        QTRY_VERIFY(!m_dialog->property("visible").toBool());
        const QString user = QStringLiteral("@fields:mock.local");
        QVariantMap member;
        member.insert(QStringLiteral("userId"), user);
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(m_dialog->property("opened").toBool());
        QTRY_COMPARE(client.lastUser, user);

        auto *pronouns = item("profilePronouns");
        auto *localTime = item("profileLocalTime");
        auto *animal = item("profileAnimalIdentity");
        auto *name = item("profileDisplayName");
        auto *banner = item("profileBanner");
        QVERIFY(pronouns && localTime && animal && name && banner);
        QVERIFY(!pronouns->isVisible());
        QVERIFY(!localTime->isVisible());
        QVERIFY(!animal->isVisible());
        const QColor themeName = name->property("color").value<QColor>();
        const QColor themeBanner = banner->property("c1").value<QColor>();

        const QColor card(QStringLiteral("#ff8800"));
        Q_EMIT client.profileFieldsReceived(
            client.lastOp, user, true,
            { { QStringLiteral("timezone"), QStringLiteral("Asia/Kolkata") },
              { QStringLiteral("pronouns"), QStringLiteral("she/her, <b>x</b>") },
              { QStringLiteral("name_color_dark"), QStringLiteral("#ff00ff") },
              { QStringLiteral("name_color_light"), QStringLiteral("#ff00ff") },
              { QStringLiteral("card_color"), card.name() },
              { QStringLiteral("animal_is"), QStringLiteral("fox %1") },
              { QStringLiteral("animal_need"), QStringLiteral("treats") } });

        QTRY_VERIFY(pronouns->isVisible());
        QCOMPARE(pronouns->property("text").toString(),
                 QStringLiteral("she/her, <b>x</b>"));
        QCOMPARE(pronouns->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(localTime->isVisible());
        const QString shown = localTime->property("text").toString();
        QVERIFY2(shown.startsWith(QStringLiteral("Local time "))
                     && shown.endsWith(QStringLiteral(" (UTC+5:30)")),
                 qPrintable(shown));
        QCOMPARE(animal->property("text").toString(),
                 QStringLiteral("Is fox 1, give treats!"));

        // On: their colours, the name only as far as it reads on the card.
        QCOMPARE(banner->property("c1").value<QColor>(), card);
        const QColor shownName = name->property("color").value<QColor>();
        QVERIFY(shownName != themeName);
        QVERIFY(shownName.hsvHue() >= 280 && shownName.hsvHue() <= 320);

        // Off: the theme only.
        settings->setShowProfileColors(false);
        QTRY_COMPARE(banner->property("c1").value<QColor>(), themeBanner);
        QCOMPARE(name->property("color").value<QColor>(), themeName);
        QVERIFY(pronouns->isVisible() && localTime->isVisible());

        settings->setShowProfileColors(true);
        QTRY_COMPARE(banner->property("c1").value<QColor>(), card);
    }
    void aPeersCustomNameColourFollowsTheProfileColoursToggle()
    {
        auto *settings = m_controller->settings();
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        auto *names = m_controller->nameColors();
        QVERIFY(mock && names);
        const QString peer = QStringLiteral("@colourpeer157:mock.local");
        const bool original = settings->showProfileColors();
        const auto restore = qScopeGuard([=] {
            mock->mockNameColors.remove(peer);
            settings->setShowProfileColors(original);
        });
        mock->mockNameColors.insert(peer, QStringLiteral("#a4b926"));
        settings->setShowProfileColors(true);

        // First ask primes the fetch and falls back to the hash colour.
        const QColor hashColour = themeUserColor(peer);
        QTRY_COMPARE(names->colorFor(peer), QStringLiteral("#a4b926"));
        const QColor customColour = themeUserColor(peer);
        QVERIFY(customColour != hashColour);
        QVERIFY(customColour.hsvHue() >= 60 && customColour.hsvHue() <= 78);

        // Off: the timeline colour source falls back to the hash colour.
        settings->setShowProfileColors(false);
        QCoreApplication::processEvents();
        QCOMPARE(themeUserColor(peer), hashColour);

        settings->setShowProfileColors(true);
        QCoreApplication::processEvents();
        QCOMPARE(themeUserColor(peer), customColour);

        // The profile card's name follows the same source.
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "close"));
        QTRY_VERIFY(!m_dialog->property("visible").toBool());
        QVariantMap member;
        member.insert(QStringLiteral("userId"), peer);
        QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(m_dialog->property("opened").toBool());
        auto *name = item("profileDisplayName");
        QVERIFY(name);
        QTRY_COMPARE(name->property("color").value<QColor>(), customColour);
        settings->setShowProfileColors(false);
        QTRY_COMPARE(name->property("color").value<QColor>(), hashColour);
        settings->setShowProfileColors(true);
        QTRY_COMPARE(name->property("color").value<QColor>(), customColour);
    }
    void anElidedStatusShowsItsFullTextOnHover()
    {
        auto *presence = m_controller->presence();
        const QString self = QStringLiteral("@alice:mock.local");
        const auto restore = qScopeGuard([presence] { presence->clearOwnStatus(); });

        const auto openSelf = [this, self] {
            QVERIFY(QMetaObject::invokeMethod(m_dialog, "close"));
            QTRY_VERIFY(!m_dialog->property("visible").toBool());
            QVariantMap member;
            member.insert(QStringLiteral("userId"), self);
            member.insert(QStringLiteral("isOwn"), true);
            QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                              Q_ARG(QVariant, QVariant(member)),
                                              Q_ARG(QVariant, QVariant())));
            QTRY_VERIFY(m_dialog->property("opened").toBool());
        };
        const auto hoverStatus = [this](QQuickItem *status) {
            QTest::mouseMove(m_window, QPoint(0, 0));
            const QPointF c = status->mapToScene(
                QPointF(status->width() / 2, status->height() / 2));
            QTest::mouseMove(m_window, c.toPoint());
        };
        const auto tip = [](QQuickItem *status, const char *name) {
            return QQmlProperty(status, QLatin1String(name), qmlContext(status)).read();
        };

        QString longStatus;
        for (int i = 0; i < 9; ++i)
            longStatus += QStringLiteral("a status that keeps going on and on ");
        longStatus = longStatus.left(200).trimmed();
        presence->setOwnStatus(QString(), longStatus, 0);
        openSelf();
        auto *status = item("profileStatusMessage");
        QVERIFY(status);
        QTRY_VERIFY(status->isVisible() && status->width() > 0);
        QTRY_VERIFY(status->property("truncated").toBool());
        hoverStatus(status);
        QTRY_VERIFY(tip(status, "ToolTip.visible").toBool());
        QCOMPARE(tip(status, "ToolTip.text").toString(), longStatus);

        presence->setOwnStatus(QString(), QStringLiteral("short"), 0);
        openSelf();
        QTRY_COMPARE(status->property("text").toString(), QStringLiteral("short"));
        QTRY_VERIFY(!status->property("truncated").toBool());
        hoverStatus(status);
        QTest::qWait(700);
        QVERIFY(!tip(status, "ToolTip.visible").toBool());
    }

    void theOverflowChipNeverSitsAloneOnARow()
    {
        struct Case { QString userId; QString membership; QString role; bool own; };
        const QList<Case> cases{
            { QStringLiteral("@bob:mock.local"), QStringLiteral("joined"), QString(), false },
            { QStringLiteral("@bob:matrix.org"), QStringLiteral("joined"),
              QStringLiteral("moderator"), false },
            { QStringLiteral("@bob:example-homeserver.org"), QStringLiteral("joined"),
              QStringLiteral("administrator"), false },
            { QStringLiteral("@bob:chat.a-rather-long-homeserver.example.com"),
              QStringLiteral("invited"), QStringLiteral("administrator"), false },
            { QStringLiteral("@alice:mock.local"), QStringLiteral("joined"),
              QStringLiteral("creator"), true },
        };
        QQmlExpression scaleBack(qmlContext(m_dialog), m_dialog,
                                 QStringLiteral("AppTheme.textScale = 1.0"));
        const auto restore = qScopeGuard([&] { scaleBack.evaluate(); });
        QStringList failures;
        int rows = 0;
        for (const double scale : { 1.0, 1.25 }) {
            QQmlExpression setScale(qmlContext(m_dialog), m_dialog,
                                    QStringLiteral("AppTheme.textScale = %1").arg(scale));
            setScale.evaluate();
            for (const Case &c : cases) {
                QVERIFY(QMetaObject::invokeMethod(m_dialog, "close"));
                QTRY_VERIFY(!m_dialog->property("visible").toBool());
                QVariantMap member;
                member.insert(QStringLiteral("userId"), c.userId);
                member.insert(QStringLiteral("membership"), c.membership);
                member.insert(QStringLiteral("role"), c.role);
                member.insert(QStringLiteral("isOwn"), c.own);
                member.insert(QStringLiteral("roomScoped"), false);
                QVERIFY(QMetaObject::invokeMethod(m_dialog, "openFor",
                                                  Q_ARG(QVariant, QVariant(member)),
                                                  Q_ARG(QVariant, QVariant())));
                QTRY_VERIFY(m_dialog->property("opened").toBool());
                auto *card = m_dialog->property("contentItem").value<QQuickItem *>();
                auto *more = item("profileOverflowButton");
                auto *share = item("profileShareButton");
                QVERIFY(card && more && share);
                QTest::qWait(50);
                const QString tag = QStringLiteral("%1 (%2, scale %3): ")
                                        .arg(c.userId, c.role).arg(scale);
                const auto rectIn = [card](QQuickItem *i) {
                    return i->mapRectToItem(card, i->boundingRect());
                };
                const QRectF bounds(0, 0, card->width(), card->height());
                QList<QQuickItem *> chips;
                for (QQuickItem *chip : share->parentItem()->childItems())
                    if (chip->isVisible() && chip->width() > 0 && chip != more)
                        chips << chip;
                const QRectF m = rectIn(more);
                if (!bounds.adjusted(-0.5, -0.5, 0.5, 0.5).contains(m))
                    failures << tag + QStringLiteral("the overflow chip leaves the card");
                bool sharesARow = false;
                for (QQuickItem *chip : chips) {
                    const QRectF r = rectIn(chip);
                    if (!bounds.adjusted(-0.5, -0.5, 0.5, 0.5).contains(r))
                        failures << tag + chip->objectName()
                                        + QStringLiteral(" leaves the card");
                    if (r.intersected(m).width() > 0.5 && r.intersected(m).height() > 0.5)
                        failures << tag + chip->objectName()
                                        + QStringLiteral(" is under the overflow chip");
                    if (r.top() < m.bottom() - 0.5 && r.bottom() > m.top() + 0.5)
                        sharesARow = true;
                }
                ++rows;
                if (!sharesARow)
                    failures << tag + QStringLiteral("the overflow chip sits alone at y %1, "
                                                     "%2 chips above it").arg(m.top())
                                          .arg(chips.size());
            }
        }
        QCOMPARE(rows, 10);
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
    }
    void aRoomPictureCanBeCopiedAndSavedFromTheViewer()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString roomMxc = QStringLiteral("mxc://mock.local/room-picture");
        const QByteArray png = imageBytes(QColor(200, 40, 40), "PNG");
        mock->setAvatarBytesForTest(roomMxc, png, QStringLiteral("image/png"));
        std::unique_ptr<QObject> root;
        createAvatarScene(root);
        if (QTest::currentTestFailed())
            return;

        auto *panel = root->property("panel").value<QQuickItem *>();
        QVERIFY(panel);
        const QString roomId = QStringLiteral("!general:mock.local");
        mock->setRoomAvatarForTest(roomId, roomMxc);
        QVERIFY(QMetaObject::invokeMethod(panel, "openForRoom",
                                          Q_ARG(QVariant, QVariant(roomId))));
        QTRY_COMPARE(panel->property("roomData").toMap()
                         .value(QStringLiteral("avatarUrl")).toString(), roomMxc);
        copyAndSaveFromTheViewer(root.get(),
                                 findItem(panel, QStringLiteral("roomInfoAvatar")),
                                 roomMxc, png, QStringLiteral("image/png"),
                                 QStringLiteral("png"));
    }

    void aUserPictureCanBeCopiedAndSavedFromTheViewer()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString userMxc = QStringLiteral("mxc://mock.local/user-picture");
        const QByteArray jpeg = imageBytes(QColor(40, 40, 200), "JPG");
        QVERIFY(jpeg.startsWith("\xff\xd8\xff"));
        mock->setAvatarBytesForTest(userMxc, jpeg, QStringLiteral("image/jpeg"));
        std::unique_ptr<QObject> root;
        createAvatarScene(root);
        if (QTest::currentTestFailed())
            return;

        QObject *card = root->property("card").value<QObject *>();
        QVERIFY(card);
        QVariantMap member;
        member.insert(QStringLiteral("userId"), QStringLiteral("@bob:mock.local"));
        member.insert(QStringLiteral("avatarUrl"), userMxc);
        member.insert(QStringLiteral("roomScoped"), false);
        QVERIFY(QMetaObject::invokeMethod(card, "openFor",
                                          Q_ARG(QVariant, QVariant(member)),
                                          Q_ARG(QVariant, QVariant())));
        QTRY_VERIFY(card->property("visible").toBool());
        QQuickItem *cardAvatar = nullptr;
        QTRY_VERIFY([&] {
            for (auto *candidate : root->findChildren<QQuickItem *>(
                     QStringLiteral("profileCardAvatar"))) {
                if (candidate->property("mxc").toString() == userMxc)
                    cardAvatar = candidate;
            }
            return cardAvatar != nullptr;
        }());
        copyAndSaveFromTheViewer(root.get(), cardAvatar, userMxc, jpeg,
                                 QStringLiteral("image/jpeg"), QStringLiteral("jpg"));
        QMetaObject::invokeMethod(card, "close");
    }

    void aMarkupPictureIsNeverCopied()
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        auto restore = qScopeGuard([mock] { mock->setSupportsMediaBridgeForTest(false); });
        const QString svgMxc = QStringLiteral("mxc://mock.local/svg-picture");
        mock->setAvatarBytesForTest(
            svgMxc, QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"),
            QStringLiteral("image/png"));
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QSignalSpy copied(m_controller, &AppController::copyImageFinished);
        m_controller->copyImageToClipboard(svgMxc);
        QTRY_COMPARE(copied.count(), 1);
        QCOMPARE(copied.at(0).at(0).toBool(), false);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("untouched"));
    }
};

QTEST_MAIN(MemberProfileCopyQmlTest)
#include "MemberProfileCopyQmlTest.moc"
