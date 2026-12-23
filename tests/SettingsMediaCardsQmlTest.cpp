#include "app/SettingsManager.h"
#include "app/StorageController.h"
#include "settings/SettingsPortable.h"
#include "storage/PortableMode.h"

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSettings>
#include <QDir>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

class StubApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *settings READ settings CONSTANT)
    Q_PROPERTY(QObject *storage READ storage CONSTANT)
public:
    StubApp(QObject *settings, QObject *storage) : m_settings(settings),
                                                   m_storage(storage)
    {
    }
    QObject *settings() const { return m_settings; }
    QObject *storage() const { return m_storage; }

private:
    QObject *m_settings;
    QObject *m_storage;
};

// A Repeater's delegates live only in the visual item tree, which findChild
// cannot walk.
QQuickItem *findVisualItem(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        if (QQuickItem *hit = findVisualItem(child, name))
            return hit;
    }
    return nullptr;
}

}

class SettingsMediaCardsQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void theLowBandwidthProfileSwitchAppliesAndRestoresTheBundledChoices();
    void theStorageDashboardOffersCleaningOnlyWhereItIsSafe();

private:
    QString cacheRoot() const
    {
        return m_configHome.path() + QStringLiteral("/cache")
            + QStringLiteral("/MatrixClientTests/SettingsMediaCardsQmlTest");
    }
    QTemporaryDir m_configHome;
};

void SettingsMediaCardsQmlTest::initTestCase()
{
    qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
    qputenv("XDG_CACHE_HOME",
            (m_configHome.path() + QStringLiteral("/cache")).toUtf8());
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("SettingsMediaCardsQmlTest"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       m_configHome.path());
}

void SettingsMediaCardsQmlTest::theLowBandwidthProfileSwitchAppliesAndRestoresTheBundledChoices()
{
    QSettings().clear();
    SettingsManager settings;
    settings.setAutoLoadLinkPreviews(true);
    settings.setGifAutoplay(1);

    StubApp app(&settings, nullptr);
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
    QStringList warnings;
    QObject::connect(&engine, &QQmlEngine::warnings, this,
                     [&warnings](const QList<QQmlError> &errors) {
                         for (const QQmlError &e : errors)
                             warnings << e.toString();
                     });
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadFromModule(QStringLiteral("MatrixClient"),
                          QStringLiteral("LowBandwidthProfileCard"));
    if (created.isEmpty())
        QVERIFY(created.wait(8000));
    QObject *root = engine.rootObjects().value(0);
    QVERIFY2(root, qPrintable(warnings.join(QLatin1Char('\n'))));

    QObject *pane = root->findChild<QObject *>(QStringLiteral("lowBandwidthProfilePane"));
    QVERIFY(pane);
    QCOMPARE(pane->property("visible").toBool(), true);
    QObject *scopeHint =
        root->findChild<QObject *>(QStringLiteral("lowBandwidthProfileScopeHint"));
    QVERIFY(scopeHint);
    QVERIFY(!scopeHint->property("text").toString().isEmpty());

    QVERIFY(QMetaObject::invokeMethod(root, "setProfile",
                                      Q_ARG(QVariant, QVariant(true))));
    QCOMPARE(settings.lowBandwidthMedia(), true);
    QCOMPARE(settings.autoLoadLinkPreviews(), false);
    QCOMPARE(settings.animateGifPreviews(), false);
    QCOMPARE(settings.gifAutoplay(), 2);
    QCOMPARE(settings.videoPrefetchEnabled(), false);

    QVERIFY(QMetaObject::invokeMethod(root, "setProfile",
                                      Q_ARG(QVariant, QVariant(false))));
    QCOMPARE(settings.lowBandwidthMedia(), false);
    QCOMPARE(settings.autoLoadLinkPreviews(), true);
    QCOMPARE(settings.gifAutoplay(), 1);
    QCOMPARE(settings.videoPrefetchEnabled(), true);

    auto *card = qobject_cast<QQuickItem *>(root);
    QVERIFY(card);
    QQuickWindow window;
    window.resize(520, 200);
    card->setParentItem(window.contentItem());
    card->setWidth(500);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QQuickItem *toggle =
        findVisualItem(card, QStringLiteral("lowBandwidthProfileSwitch"));
    QVERIFY(toggle);
    QTRY_VERIFY(toggle->width() > 0 && toggle->height() > 0);
    const auto clickSwitch = [&] {
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                          toggle->mapToScene(QPointF(toggle->width() / 2,
                                                     toggle->height() / 2))
                              .toPoint());
    };
    clickSwitch();
    QTRY_COMPARE(settings.lowBandwidthMedia(), true);
    QCOMPARE(toggle->property("checked").toBool(), true);
    clickSwitch();
    QTRY_COMPARE(settings.lowBandwidthMedia(), false);
    QCOMPARE(toggle->property("checked").toBool(), false);
    card->setParentItem(nullptr);
    QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QLatin1Char('\n'))));
}

