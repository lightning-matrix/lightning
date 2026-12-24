#include <QtTest/QtTest>

#include <QCoreApplication>
#include <QGuiApplication>
#include <QFile>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSignalSpy>

#include "crypto/IdentityChangeModel.h"
#include "matrix/MockMatrixClient.h"

namespace {

constexpr int kClickWaitMs = 3000;

const char *kScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    id: win
    width: 640
    height: 900
    visible: true

    IdentityReviewDialog {
        id: review
        objectName: "identityReviewDialogTest"
    }
}
)QML";

class TestApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(IdentityChangeModel* identityChanges READ identityChanges CONSTANT)
    Q_PROPERTY(QObject* mediaBridge READ mediaBridge CONSTANT)

public:
    explicit TestApp(IdentityChangeModel *model, QObject *parent = nullptr)
        : QObject(parent), m_model(model)
    {
    }

    IdentityChangeModel *identityChanges() const { return m_model; }
    QObject *mediaBridge() const { return nullptr; }

    Q_INVOKABLE void beginUserVerification(const QString &userId,
                                           const QString &displayName)
    {
        ++verifyCalls;
        lastVerifyUser = userId;
        lastVerifyName = displayName;
    }

    int verifyCalls = 0;
    QString lastVerifyUser;
    QString lastVerifyName;

private:
    IdentityChangeModel *m_model = nullptr;
};

QVariantMap warningEvent(const QString &roomId, quint64 lifecycle,
                         quint64 generation, quint64 revision,
                         const QVariantList &warnings)
{
    QVariantMap event;
    event.insert(QStringLiteral("room_id"), roomId);
    event.insert(QStringLiteral("lifecycle"), lifecycle);
    event.insert(QStringLiteral("view_generation"), generation);
    event.insert(QStringLiteral("revision"), revision);
    event.insert(QStringLiteral("state"), QStringLiteral("ready"));
    event.insert(QStringLiteral("complete"), true);
    event.insert(QStringLiteral("warnings"), warnings);
    event.insert(QStringLiteral("added"), QVariantList{});
    event.insert(QStringLiteral("removed"), QStringList{});
    return event;
}

QVariantMap warningEntry(const QString &userId, const QString &kind,
                         const QString &fingerprint)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("user_id"), userId);
    entry.insert(QStringLiteral("kind"), kind);
    entry.insert(QStringLiteral("fingerprint"), fingerprint);
    return entry;
}

} // namespace

class IdentityReviewQmlTest : public QObject
{
    Q_OBJECT

private:
    QQmlEngine m_engine;
    QObject *m_root = nullptr;
    QQuickWindow *m_window = nullptr;
    QStringList m_warnings;

    QString m_room = QStringLiteral("!room:example.org");
    const quint64 m_lifecycle = 7;
    const quint64 m_generation = 11;

