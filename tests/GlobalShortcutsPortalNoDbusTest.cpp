
#include "app/GlobalShortcutsPortal.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"

#include <QSettings>
#include <QSignalSpy>
#include <QTest>

class GlobalShortcutsPortalNoDbusTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("global-shortcuts-nodbus-test"));
        QSettings settings;
        settings.clear();
    }

    void enablingWithoutDbusIsUnavailableWithAReason()
    {
        SettingsManager settings;
        ShortcutRegistry registry(&settings);
        GlobalShortcutsPortal portal;
        QSignalSpy activated(&portal, &GlobalShortcutsPortal::activated);
        QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
        const QString mute = QStringLiteral("call.toggleMute");
        portal.setBindings({ GlobalShortcutBackend::Binding{
            mute, registry.descriptionFor(mute), registry.sequenceFor(mute),
            false } });
        QCOMPARE(portal.state(), GlobalShortcutsPortal::Unavailable);
        QVERIFY(portal.statusText().contains(QStringLiteral("D-Bus")));
        QVERIFY(!portal.canConfigure());
        portal.configure();
        portal.setBindings({});
        QCOMPARE(portal.state(), GlobalShortcutsPortal::Off);
        QCOMPARE(activated.count(), 0);
        portal.refresh();
        QCOMPARE(portal.state(), GlobalShortcutsPortal::Unavailable);
    }
};

QTEST_MAIN(GlobalShortcutsPortalNoDbusTest)
#include "GlobalShortcutsPortalNoDbusTest.moc"
