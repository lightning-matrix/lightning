#include <QtTest/QtTest>

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>

#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiModelManager.h"
#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "matrix/MockMatrixClient.h"
#include "media/VoicePlaybackController.h"
#include "models/TimelineModel.h"

using lightning::ai::AiController;

namespace {

const QString kRoomId = QStringLiteral("!general:mock.local");
const QString kVoiceEvent = QStringLiteral("$voice");
const QString kTextEvent = QStringLiteral("$text");
const QString kImageEvent = QStringLiteral("$image");
const QString kSecondEvent = QStringLiteral("$second");

const char *kTimelineScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    width: 640
    height: 720
    visible: true
    Flickable {
        anchors.fill: parent
        contentHeight: column.implicitHeight
        Column {
            id: column
            width: parent.width
            Repeater {
                objectName: "transcriptRows"
                model: app.timeline
                delegate: MessageDelegate { width: column.width }
            }
        }
    }
}
)QML";

QVariantList transcriptSegments()
{
    return {
        QVariantMap{ { QStringLiteral("startMs"), 0 },
                     { QStringLiteral("endMs"), 1000 },
                     { QStringLiteral("text"), QStringLiteral("first") },
                     { QStringLiteral("uncertain"), false } },
        QVariantMap{ { QStringLiteral("startMs"), 1500 },
                     { QStringLiteral("endMs"), 2500 },
                     { QStringLiteral("text"), QStringLiteral("second") },
                     { QStringLiteral("uncertain"), true } },
    };
}

class FakeAi final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    int revision() const { return m_revision; }

    void setResult(const QString &eventId, const QString &capability,
                   const QString &state, const QString &text,
                   const QVariantList &segments)
    {
        m_eventId = eventId;
        m_capability = capability;
        m_state = state;
        m_text = text;
        m_segments = segments;
        ++m_revision;
        Q_EMIT revisionChanged();
    }

    void clearResult()
    {
        m_state = QStringLiteral("none");
        m_text.clear();
        m_segments.clear();
        ++m_revision;
        Q_EMIT revisionChanged();
    }

    Q_INVOKABLE QVariantMap resultForPane(const QString &, const QString &eventId,
                                           const QString &capability, const QString &) const
    {
        QVariantMap map;
        map.insert(QStringLiteral("state"), QStringLiteral("none"));
        map.insert(QStringLiteral("progress"), 0.0);
        map.insert(QStringLiteral("jobId"), 0);
        if (eventId != m_eventId || capability != m_capability
            || m_state == QLatin1String("none")) {
            return map;
        }
        map.insert(QStringLiteral("state"), m_state);
        map.insert(QStringLiteral("text"), m_text);
        map.insert(QStringLiteral("engineLabel"), QStringLiteral("Mock engine"));
        map.insert(QStringLiteral("segments"), m_segments);
        return map;
    }

    Q_INVOKABLE QVariantMap resultForPane(const QString &, const QString &eventId,
                                          const QString &capability,
                                          const QString &) const
    {
        return result(eventId, capability);
    }

    Q_INVOKABLE void discard(const QString &, const QString &) {}
    Q_INVOKABLE void discardForPane(const QString &, const QString &,
                                    const QString &, const QString &) {}
    Q_INVOKABLE void retry(const QString &, const QString &) {}
    Q_INVOKABLE void retryForPane(const QString &, const QString &,
                                  const QString &, const QString &) {}
    Q_INVOKABLE void cancelEvent(const QString &, const QString &) {}
    Q_INVOKABLE void cancel(quint64) {}

Q_SIGNALS:
    void revisionChanged();

private:
    QString m_eventId;
    QString m_capability;
    QString m_state = QStringLiteral("none");
    QString m_text;
    QVariantList m_segments;
    int m_revision = 0;
};

class FakeApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *ai READ ai CONSTANT)
    Q_PROPERTY(VoicePlaybackController *voicePlayback READ voicePlayback CONSTANT)

public:
    FakeApp(FakeAi *ai, VoicePlaybackController *playback, QObject *parent = nullptr)
        : QObject(parent), m_ai(ai), m_playback(playback)
    {
    }

    QObject *ai() const { return m_ai; }
    VoicePlaybackController *voicePlayback() const { return m_playback; }

private:
    FakeAi *m_ai;
    VoicePlaybackController *m_playback;
};