    static QQuickItem *findVisual(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            if (QQuickItem *hit = findVisual(child, name))
                return hit;
        }
        return nullptr;
    }

    static void collectVisual(QQuickItem *parent, const QString &name,
                              QList<QQuickItem *> &out)
    {
        if (!parent)
            return;
        if (parent->objectName() == name)
            out.append(parent);
        const auto children = parent->childItems();
        for (QQuickItem *child : children)
            collectVisual(child, name, out);
    }


    int itemCount(QQuickWindow *, const char *name) const
    {
        int count = 0;
        const QString objectName = QLatin1String(name);
        const auto windows = QGuiApplication::topLevelWindows();
        for (QWindow *window : windows) {
            if (auto *quick = qobject_cast<QQuickWindow *>(window))
                count += countVisual(quick->contentItem(), objectName);
        }
        return count;
    }

    static int countVisual(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return 0;
        int count = parent->objectName() == name ? 1 : 0;
        const auto children = parent->childItems();
        for (QQuickItem *child : children)
            count += countVisual(child, name);
        return count;
    }

    QQuickItem *item(QQuickWindow *, const char *name) const
    {
        const QString objectName = QLatin1String(name);
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto windows = QGuiApplication::topLevelWindows();
            for (QWindow *window : windows) {
                if (auto *quick = qobject_cast<QQuickWindow *>(window)) {
                    if (QQuickItem *hit =
                            findVisual(quick->contentItem(), objectName)) {
                        return hit;
                    }
                }
            }
            QTest::qWait(10);
        }
        return nullptr;
    }

    QQuickItem *visibleItem(const char *name) const
    {
        const QString objectName = QLatin1String(name);
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto windows = QGuiApplication::topLevelWindows();
            for (QWindow *window : windows) {
                if (auto *quick = qobject_cast<QQuickWindow *>(window)) {
                    QList<QQuickItem *> hits;
                    collectVisual(quick->contentItem(), objectName, hits);
                    for (QQuickItem *hit : hits) {
                        if (hit->isVisible())
                            return hit;
                    }
                }
            }
            QTest::qWait(10);
        }
        return nullptr;
    }

    QObject *dialog() const
    {
        return m_window
            ? m_window->findChild<QObject *>(
                  QStringLiteral("identityReviewDialogTest"))
            : nullptr;
    }

    bool openReview(const QString &userId = QString())
    {
        QObject *review = dialog();
        if (!review)
            return false;
        if (!QMetaObject::invokeMethod(
                review, "openFor", Q_ARG(QVariant, m_room),
                Q_ARG(QVariant, userId))) {
            return false;
        }
        for (int attempt = 0; attempt < 200; ++attempt) {
            if (review->property("opened").toBool())
                return true;
            QTest::qWait(10);
        }
        return false;
    }

    bool acknowledgePin(const QString &userId, const QString &fingerprint,
                        quint64 lifecycle, bool &accepted)
    {
        QObject *model = m_app->identityChanges();
        return QMetaObject::invokeMethod(
            model, "acknowledgePin", Q_RETURN_ARG(bool, accepted),
            Q_ARG(QString, m_room), Q_ARG(QString, userId),
            Q_ARG(QString, fingerprint), Q_ARG(qulonglong, lifecycle));
    }

    int intResult(QObject *object, const char *method)
    {
        int value = -1;
        QMetaObject::invokeMethod(object, method, Q_RETURN_ARG(int, value));
        return value;
    }

    QString stringResult(QObject *object, const char *method)
    {
        QString value;
        QMetaObject::invokeMethod(object, method,
                                  Q_RETURN_ARG(QString, value));
        return value;
    }

    void click(QQuickItem *button)
    {
        QVERIFY(button);
        QTRY_VERIFY(button->isVisible());
        QVERIFY(button->isEnabled());
        if (QMetaObject::invokeMethod(button, "click")) {
            QCoreApplication::processEvents();
            return;
        }
        auto *targetWindow = button->window();
        QVERIFY(targetWindow);
        const QPoint point = button->mapToScene(
            QPointF(button->width() / 2, button->height() / 2)).toPoint();
        QTest::mouseClick(targetWindow, Qt::LeftButton, Qt::NoModifier, point);
        QCoreApplication::processEvents();
    }

