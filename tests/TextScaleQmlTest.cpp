// Text size follows the Appearance slider everywhere, and main-surface rows
// keep their font in proportion when it moves.

#include <QtTest/QtTest>

#include <QDateTime>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QHash>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>

#include <memory>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "models/TimelineModel.h"

namespace {

constexpr int kTimeoutMs = 5000;

QString readAll(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QString::fromUtf8(file.readAll());
}

// Block comments become spaces, so reported line numbers stay true.
QString stripBlockComments(const QString &source)
{
    static const QRegularExpression block(
        QStringLiteral("/\\*.*?\\*/"),
        QRegularExpression::DotMatchesEverythingOption);
    QString out = source;
    auto it = block.globalMatch(source);
    while (it.hasNext()) {
        const auto match = it.next();
        QString blank = match.captured();
        blank.replace(QRegularExpression(QStringLiteral("[^\\n]")),
                      QStringLiteral(" "));
        out.replace(match.capturedStart(), match.capturedLength(), blank);
        it = block.globalMatch(out, match.capturedStart() + blank.size());
    }
    return out;
}

QHash<QString, QString> intTokenExpressions(const QString &theme)
{
    QHash<QString, QString> tokens;
    static const QRegularExpression decl(
        QStringLiteral("property\\s+int\\s+(\\w+)\\s*:\\s*([^\\n]*)"));
    auto it = decl.globalMatch(theme);
    while (it.hasNext()) {
        const auto match = it.next();
        tokens.insert(match.captured(1), match.captured(2).trimmed());
    }
    return tokens;
}

bool tokenIsScaled(const QHash<QString, QString> &tokens, const QString &name,
                   int depth = 0)
{
    if (depth > 6 || !tokens.contains(name))
        return false;
    const QString expression = tokens.value(name);
    if (expression.contains(QStringLiteral("scaled(")))
        return true;
    static const QRegularExpression alias(QStringLiteral("^(\\w+)$"));
    const auto match = alias.match(expression);
    return match.hasMatch()
           && tokenIsScaled(tokens, match.captured(1), depth + 1);
}

QString fontPixels(QQuickItem *item)
{
    const QFont font = item->property("font").value<QFont>();
    if (font.pixelSize() > 0)
        return QString::number(font.pixelSize());
    return QString::number(font.pointSizeF() * 96.0 / 72.0, 'f', 1);
}

QQuickItem *visibleTextItem(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name && parent->isVisible())
        return parent;
    for (QQuickItem *child : parent->childItems()) {
        if (QQuickItem *hit = visibleTextItem(child, name))
            return hit;
    }
    return nullptr;
}

struct Scene {
    std::unique_ptr<AppController> controller;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> owner;
    QQuickWindow *window = nullptr;
    QQuickItem *root = nullptr;

    ~Scene()
    {
        owner.reset();
        engine.reset();
        controller.reset();
    }
};

bool loadScene(Scene &scene, const QByteArray &qml, int width, int height)
{
    scene.controller =
        std::make_unique<AppController>(AppController::MockBackend);
    QSignalSpy loginSpy(scene.controller->auth(),
                        &AuthManager::loginSucceeded);
    scene.controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
    if (!loginSpy.wait(kTimeoutMs))
        return false;

    scene.engine = std::make_unique<QQmlEngine>();
    scene.engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    scene.controller.get());
    QQmlComponent component(scene.engine.get());
    component.setData(qml, QUrl(QStringLiteral("qrc:/textscaletest.qml")));
    if (!component.errors().isEmpty()) {
        qWarning("%s", qPrintable(component.errorString()));
        return false;
    }
    scene.owner.reset(component.create());
    scene.window = qobject_cast<QQuickWindow *>(scene.owner.get());
    if (!scene.window)
        return false;
    scene.root = scene.window->contentItem();
    scene.window->resize(width, height);
    scene.window->show();
    return QTest::qWaitForWindowExposed(scene.window);
}

void setTextScale(QObject *scope, qreal scale)
{
    QQmlExpression set(qmlContext(scope), nullptr,
                       QStringLiteral("AppTheme.textScale = %1").arg(scale));
    set.evaluate();
    if (set.hasError())
        qWarning("%s", qPrintable(set.error().toString()));
    QCoreApplication::processEvents();
}

void expectGrows(Scene &scene, const QString &objectName, const char *label)
{
    QQuickItem *item = visibleTextItem(scene.root, objectName);
    QVERIFY2(item, qPrintable(QStringLiteral("%1: %2 is not visible")
                                  .arg(QLatin1String(label), objectName)));
    const double before = fontPixels(item).toDouble();
    setTextScale(scene.owner.get(), 1.5);
    const auto restore = qScopeGuard(
        [&scene] { setTextScale(scene.owner.get(), 1.0); });
    QQuickItem *afterItem = visibleTextItem(scene.root, objectName);
    QVERIFY2(afterItem, qPrintable(QStringLiteral("%1: %2 vanished at 150%")
                                       .arg(QLatin1String(label), objectName)));
    QTRY_VERIFY_WITH_TIMEOUT(fontPixels(afterItem).toDouble() > before, 1500);
    QVERIFY2(fontPixels(afterItem).toDouble() > before,
             qPrintable(QStringLiteral("%1: %2 stayed at %3 px at 150%")
                            .arg(QLatin1String(label), objectName)
                            .arg(before)));
}

} // namespace

class TextScaleQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
    }

    void everyFontSizeIsScaledOrAnAllowedException()
    {
        const QString theme = readAll(QStringLiteral(QML_DIR "/AppTheme.qml"));
        QVERIFY2(!theme.isEmpty(), "AppTheme.qml is not readable");
        const QHash<QString, QString> tokens = intTokenExpressions(theme);
        QVERIFY(tokens.size() > 50);

        struct Allowed {
            const char *file;
            const char *expression;
            const char *why;
        };
        // Each entry is a visible Text whose size is genuinely owned by
        // something other than the text ladder, or is computed from a scaled
        // token in another property.
        const Allowed allowed[] = {
            { "Avatar.qml", "root.labelSize",
              "initials are sized to the avatar that contains them" },
            { "CodeBlock.qml", "codeArea.font.pixelSize",
              "the gutter mirrors the code font, which is scaled" },
            { "Icon.qml", "size",
              "icon glyph, not text; icons follow their own geometry" },
            { "StatusChip.qml", "root.textSize",
              "defaults to the scaled textMicro token" },
            { "VideoControlBar.qml", "bar.timePixelSize",
              "computed from the scaled textBody/textMeta tokens" },
        };

        QStringList failures;
        int scanned = 0;
        QDirIterator files(QStringLiteral(QML_DIR),
                           { QStringLiteral("*.qml") }, QDir::Files);
        while (files.hasNext()) {
            const QString path = files.next();
            const QString name = QFileInfo(path).fileName();
            const QString source = stripBlockComments(readAll(path));
            const QStringList lines = source.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i) {
                const QString &line = lines.at(i);
                const int pixelAt = line.indexOf(QStringLiteral("font.pixelSize:"));
                const int pointAt = line.indexOf(QStringLiteral("font.pointSize:"));
                const int at = pixelAt < 0 ? pointAt : pixelAt;
                if (at < 0)
                    continue;
                if (line.left(at).contains(QStringLiteral("//")))
                    continue;
                QString expression = line.mid(at + 15);
                if (expression.contains(QLatin1Char(';')))
                    expression = expression.left(expression.indexOf(QLatin1Char(';')));
                expression = expression.trimmed();
                for (int next = i + 1;
                     expression.isEmpty() && next < lines.size()
                     && next < i + 4; ++next) {
                    expression = lines.at(next).trimmed();
                }
                if (expression.isEmpty())
                    continue;
                ++scanned;

                bool allowedHit = false;
                for (const Allowed &entry : allowed) {
                    if (name == QLatin1String(entry.file)
                        && expression.startsWith(QLatin1String(entry.expression))) {
                        allowedHit = true;
                        break;
                    }
                }
                if (allowedHit)
                    continue;

                const bool wrapped =
                    expression.contains(QStringLiteral("AppTheme.scaled("));
                bool scaled = wrapped;
                if (!wrapped) {
                    static const QRegularExpression tokenUse(
                        QStringLiteral("AppTheme\\.(\\w+)"));
                    auto tokenIt = tokenUse.globalMatch(expression);
                    int uses = 0;
                    bool referencesScaledToken = false;
                    while (tokenIt.hasNext()) {
                        const QString token = tokenIt.next().captured(1);
                        if (token == QLatin1String("scaled"))
                            continue;
                        ++uses;
                        if (tokenIsScaled(tokens, token))
                            referencesScaledToken = true;
                        else
                            scaled = false;
                    }
                    if (uses > 0 && referencesScaledToken)
                        scaled = true;
                }
                if (!scaled) {
                    failures << QStringLiteral("%1:%2 font.pixelSize: %3")
                                    .arg(name).arg(i + 1).arg(expression);
                }
            }
        }
        QVERIFY2(scanned > 1000,
                 qPrintable(QStringLiteral("the font-size scan found only %1 "
                                           "sites; the parser is wrong")
                                .arg(scanned)));
        QVERIFY2(failures.isEmpty(),
                 qPrintable(QStringLiteral(
                     "unscaled text sizes (route through AppTheme.scaled or a "
                     "scaled token, or add an explicit allowed exception):\n%1")
                                .arg(failures.join(QLatin1Char('\n')))));

        // A scaled token wrapped in scaled() would multiply the slider twice.
        QStringList doubleScaled;
        QDirIterator all(QStringLiteral(QML_DIR),
                         { QStringLiteral("*.qml") }, QDir::Files);
        while (all.hasNext()) {
            const QString path = all.next();
            const QString source = stripBlockComments(readAll(path));
            static const QRegularExpression wrap(
                QStringLiteral("AppTheme\\.scaled\\(\\s*AppTheme\\.(\\w+)"));
            auto it = wrap.globalMatch(source);
            while (it.hasNext()) {
                if (tokenIsScaled(tokens, it.next().captured(1)))
                    doubleScaled << QFileInfo(path).fileName();
            }
        }
        QVERIFY2(doubleScaled.isEmpty(),
                 qPrintable(QStringLiteral("scaled() applied to a scaled token: %1")
                                .arg(doubleScaled.join(QStringLiteral(", ")))));
    }

    void roomListRowTextFollowsTheTextScale()
    {
        Scene scene;
        QVERIFY(loadScene(scene, R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 380
    height: 700
    visible: true
    RoomsPanel { anchors.fill: parent }
}
)QML", 380, 700));
        QTRY_VERIFY_WITH_TIMEOUT(
            visibleTextItem(scene.root, QStringLiteral("roomUnreadBadge")),
            kTimeoutMs);
        expectGrows(scene, QStringLiteral("roomUnreadBadge"), "room list row");
    }

    void timelineRowTextFollowsTheTextScale()
    {
        Scene scene;
        QVERIFY(loadScene(scene, R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 700
    height: 900
    visible: true
}
)QML", 700, 900));

        QVariantMap fixture;
        const auto roles = scene.controller->timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            fixture.insert(QString::fromUtf8(it.value()), QVariant{});
        fixture.insert(QStringLiteral("isVirtual"), false);
        fixture.insert(QStringLiteral("isStateActivity"), false);
        fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        fixture.insert(QStringLiteral("showSenderIdentity"), true);
        fixture.insert(QStringLiteral("itemId"), QStringLiteral("$scale:mock"));
        fixture.insert(QStringLiteral("eventId"), QStringLiteral("$scale:mock"));
        fixture.insert(QStringLiteral("sender"),
                       QStringLiteral("@fixture:mock.local"));
        fixture.insert(QStringLiteral("senderDisplayName"),
                       QStringLiteral("Fixture"));
        fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("F"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("Scale this text"));
        fixture.insert(QStringLiteral("messageSegments"), QVariantList{});
        fixture.insert(QStringLiteral("eventType"), 0);
        fixture.insert(QStringLiteral("status"), 0);
        fixture.insert(QStringLiteral("isOwn"), false);
        fixture.insert(QStringLiteral("replyToEventId"), QString{});
        fixture.insert(QStringLiteral("timestamp"),
                       QDateTime::currentDateTimeUtc());
        fixture.insert(QStringLiteral("isEncrypted"), false);
        fixture.insert(QStringLiteral("isDecrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), false);
        fixture.insert(QStringLiteral("redacted"), false);
        fixture.insert(QStringLiteral("isImage"), false);
        fixture.insert(QStringLiteral("isFile"), false);
        fixture.insert(QStringLiteral("reactions"), QVariantList{});
        scene.engine->rootContext()->setContextProperty(QStringLiteral("model"),
                                                        fixture);

        QQmlComponent component(scene.engine.get());
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    width: 700
    height: 900
    MessageDelegate {
        objectName: "timelineRow"
        width: parent.width
        isDirectRoom: false
    }
}
)QML", QUrl(QStringLiteral("qrc:/textscaletimeline.qml")));
        QVERIFY2(component.errors().isEmpty(),
                 qPrintable(component.errorString()));
        std::unique_ptr<QObject> rowOwner(component.create());
        auto *row = qobject_cast<QQuickItem *>(rowOwner.get());
        QVERIFY(row);
        row->setParentItem(scene.root);
        row->polish();
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(
            visibleTextItem(row, QStringLiteral("messageBody")), kTimeoutMs);
        expectGrows(scene, QStringLiteral("messageBody"), "timeline row");
    }

    void composerTextFollowsTheTextScale()
    {
        Scene scene;
        QVERIFY(loadScene(scene, R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 900
    height: 320
    visible: true
    MessageComposerBar { anchors.left: parent.left; anchors.right: parent.right
                         anchors.bottom: parent.bottom }
}
)QML", 900, 320));
        QTRY_VERIFY_WITH_TIMEOUT(
            visibleTextItem(scene.root,
                            QStringLiteral("composerFormatToggleGlyph")),
            kTimeoutMs);
        expectGrows(scene, QStringLiteral("composerFormatToggleGlyph"),
                    "composer");
    }

    void settingsTextFollowsTheTextScale()
    {
        Scene scene;
        QVERIFY(loadScene(scene, R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient
ApplicationWindow {
    width: 1100
    height: 900
    visible: true
    SettingsScreen { anchors.fill: parent; section: "appearance" }
}
)QML", 1100, 900));
        QTRY_VERIFY_WITH_TIMEOUT(
            visibleTextItem(scene.root, QStringLiteral("settingsHeaderTitle")),
            kTimeoutMs);
        expectGrows(scene, QStringLiteral("settingsHeaderTitle"), "settings");
    }
};

QTEST_MAIN(TextScaleQmlTest)
#include "TextScaleQmlTest.moc"
