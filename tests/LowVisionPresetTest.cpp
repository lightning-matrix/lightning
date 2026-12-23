// Low-vision and colour-independent presets (JOB-P-076): the preset bundle
// applies and restores its three switches, the keyboard focus ring widens
// under Increase contrast, and presence states survive grayscale (away is a
// half-weight disc, offline a hollow ring).
#include <QtTest/QtTest>
#include <QGuiApplication>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QTemporaryDir>

#include "app/SettingsManager.h"

namespace {

class FakePresence : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision WRITE setRevision NOTIFY
               revisionChanged)
    Q_PROPERTY(int sessionEpoch READ sessionEpoch CONSTANT)
public:
    explicit FakePresence(QObject *parent = nullptr) : QObject(parent) {}
    int revision() const { return m_revision; }
    void setRevision(int v) { m_revision = v; Q_EMIT revisionChanged(); }
    int sessionEpoch() const { return 0; }
    Q_INVOKABLE QString stateFor(const QString &) const { return m_state; }
    Q_INVOKABLE QVariantMap infoFor(const QString &) const
    {
        return { { QStringLiteral("state"), m_state } };
    }
    Q_INVOKABLE void watch(const QString &) {}
    Q_INVOKABLE void unwatch(const QString &) {}
    QString m_state = QStringLiteral("online");
    int m_revision = 0;
signals:
    void revisionChanged();
};

class FakeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *presence READ presence CONSTANT)
public:
    explicit FakeApp(QObject *parent = nullptr) : QObject(parent) {}
    QObject *presence() const { return m_presence; }
    FakePresence *m_presence = nullptr;
};
}

class LowVisionPresetTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    QQmlEngine *m_engine = nullptr;
    QQuickItem *m_scene = nullptr;
    FakePresence m_presence;
    FakeApp m_app;

    QQuickItem *item(const char *name) const
    {
        return m_scene->findChild<QQuickItem *>(QString::fromLatin1(name));
    }

    bool load(const QString &qml)
    {
        QQmlComponent component(m_engine);
        component.setData(qml.toUtf8(),
                          QUrl(QStringLiteral("low-vision-scene.qml")));
        m_scene = qobject_cast<QQuickItem *>(component.create());
        if (!m_scene)
            qWarning().noquote() << component.errorString();
        return m_scene != nullptr;
    }

    void invoke(const QString &method, const QVariant &arg = {})
    {
        QVERIFY(QMetaObject::invokeMethod(m_scene, method.toUtf8().constData(),
                                          Q_ARG(QVariant, arg)));
    }

    static int ringBorderWidth(QQuickItem *ring)
    {
        auto *border = ring->property("border").value<QObject *>();
        return border ? border->property("width").toInt() : -1;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("low-vision-preset-test"));
    }

    void init()
    {
        QSettings().clear();
        m_app.m_presence = &m_presence;
        m_engine = new QQmlEngine(this);
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    &m_app);
    }

    void cleanup()
    {
        delete m_scene;
        m_scene = nullptr;
        delete m_engine;
        m_engine = nullptr;
    }

    void thePresetAppliesAndRestoresThePriorValues()
    {
        SettingsManager settings;
        settings.setTextScale(100);
        settings.setHighContrast(false);
        settings.setUnderlineLinks(false);
        QSignalSpy changed(&settings, &SettingsManager::lowVisionChanged);

        settings.setLowVision(true);
        QCOMPARE(settings.lowVision(), true);
        QCOMPARE(settings.textScale(), SettingsManager::kMaxTextScale);
        QCOMPARE(settings.highContrast(), true);
        QCOMPARE(settings.underlineLinks(), true);

        // A tweak made under the preset does not change what exit restores.
        settings.setTextScale(140);
        QCOMPARE(changed.count(), 1);
        settings.setLowVision(false);
        QCOMPARE(settings.lowVision(), false);
        QCOMPARE(changed.count(), 2);
        QCOMPARE(settings.textScale(), 100);
        QCOMPARE(settings.highContrast(), false);
        QCOMPARE(settings.underlineLinks(), false);

        // And a preset over an already-large setup restores exactly it.
        settings.setTextScale(SettingsManager::kMaxTextScale);
        settings.setHighContrast(true);
        settings.setLowVision(true);
        settings.setLowVision(false);
        QCOMPARE(settings.textScale(), SettingsManager::kMaxTextScale);
        QCOMPARE(settings.highContrast(), true);
        QCOMPARE(settings.underlineLinks(), false);
    }

    void theFocusRingWidensUnderHighContrast()
    {
        QVERIFY(load(R"QML(
import QtQuick
import MatrixClient
Item {
    function setHighContrast(on) { AppTheme.highContrast = on }
    readonly property int ringWidth: AppTheme.focusRingWidth
    AppButton { objectName: "ringButton"; text: "Go" }
}
)QML"));
        QVERIFY(m_scene);
        invoke(QStringLiteral("setHighContrast"), QVariant(false));
        QCOMPARE(m_scene->property("ringWidth").toInt(), 2);
        auto *ring = item("ringButton")->findChild<QQuickItem *>(
            QStringLiteral("focusRing"));
        QVERIFY(ring);
        QCOMPARE(ringBorderWidth(ring), 2);

        invoke(QStringLiteral("setHighContrast"), QVariant(true));
        QCOMPARE(m_scene->property("ringWidth").toInt(), 3);
        QCOMPARE(ringBorderWidth(ring), 3);
        invoke(QStringLiteral("setHighContrast"), QVariant(false));
        QCOMPARE(ringBorderWidth(ring), 2);
    }

    void theAwayPresenceDiscSurvivesGrayscale()
    {
        QVERIFY(load(R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
Item {
    property color themeOnline: AppTheme.presenceDot
    property color themeAway: AppTheme.presenceAway
    property color themeOffline: AppTheme.presenceOffline
    PresenceDot { objectName: "theDot"; userId: "@x:example.org"; dotSize: 10 }
}
)QML"));
        QVERIFY(m_scene);
        auto *disc = item("theDot")->findChild<QQuickItem *>(
            QStringLiteral("presenceDotDisc"));
        QVERIFY(disc);
        const QColor themeOnline =
            m_scene->property("themeOnline").value<QColor>();
        const QColor themeAway =
            m_scene->property("themeAway").value<QColor>();
        const QColor themeOffline =
            m_scene->property("themeOffline").value<QColor>();
        QVERIFY(themeOnline.isValid() && themeAway.isValid()
                && themeOffline.isValid());
        QVERIFY2(themeAway.red() != themeOnline.red()
                     || themeAway.green() != themeOnline.green()
                     || themeAway.blue() != themeOnline.blue(),
                 "away and online themes must differ");

        const QColor online = disc->property("color").value<QColor>();
        QCOMPARE(online.alphaF(), 1.0);
        QVERIFY2(online.red() == themeOnline.red()
                     && online.green() == themeOnline.green()
                     && online.blue() == themeOnline.blue(),
                 qPrintable(online.name() + QStringLiteral(" vs ")
                            + themeOnline.name()));
        QCOMPARE(ringBorderWidth(disc), 0);

        m_presence.m_state = QStringLiteral("unavailable");
        m_presence.setRevision(m_presence.revision() + 1);
        const QColor away = disc->property("color").value<QColor>();
        QCOMPARE(away.alphaF(), 1.0);
        QVERIFY2(away.red() == themeAway.red()
                     && away.green() == themeAway.green()
                     && away.blue() == themeAway.blue(),
                 qPrintable(away.name() + QStringLiteral(" vs ")
                            + themeAway.name()));
        QVERIFY2(away.red() != online.red() || away.green() != online.green()
                     || away.blue() != online.blue(),
                 "away disc must not carry the online colour");
        QCOMPARE(ringBorderWidth(disc), 0);

        m_presence.m_state = QStringLiteral("offline");
        m_presence.setRevision(m_presence.revision() + 1);
        const QColor offline = disc->property("color").value<QColor>();
        QCOMPARE(offline.alphaF(), 0.0);
        QVERIFY(ringBorderWidth(disc) > 0);
        auto *border = disc->property("border").value<QObject *>();
        QVERIFY(border);
        const QColor borderColor = border->property("color").value<QColor>();
        QVERIFY2(borderColor.red() == themeOffline.red()
                     && borderColor.green() == themeOffline.green()
                     && borderColor.blue() == themeOffline.blue(),
                 qPrintable(borderColor.name() + QStringLiteral(" vs ")
                            + themeOffline.name()));
    }
};

QTEST_MAIN(LowVisionPresetTest)
#include "LowVisionPresetTest.moc"