private slots:
    void initTestCase()
    {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        m_client = std::make_unique<MockMatrixClient>();
        m_model = std::make_unique<IdentityChangeModel>();
        m_model->setClient(m_client.get());
        m_app = std::make_unique<TestApp>(m_model.get());
        m_engine.rootContext()->setContextProperty(QStringLiteral("app"),
                                                   m_app.get());
        QQmlComponent component(&m_engine);
        component.setData(QByteArray(kScene), QUrl(QStringLiteral("scene.qml")));
        m_root = component.create();
        QVERIFY2(m_root, qPrintable(component.errorString()));
        m_window = qobject_cast<QQuickWindow *>(m_root);
        QVERIFY(m_window);
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window));
    }

    void init()
    {
        m_room = QStringLiteral("!room:example.org");
        m_app->verifyCalls = 0;
        m_app->lastVerifyUser.clear();
        QMetaObject::invokeMethod(m_client.get(), "resetIdentityActionsForTest");
        m_model->resetForAccount();
        m_model->roomViewOpened(m_room, m_lifecycle, m_generation);
        QVariantList entries;
        entries.append(warningEntry(QStringLiteral("@alice:example.org"),
                                    QStringLiteral("pin_violation"),
                                    QStringLiteral("FP-ALICE")));
        entries.append(warningEntry(QStringLiteral("@bob:example.org"),
                                    QStringLiteral("verification_violation"),
                                    QStringLiteral("FP-BOB")));
        entries.append(warningEntry(QStringLiteral("@spoof:example.org"),
                                    QStringLiteral("not_a_warning"),
                                    QStringLiteral("FP-SPOOF")));
        QMetaObject::invokeMethod(
            m_client.get(), "identityWarningsChanged",
            Q_ARG(QVariantMap,
                  warningEvent(m_room, m_lifecycle, m_generation, 1, entries)));
        QTRY_COMPARE(m_model->warningCount(m_room), 2);
    }

    void onlyRealWarningKindsReachTheDialog()
    {
        QVERIFY(openReview());
        QTRY_COMPARE(itemCount(m_window, "identityReviewName"), 2);
        auto *pin = visibleItem("identityPinButton");
        QVERIFY(pin);
        QCOMPARE(pin->property("text").toString(),
                 QStringLiteral("Acknowledge pin"));
    }

    void pinUsesTheReviewedFingerprintOnce()
    {
        QVERIFY(openReview(QStringLiteral("@alice:example.org")));
        QMetaObject::invokeMethod(m_client.get(),
                                  "setIdentityActionsCompleteForTest",
                                  Q_ARG(bool, false));
        auto *pin = visibleItem("identityPinButton");
        click(pin);
        QCOMPARE(intResult(m_client.get(), "identityPinCallsForTest"), 1);
        QCOMPARE(stringResult(m_client.get(), "lastIdentityFingerprintForTest"),
                 QStringLiteral("FP-ALICE"));
        QTRY_VERIFY(!pin->isEnabled());

        QMetaObject::invokeMethod(m_client.get(),
                                  "completeIdentityActionForTest",
                                  Q_ARG(bool, true), Q_ARG(QString, QString()));
        QVERIFY(!pin->isEnabled());

        QVariantList entries;
        entries.append(warningEntry(QStringLiteral("@alice:example.org"),
                                    QStringLiteral("pin_violation"),
                                    QStringLiteral("FP-ALICE")));
        entries.append(warningEntry(QStringLiteral("@bob:example.org"),
                                    QStringLiteral("verification_violation"),
                                    QStringLiteral("FP-BOB")));
        QMetaObject::invokeMethod(
            m_client.get(), "identityWarningsChanged",
            Q_ARG(QVariantMap,
                  warningEvent(m_room, m_lifecycle, m_generation, 2, entries)));
        QTRY_VERIFY(visibleItem("identityPinButton") != nullptr);
        auto *refreshed = visibleItem("identityPinButton");
        QTRY_VERIFY(refreshed->isEnabled());
        QCOMPARE(intResult(m_client.get(), "identityPinCallsForTest"), 1);
    }

    void aDifferentIdentityChangeStillRequiresReview_data()
    {
        QTest::addColumn<bool>("refreshFirst");
        QTest::newRow("refresh-before-outcome") << true;
        QTest::newRow("outcome-before-refresh") << false;
    }

    void aDifferentIdentityChangeStillRequiresReview()
    {
        QFETCH(bool, refreshFirst);
        QVERIFY(openReview(QStringLiteral("@alice:example.org")));
        QVERIFY(QMetaObject::invokeMethod(m_client.get(),
            "setIdentityActionsCompleteForTest", Q_ARG(bool, false)));
        click(visibleItem("identityPinButton"));

        const auto refresh = [&] {
            const QVariantList entries{warningEntry(
                QStringLiteral("@bob:example.org"),
                QStringLiteral("verification_violation"),
                QStringLiteral("FP-BOB-2"))};
            m_client->publishIdentityWarningsForTest(warningEvent(
                m_room, m_lifecycle, m_generation, 2, entries));
        };
        if (refreshFirst)
            refresh();
        QVERIFY(QMetaObject::invokeMethod(m_client.get(),
            "completeIdentityActionForTest", Q_ARG(bool, true),
            Q_ARG(QString, QString())));
        if (!refreshFirst)
            refresh();

        auto *again = visibleItem("identityReviewAgainButton");
        QVERIFY(again);
        auto *verify = visibleItem("identityVerifyButton");
        QVERIFY(verify);
        QVERIFY(!verify->isEnabled());
        click(again);
        QTRY_VERIFY(verify->isEnabled());
    }

    void theOpenedMemberReceivesKeyboardFocus()
    {
        const auto focusedMember = [this]() -> QString {
            auto *item = m_window->activeFocusItem();
            if (!item || item->objectName() != QLatin1String("identityVerifyButton"))
                return {};
            for (auto *parent = item->parentItem(); parent; parent = parent->parentItem()) {
                const auto userId = parent->property("userId");
                if (userId.isValid())
                    return userId.toString();
            }
            return {};
        };
        QVERIFY(openReview(QStringLiteral("@bob:example.org")));
        QTRY_COMPARE(focusedMember(), QStringLiteral("@bob:example.org"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_app->lastVerifyUser, QStringLiteral("@bob:example.org"));

        QVERIFY(openReview(QStringLiteral("@alice:example.org")));
        QTRY_COMPARE(focusedMember(), QStringLiteral("@alice:example.org"));
        QTest::keyClick(m_window, Qt::Key_Return);
        QTRY_COMPARE(m_app->lastVerifyUser, QStringLiteral("@alice:example.org"));
    }

    void verifyIsSeparateAndExplicit()
    {
        QVERIFY(openReview(QStringLiteral("@alice:example.org")));
        auto *verify = visibleItem("identityVerifyButton");
        click(verify);
        QCOMPARE(m_app->verifyCalls, 1);
        QCOMPARE(m_app->lastVerifyUser, QStringLiteral("@alice:example.org"));
        QCOMPARE(intResult(m_client.get(), "identityPinCallsForTest"), 0);
        QCOMPARE(intResult(m_client.get(), "identityWithdrawCallsForTest"), 0);
    }

    void withdrawRequiresConfirmation()
    {
        QVERIFY(openReview(QStringLiteral("@bob:example.org")));
        auto *withdraw = visibleItem("identityWithdrawButton");
        click(withdraw);
        QCOMPARE(intResult(m_client.get(), "identityWithdrawCallsForTest"), 0);
        auto *confirm = visibleItem("identityWithdrawConfirmButton");
        click(confirm);
        QCOMPARE(intResult(m_client.get(), "identityWithdrawCallsForTest"), 1);
        QCOMPARE(stringResult(m_client.get(), "lastIdentityFingerprintForTest"),
                 QStringLiteral("FP-BOB"));
    }

    void changedIdentityNeedsANewReviewAndSendsNothing()
    {
        QVERIFY(openReview(QStringLiteral("@alice:example.org")));
        QVariantList entries;
        entries.append(warningEntry(QStringLiteral("@alice:example.org"),
                                    QStringLiteral("pin_violation"),
                                    QStringLiteral("FP-ALICE-2")));
        QMetaObject::invokeMethod(
            m_client.get(), "identityWarningsChanged",
            Q_ARG(QVariantMap,
                  warningEvent(m_room, m_lifecycle, m_generation, 2, entries)));
        quint64 revision = 0;
        QVERIFY(QMetaObject::invokeMethod(
            m_model.get(), "warningRevision", Q_RETURN_ARG(qulonglong, revision),
            Q_ARG(QString, m_room)));
        QCOMPARE(revision, quint64(2));

        auto *pin = visibleItem("identityPinButton");
        QVERIFY(pin);
        QVERIFY(!pin->isEnabled());
        bool accepted = true;
        QVERIFY(acknowledgePin(QStringLiteral("@alice:example.org"),
                               QStringLiteral("FP-ALICE"), m_lifecycle,
                               accepted));
        QVERIFY(!accepted);
        QCOMPARE(intResult(m_client.get(), "identityPinCallsForTest"), 0);

        auto *again = visibleItem("identityReviewAgainButton");
        click(again);
        QTRY_VERIFY(pin->isEnabled());

        click(pin);
        QCOMPARE(intResult(m_client.get(), "identityPinCallsForTest"), 1);
        QCOMPARE(stringResult(m_client.get(), "lastIdentityFingerprintForTest"),
                 QStringLiteral("FP-ALICE-2"));
    }

    void changedIdentityDisarmsTheWithdrawalConfirmation()
    {
        const QString user = QStringLiteral("@bob:example.org");
        QVERIFY(openReview(user));
        click(visibleItem("identityWithdrawButton"));
        QVERIFY(visibleItem("identityWithdrawConfirmButton"));

        m_client->publishIdentityWarningsForTest(warningEvent(
            m_room, m_lifecycle, m_generation, 2,
            {warningEntry(user, QStringLiteral("verification_violation"),
                          QStringLiteral("FP-BOB-2"))}));

        click(visibleItem("identityReviewAgainButton"));
        QTRY_VERIFY(!visibleItem("identityWithdrawConfirmButton"));
        QCOMPARE(intResult(m_client.get(), "identityWithdrawCallsForTest"), 0);

        click(visibleItem("identityWithdrawButton"));
        click(visibleItem("identityWithdrawConfirmButton"));
        QCOMPARE(intResult(m_client.get(), "identityWithdrawCallsForTest"), 1);
        QCOMPARE(stringResult(m_client.get(), "lastIdentityFingerprintForTest"),
                 QStringLiteral("FP-BOB-2"));
    }

    void warningsAppearWhileTheDialogIsOpen()
    {
        QMetaObject::invokeMethod(m_client.get(), "resetIdentityActionsForTest");
        m_model->resetForAccount();
        m_model->roomViewOpened(m_room, m_lifecycle, m_generation);
        QMetaObject::invokeMethod(
            m_client.get(), "identityWarningsChanged",
            Q_ARG(QVariantMap,
                  warningEvent(m_room, m_lifecycle, m_generation, 1, {})));
        QVERIFY(openReview());
        QTRY_COMPARE(itemCount(m_window, "identityReviewName"), 0);

        QVariantList entries;
        entries.append(warningEntry(QStringLiteral("@carol:example.org"),
                                    QStringLiteral("verification_violation"),
                                    QStringLiteral("FP-CAROL")));
        QMetaObject::invokeMethod(
            m_client.get(), "identityWarningsChanged",
            Q_ARG(QVariantMap,
                  warningEvent(m_room, m_lifecycle, m_generation, 2, entries)));
        QTRY_COMPARE(itemCount(m_window, "identityReviewName"), 1);
        QCOMPARE(visibleItem("identityWithdrawButton")->property("text").toString(),
                 QStringLiteral("Forget verification…"));
    }

    void bannerAndPeopleBadgeAreWiredToTheSameModel()
    {
        QFile timeline(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/TimelinePane.qml"));
        QVERIFY(timeline.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString timelineText = QString::fromUtf8(timeline.readAll());
        QVERIFY(timelineText.contains(
            QStringLiteral("app.identityChanges.bannerRevision")));
        QVERIFY(timelineText.contains(
            QStringLiteral("app.identityChanges.bannerCount(root.pane.roomId)")));

        QFile panel(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/RoomInfoPanel.qml"));
        QVERIFY(panel.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString panelText = QString::fromUtf8(panel.readAll());
        QVERIFY(panelText.contains(QStringLiteral("IdentityWarningChip {")));
        QVERIFY(panelText.contains(
            QStringLiteral("app.identityChanges.warningCount(")));
        QVERIFY(panelText.contains(
            QStringLiteral("app.roomInfo.roomId,")));
        QFile invites(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/InviteWithdrawList.qml"));
        QVERIFY(invites.open(QIODevice::ReadOnly | QIODevice::Text));
        QVERIFY(QString::fromUtf8(invites.readAll())
                    .contains(QStringLiteral("IdentityWarningChip {")));
        QFile chip(QStringLiteral(LIGHTNING_SOURCE_DIR "/qml/IdentityWarningChip.qml"));
        QVERIFY(chip.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString chipText = QString::fromUtf8(chip.readAll());
        QVERIFY(chipText.contains(
            QStringLiteral("app.identityChanges.warningKind(")));
        QVERIFY(chipText.contains(
            QStringLiteral("app.identityChanges.warningsRevision")));
        QVERIFY(chipText.contains(
            QStringLiteral("Accessible.role: Accessible.Button")));
        QFile dialogFile(QStringLiteral(LIGHTNING_SOURCE_DIR
                                        "/qml/IdentityReviewDialog.qml"));
        QVERIFY(dialogFile.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString dialogText = QString::fromUtf8(dialogFile.readAll());
        QVERIFY(dialogText.contains(
            QStringLiteral("Accessible.name: qsTr(\"Acknowledge the new identity and pin it\")")));
    }

    void cleanup()
    {
        auto *review = dialog();
        QVERIFY(review);
        QVERIFY(QMetaObject::invokeMethod(review, "close"));
        QTRY_VERIFY(!review->property("visible").toBool());
    }

    void cleanupTestCase()
    {
        delete m_root;
        m_root = nullptr;
        m_window = nullptr;
    }

private:
    std::unique_ptr<MockMatrixClient> m_client;
    std::unique_ptr<IdentityChangeModel> m_model;
    std::unique_ptr<TestApp> m_app;
};

QTEST_MAIN(IdentityReviewQmlTest)
#include "IdentityReviewQmlTest.moc"