void SettingsMediaCardsQmlTest::theStorageDashboardOffersCleaningOnlyWhereItIsSafe()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    lightning::portable::setMediaScratchRootOverrideForTest(scratch.path());
    const auto restoreScratch = qScopeGuard([] {
        lightning::portable::setMediaScratchRootOverrideForTest(QString());
    });
    QVERIFY(QDir().mkpath(cacheRoot()));
    StorageController storage;
    storage.setAccountProvider([this] { return cacheRoot(); });

    StubApp app(nullptr, nullptr);
    storage.scan();
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
    engine.rootContext()->setContextProperty(QStringLiteral("storage"), &storage);
    QStringList warnings;
    QObject::connect(&engine, &QQmlEngine::warnings, this,
                     [&warnings](const QList<QQmlError> &errors) {
                         for (const QQmlError &e : errors)
                             warnings << e.toString();
                     });
    QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
    engine.loadFromModule(QStringLiteral("MatrixClient"),
                          QStringLiteral("StorageDashboardCard"));
    if (created.isEmpty())
        QVERIFY(created.wait(8000));
    QObject *root = engine.rootObjects().value(0);
    QVERIFY2(root, qPrintable(warnings.join(QLatin1Char('\n'))));

    QTRY_VERIFY_WITH_TIMEOUT(!storage.scanning(), 30000);
    auto *rootItem = qobject_cast<QQuickItem *>(root);
    QVERIFY(rootItem);
    QVERIFY(root->findChild<QObject *>(QStringLiteral("storageScanButton")));
    const auto cleanOffered = [rootItem](const QString &key) {
        QQuickItem *button = findVisualItem(
            rootItem, QStringLiteral("storageCleanButton_") + key);
        return button && button->property("visible").toBool();
    };
    QVERIFY(cleanOffered(QStringLiteral("scratch")));
    QVERIFY(cleanOffered(QStringLiteral("cache")));
    QVERIFY(!cleanOffered(QStringLiteral("account")));
    QVERIFY(!cleanOffered(QStringLiteral("downloads")));
    QVERIFY(!cleanOffered(QStringLiteral("updates")));
    QVERIFY(!cleanOffered(QStringLiteral("logs")));

    QSignalSpy scanned(&storage, &StorageController::categoriesChanged);
    QObject *scanButton =
        root->findChild<QObject *>(QStringLiteral("storageScanButton"));
    QVERIFY(scanButton);
    QMetaObject::invokeMethod(scanButton, "clicked");
    QTRY_VERIFY_WITH_TIMEOUT(!storage.scanning(), 30000);
    QVERIFY(scanned.count() >= 1);
    QObject *scratchBytes =
        findVisualItem(rootItem, QStringLiteral("storageBytes_scratch"));
    QVERIFY(scratchBytes);
    QVERIFY(!scratchBytes->property("text").toString().isEmpty());
    QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QLatin1Char('\n'))));
}

QTEST_MAIN(SettingsMediaCardsQmlTest)
#include "SettingsMediaCardsQmlTest.moc"