QQuickItem *findItem(QQuickItem *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    for (QQuickItem *child : root->childItems()) {
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

QString accessibleName(QQuickItem *item, const QString &name)
{
    return QQmlProperty::read(item, name, qmlContext(item)).toString();
}

QQuickItem *itemAt(QObject *repeater, int index)
{
    QQmlExpression expression(qmlContext(repeater), repeater,
                              QStringLiteral("itemAt(%1)").arg(index));
    return expression.evaluate().value<QQuickItem *>();
}

bool writeSilentWav(const QString &path, int seconds)
{
    const quint32 rate = 8000;
    const quint32 dataBytes = rate * 2 * quint32(seconds);
    QByteArray out;
    QDataStream s(&out, QIODevice::WriteOnly);
    s.setByteOrder(QDataStream::LittleEndian);
    s.writeRawData("RIFF", 4);
    s << quint32(36 + dataBytes);
    s.writeRawData("WAVE", 4);
    s.writeRawData("fmt ", 4);
    s << quint32(16) << quint16(1) << quint16(1) << rate << (rate * 2)
      << quint16(2) << quint16(16);
    s.writeRawData("data", 4);
    s << dataBytes;
    out.append(QByteArray(int(dataBytes), '\0'));
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(out) == out.size();
}

QVariantMap voiceMeta()
{
    QVariantMap meta;
    meta.insert(QStringLiteral("isVoice"), true);
    return meta;
}

} // namespace

class LocalAiTranscriptQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    QTemporaryDir m_media;
    QString m_clipOne;
    QString m_clipTwo;
    std::unique_ptr<AppController> m_controller;
    std::unique_ptr<FakeAi> m_fakeAi;
    std::unique_ptr<FakeApp> m_fakeApp;
    std::unique_ptr<VoicePlaybackController> m_playback;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    std::unique_ptr<QObject> m_sceneOwner;
    std::unique_ptr<QQuickWindow> m_window;
    QQuickItem *m_root = nullptr;
    QQuickItem *m_row = nullptr;
    AiController *m_ai = nullptr;

    QString storeRoot() const
    {
        return QString(m_dataHome.path())
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeModel()
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/mock-model");
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonObject record{
            { QStringLiteral("id"), QStringLiteral("mock-model") },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), QStringLiteral("Mock model") },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("transcription"),
                          QStringLiteral("translation") } },
            { QStringLiteral("languages"), QJsonArray{ QStringLiteral("en") } },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
                                      { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void loginController()
    {
        m_controller = std::make_unique<AppController>(
            AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(5000));
        m_controller->setCurrentRoomId(kRoomId);

        m_ai = qobject_cast<AiController *>(m_controller->ai());
        QVERIFY(m_ai);
        m_ai->engineRegistry()->setSearchDirectoriesForTest(
            { QFileInfo(QString::fromUtf8(AI_MOCK_RUNTIME)).absolutePath() });
        writeModel();
        m_ai->modelManager()->rescan();
        m_ai->setEnabled(true);
        m_ai->setCapabilityEnabled(QStringLiteral("transcription"), true);
        m_ai->setCapabilityEnabled(QStringLiteral("translation"), true);
        m_ai->setLabsVisible(true);

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->setSupportsMediaBridgeForTest(true);
        QFile voice(m_clipOne);
        QVERIFY(voice.open(QIODevice::ReadOnly));
        mock->setMediaBytesForTest(QStringLiteral("mk-voice"),
                                   voice.readAll(), QStringLiteral("audio/wav"));
    }

    void showLoaders()
    {
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("LocalAiResultLoaders"));
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_root = qobject_cast<QQuickItem *>(m_engine->rootObjects().first());
        QVERIFY(m_root);
        m_root->setProperty("roomId", kRoomId);
        m_root->setProperty("eventId", kVoiceEvent);
        m_root->setProperty("mediaKey", QStringLiteral("mk-voice"));
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(520, 480);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(520, 480));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
    }

    void appendModelEvent(const QString &eventId, TimelineEvent::Type type,
                          const QString &body, const QString &mediaKey,
                          bool voice)
    {
        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        TimelineEvent event;
        event.eventId = eventId;
        event.sender = QStringLiteral("@bob:mock.local");
        event.senderDisplayName = QStringLiteral("Bob");
        event.body = body;
        event.type = type;
        event.status = TimelineEvent::Sent;
        event.timestamp = QDateTime::currentDateTimeUtc();
        event.mediaKey = mediaKey;
        event.mediaSourceAvailable = !mediaKey.isEmpty();
        event.mediaIsVoice = voice;
        event.mediaMimetype = voice ? QStringLiteral("audio/ogg")
                                    : type == TimelineEvent::Image
                                      ? QStringLiteral("image/png") : QString();
        event.mediaFilename = body;
        event.mediaDurationMs = voice ? 4000 : 0;
        mock->appendEventForTest(kRoomId, event);
        QTRY_VERIFY([&] {
            const auto *model = m_controller->timeline();
            for (int row = 0; row < model->rowCount(); ++row) {
                if (model->eventIdAt(row) == eventId)
                    return true;
            }
            return false;
        }());
    }

    void appendVoiceRow()
    {
        appendModelEvent(kVoiceEvent, TimelineEvent::Audio,
                         QStringLiteral("voice.ogg"),
                         QStringLiteral("mk-voice"), true);
    }

    void appendTextRow()
    {
        appendModelEvent(kTextEvent, TimelineEvent::TextMessage,
                         QStringLiteral("Original body"), QString(), false);
    }

    void appendImageRow()
    {
        appendModelEvent(kImageEvent, TimelineEvent::Image,
                         QStringLiteral("photo.png"),
                         QStringLiteral("mk-image"), false);
    }

    void loadTimelineScene()
    {
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller.get());
        QQmlComponent component(m_engine.get());
        component.setData(QByteArray(kTimelineScene),
                          QUrl(QStringLiteral("qrc:/transcriptTimeline.qml")));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        m_sceneOwner.reset(component.create());
        QVERIFY(m_sceneOwner);
        auto *window = qobject_cast<QQuickWindow *>(m_sceneOwner.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        m_root = window->contentItem();
        QCoreApplication::processEvents();
        QTRY_VERIFY(findItem(m_root, QStringLiteral("transcriptRows")));
    }

    QQuickItem *rowForEvent(const QString &eventId)
    {
        if (!m_root)
            return nullptr;
        auto *repeater = findItem(m_root, QStringLiteral("transcriptRows"));
        if (!repeater)
            return nullptr;
        const auto *model = m_controller->timeline();
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->eventIdAt(row) == eventId)
                return itemAt(repeater, row);
        }
        return nullptr;
    }

    QString modelBody(const QString &eventId)
    {
        const auto *model = m_controller->timeline();
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->eventIdAt(row) == eventId) {
                return model->data(model->index(row, 0),
                                   TimelineModel::BodyRole).toString();
            }
        }
        return QString();
    }

    void openMenu(QQuickItem *row)
    {
        QVERIFY(row);
        QVERIFY(QMetaObject::invokeMethod(
            row, "openContextMenu",
            Q_ARG(QVariant, row->width() / 2),
            Q_ARG(QVariant, qMax<qreal>(8, row->height() / 2)),
            Q_ARG(QVariant, false)));
        QTRY_VERIFY(row->findChild<QQuickItem *>(
            QStringLiteral("localAiTranscribeMenuItem")));
    }

    QQuickItem *transcribeItem(QQuickItem *row)
    {
        return row ? row->findChild<QQuickItem *>(
                         QStringLiteral("localAiTranscribeMenuItem"))
                   : nullptr;
    }

    void startUnrelatedPlayback()
    {
        m_controller->voicePlayback()->setSourceResolverForTest(
            [this](const QString &mediaKey) {
                if (mediaKey == QLatin1String("mk-one"))
                    return QUrl::fromLocalFile(m_clipOne).toString();
                if (mediaKey == QLatin1String("mk-two"))
                    return QUrl::fromLocalFile(m_clipTwo).toString();
                return QString();
            });
        m_controller->voicePlayback()->play(
            QStringLiteral("$unrelated"), kRoomId, QStringLiteral("mk-one"),
            voiceMeta());
        QTRY_VERIFY(m_controller->voicePlayback()->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(
            m_controller->voicePlayback()->duration() > 1000, 5000);
        m_controller->voicePlayback()->pause();
        QTRY_VERIFY(!m_controller->voicePlayback()->playing());
    }

    void runVoiceTranscription(QQuickItem *row)
    {
        openMenu(row);
        auto *transcribe = transcribeItem(row);
        QVERIFY(transcribe);
        QTRY_VERIFY(transcribe->isVisible());
        QVERIFY(QMetaObject::invokeMethod(transcribe, "triggered"));
        QTRY_COMPARE_WITH_TIMEOUT(
            m_ai->result(kVoiceEvent, QStringLiteral("transcription"))
                .value(QStringLiteral("state")).toString(),
            QStringLiteral("done"), 20000);
    }

    QQuickItem *transcriptLoader(QQuickItem *row)
    {
        return row ? findItem(row,
                              QStringLiteral("localAiResultLoader_transcription"))
                   : nullptr;
    }

    int segmentCount(QQuickItem *row)
    {
        auto *loader = transcriptLoader(row);
        if (!loader)
            return -1;
        auto *block = loader->property("item").value<QQuickItem *>();
        if (!block)
            return -1;
        auto *repeater = block->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        return repeater ? repeater->property("count").toInt() : -1;
    }

    void loadResultBlock(const QString &capability, const QString &eventId,
                         const QString &mediaKey, const QVariantList &segments)
    {
        m_fakeAi = std::make_unique<FakeAi>();
        m_fakeAi->setResult(eventId, capability, QStringLiteral("done"),
                            QStringLiteral("result text"), segments);
        m_playback = std::make_unique<VoicePlaybackController>();
        m_fakeApp = std::make_unique<FakeApp>(m_fakeAi.get(), m_playback.get());
        m_engine = std::make_unique<QQmlApplicationEngine>();
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_fakeApp.get());
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("LocalAiResultBlock"));
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_root = qobject_cast<QQuickItem *>(m_engine->rootObjects().first());
        QVERIFY(m_root);
        m_root->setProperty("roomId", kRoomId);
        m_root->setProperty("eventId", eventId);
        m_root->setProperty("mediaKey", mediaKey);
        m_root->setProperty("capability", capability);
        m_window = std::make_unique<QQuickWindow>();
        m_window->resize(520, 480);
        m_root->setParentItem(m_window->contentItem());
        m_root->setSize(QSizeF(520, 480));
        m_window->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_window.get()));
        QCoreApplication::processEvents();
    }

    void installSources()
    {
        const QString one = QUrl::fromLocalFile(m_clipOne).toString();
        const QString two = QUrl::fromLocalFile(m_clipTwo).toString();
        m_playback->setSourceResolverForTest([one, two](const QString &mediaKey) {
            if (mediaKey == QLatin1String("mk-one"))
                return one;
            if (mediaKey == QLatin1String("mk-two"))
                return two;
            return QString();
        });
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_media.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        m_clipOne = m_media.filePath(QStringLiteral("one.wav"));
        m_clipTwo = m_media.filePath(QStringLiteral("two.wav"));
        QVERIFY(writeSilentWav(m_clipOne, 4));
        QVERIFY(writeSilentWav(m_clipTwo, 4));
    }

    void cleanup()
    {
        m_root = nullptr;
        m_row = nullptr;
        m_ai = nullptr;
        m_sceneOwner.reset();
        m_window.reset();
        m_engine.reset();
        m_fakeApp.reset();
        m_fakeAi.reset();
        m_playback.reset();
        m_controller.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
    }

    void aVoiceRowOffersTranscription()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        openMenu(row);
        auto *transcribe = transcribeItem(row);
        QVERIFY(transcribe);
        QTRY_VERIFY(transcribe->isVisible());
        auto *extract = row->findChild<QQuickItem *>(
            QStringLiteral("localAiExtractTextMenuItem"));
        QVERIFY(extract);
        QVERIFY(!extract->isVisible());
    }

    void aTextRowDoesNotOfferTranscription()
    {
        loginController();
        appendTextRow();
        loadTimelineScene();
        auto *row = rowForEvent(kTextEvent);
        QVERIFY(row);
        openMenu(row);
        auto *transcribe = transcribeItem(row);
        QVERIFY(transcribe);
        QTRY_VERIFY(!transcribe->isVisible());
    }

    void anImageRowDoesNotOfferTranscription()
    {
        loginController();
        appendImageRow();
        loadTimelineScene();
        auto *row = rowForEvent(kImageEvent);
        QVERIFY(row);
        openMenu(row);
        auto *transcribe = transcribeItem(row);
        QVERIFY(transcribe);
        QTRY_VERIFY(!transcribe->isVisible());
    }

    void transcribingAVoiceRowKeepsTheOriginalAndShowsTheTranscript()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        const QString originalBody = modelBody(kVoiceEvent);
        QCOMPARE(originalBody, QStringLiteral("voice.ogg"));
        runVoiceTranscription(row);

        auto *loader = transcriptLoader(row);
        QVERIFY(loader);
        QTRY_VERIFY(loader->property("active").toBool());
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QTRY_VERIFY(accessibleName(block, QStringLiteral("Accessible.name"))
                        .startsWith(QStringLiteral("Transcript:")));
        QCOMPARE(modelBody(kVoiceEvent), originalBody);

        auto *body = findItem(row, QStringLiteral("messageBody"));
        if (body)
            QCOMPARE(body->property("text").toString(), originalBody);
    }

    void onlyTranscriptionResultsExposeSegmentActions()
    {
        loadResultBlock(QStringLiteral("translation"), kSecondEvent,
                        QStringLiteral("mk-two"), transcriptSegments());
        auto *repeater = m_root->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 0);
        QCOMPARE(m_root->property("resultText").toString(),
                 QStringLiteral("result text"));

        cleanup();
        loadResultBlock(QStringLiteral("transcription"), kSecondEvent,
                        QStringLiteral("mk-two"), transcriptSegments());
        repeater = m_root->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
    }

    void aSegmentSwitchesToItsOriginatingClipBeforeSeeking()
    {
        loadResultBlock(QStringLiteral("transcription"), kSecondEvent,
                        QStringLiteral("mk-two"), transcriptSegments());
        installSources();
        m_playback->play(kTextEvent, kRoomId, QStringLiteral("mk-one"),
                         voiceMeta());
        QTRY_VERIFY(m_playback->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->duration() > 1000, 5000);
        m_playback->pause();
        QTRY_VERIFY(!m_playback->playing());

        auto *repeater = m_root->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
        QQuickItem *second = itemAt(repeater, 1);
        QVERIFY(second);
        QVERIFY(QMetaObject::invokeMethod(second, "clicked"));

        QTRY_COMPARE(m_playback->eventId(), kSecondEvent);
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->loaded()
                                     && m_playback->seekable(), 5000);
        QTRY_VERIFY(qAbs(m_playback->position() - 1500) < 250);
    }

    void aRefreshedTranscriptSwitchesReplacementMediaForTheSameEvent()
    {
        loadResultBlock(QStringLiteral("transcription"), kSecondEvent,
                        QStringLiteral("mk-two"), transcriptSegments());
        installSources();
        m_playback->play(kSecondEvent, kRoomId, QStringLiteral("mk-one"),
                         voiceMeta());
        QTRY_VERIFY(m_playback->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->duration() > 1000, 5000);
        m_playback->pause();
        QCOMPARE(m_playback->mediaKey(), QStringLiteral("mk-one"));

        auto *repeater = m_root->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
        QQuickItem *second = itemAt(repeater, 1);
        QVERIFY(second);
        QVERIFY(QMetaObject::invokeMethod(second, "clicked"));

        QTRY_COMPARE(m_playback->mediaKey(), QStringLiteral("mk-two"));
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->loaded()
                                     && m_playback->seekable(), 5000);
        QTRY_VERIFY(qAbs(m_playback->position() - 1500) < 250);
    }

    void aSegmentWithoutMediaDoesNotSeekAnotherClip()
    {
        loadResultBlock(QStringLiteral("transcription"), kSecondEvent,
                        QString{}, transcriptSegments());
        installSources();
        m_playback->play(kTextEvent, kRoomId, QStringLiteral("mk-one"),
                         voiceMeta());
        QTRY_VERIFY(m_playback->loaded());
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->duration() > 1000, 5000);
        m_playback->pause();
        QTRY_VERIFY_WITH_TIMEOUT(m_playback->seekable(), 5000);
        m_playback->seek(0);
        QTRY_VERIFY(m_playback->position() < 100);

        auto *repeater = m_root->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
        QQuickItem *second = itemAt(repeater, 1);
        QVERIFY(second);
        QVERIFY(QMetaObject::invokeMethod(second, "clicked"));
        QTest::qWait(300);

        QCOMPARE(m_playback->eventId(), kTextEvent);
        QVERIFY2(qAbs(m_playback->position()) < 500,
                 qPrintable(QStringLiteral("seeked another clip to %1")
                                .arg(m_playback->position())));
    }

    void removingTheEventRowWithdrawsTheSegmentAction()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        runVoiceTranscription(row);
        auto *loader = transcriptLoader(row);
        QVERIFY(loader);
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        auto *repeater = block->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 2);
        startUnrelatedPlayback();

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        int rowIndex = -1;
        const auto *model = m_controller->timeline();
        for (int index = 0; index < model->rowCount(); ++index) {
            if (model->eventIdAt(index) == kVoiceEvent) {
                rowIndex = index;
                break;
            }
        }
        QVERIFY(rowIndex >= 0);
        QVERIFY(QMetaObject::invokeMethod(
            mock, "eventRemovedAt", Q_ARG(QString, kRoomId),
            Q_ARG(int, rowIndex)));

        QTRY_VERIFY(!rowForEvent(kVoiceEvent));
        QCOMPARE(m_controller->voicePlayback()->eventId(),
                 QStringLiteral("$unrelated"));
        QCOMPARE(m_controller->voicePlayback()->mediaKey(),
                 QStringLiteral("mk-one"));
    }

    void redactingTheSourceRemovesTheTranscript()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        runVoiceTranscription(row);
        auto *loader = transcriptLoader(row);
        QVERIFY(loader);
        QTRY_VERIFY(loader->property("active").toBool());
        QTRY_COMPARE(segmentCount(row), 2);
        startUnrelatedPlayback();

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->redactEvent(kRoomId, kVoiceEvent, QStringLiteral("test"));

        QTRY_VERIFY(!loader->property("active").toBool());
        QCOMPARE(m_controller->voicePlayback()->eventId(),
                 QStringLiteral("$unrelated"));
        QCOMPARE(m_controller->voicePlayback()->mediaKey(),
                 QStringLiteral("mk-one"));
    }

    void editingTheSourceDropsTheStaleTranscript()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        runVoiceTranscription(row);
        auto *loader = transcriptLoader(row);
        QVERIFY(loader);
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QTRY_VERIFY(block->property("resultText").toString().length() > 0);
        QTRY_COMPARE(segmentCount(row), 2);
        startUnrelatedPlayback();

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        mock->editMessage(kRoomId, kVoiceEvent,
                          QStringLiteral("edited voice.ogg"));

        QTRY_COMPARE(m_ai->result(kVoiceEvent, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(block->property("resultText").toString(), QString());
        auto *repeater = block->findChild<QObject *>(
            QStringLiteral("localAiSegments"));
        if (repeater)
            QTRY_COMPARE(repeater->property("count").toInt(), 0);
        QCOMPARE(m_controller->voicePlayback()->eventId(),
                 QStringLiteral("$unrelated"));
        QCOMPARE(m_controller->voicePlayback()->mediaKey(),
                 QStringLiteral("mk-one"));
    }

    void replacingTheSourceDropsTheStaleTranscript()
    {
        loginController();
        appendVoiceRow();
        loadTimelineScene();
        auto *row = rowForEvent(kVoiceEvent);
        QVERIFY(row);
        runVoiceTranscription(row);
        auto *loader = transcriptLoader(row);
        QVERIFY(loader);
        QQuickItem *block = nullptr;
        QTRY_VERIFY((block = loader->property("item").value<QQuickItem *>()));
        QTRY_VERIFY(block->property("resultText").toString().length() > 0);
        QTRY_COMPARE(segmentCount(row), 2);
        startUnrelatedPlayback();

        auto *mock = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(mock);
        TimelineEvent replacement;
        replacement.eventId = kVoiceEvent;
        replacement.sender = QStringLiteral("@bob:mock.local");
        replacement.body = QStringLiteral("replacement.ogg");
        replacement.type = TimelineEvent::Audio;
        replacement.mediaKey = QStringLiteral("mk-voice");
        replacement.mediaSourceAvailable = true;
        replacement.mediaIsVoice = true;
        replacement.timestamp = QDateTime::currentDateTimeUtc();
        mock->replaceEventForTest(kRoomId, kVoiceEvent, replacement);

        QTRY_COMPARE(m_ai->result(kVoiceEvent, QStringLiteral("transcription"))
                         .value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(block->property("resultText").toString(), QString());
        QCOMPARE(m_controller->voicePlayback()->eventId(),
                 QStringLiteral("$unrelated"));
        QCOMPARE(m_controller->voicePlayback()->mediaKey(),
                 QStringLiteral("mk-one"));
    }
};

QTEST_MAIN(LocalAiTranscriptQmlTest)
#include "LocalAiTranscriptQmlTest.moc"
