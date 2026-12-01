#include "ai/AiController.h"
#include "ai/AiPreparers.h"
#include "ai/AiTypes.h"
#include "ai/TranscriptionPreparer.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "media/MediaBridge.h"
#include "models/TimelineModel.h"

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QStringList>
#include <QDir>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <cmath>
#include <cstring>
#include <memory>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::PreparerContext;
using lightning::ai::SourcePreparer;

namespace {

constexpr double kPi = 3.14159265358979323846;

QByteArray makeWav(int sampleRate, int channels, int frames, double frequency,
                   double amplitude)
{
    const int dataSize = frames * channels * 2;
    QByteArray wav(44 + dataSize, Qt::Uninitialized);
    char *data = wav.data();
    auto write32 = [data](int offset, quint32 value) {
        qToLittleEndian(value, data + offset);
    };
    auto write16 = [data](int offset, quint16 value) {
        qToLittleEndian(value, data + offset);
    };
    std::memcpy(data, "RIFF", 4);
    write32(4, quint32(36 + dataSize));
    std::memcpy(data + 8, "WAVE", 4);
    std::memcpy(data + 12, "fmt ", 4);
    write32(16, 16);
    write16(20, 1);
    write16(22, quint16(channels));
    write32(24, quint32(sampleRate));
    write32(28, quint32(sampleRate * channels * 2));
    write16(32, quint16(channels * 2));
    write16(34, 16);
    std::memcpy(data + 36, "data", 4);
    write32(40, quint32(dataSize));
    for (int frame = 0; frame < frames; ++frame) {
        const double value = amplitude * 32767.0
            * std::sin(2.0 * kPi * frequency * frame / double(sampleRate));
        const qint16 sample = qint16(std::lround(value));
        for (int channel = 0; channel < channels; ++channel) {
            qToLittleEndian(sample,
                            data + 44 + (frame * channels + channel) * 2);
        }
    }
    return wav;
}

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    struct Fetch
    {
        quint64 opId = 0;
        QString key;
        int kind = 0;
    };
    QList<Fetch> fetches;
    QHash<QString, QList<TimelineEvent>> events;

    bool supportsMediaBridge() const override { return true; }
    quint64 fetchMedia(const QString &mediaKey, int kind, int) override
    {
        const quint64 op = nextOp++;
        fetches.append({ op, mediaKey, kind });
        return op;
    }
    quint64 fetchMxcThumbnail(const QString &mxc, int, int) override
    {
        const quint64 op = nextOp++;
        fetches.append({ op, mxc, 2 });
        return op;
    }
    void succeed(const QByteArray &bytes, const QString &mime = QStringLiteral("audio/wav"))
    {
        if (fetches.isEmpty())
            return;
        const Fetch fetch = fetches.takeFirst();
        Q_EMIT mediaReady(fetch.opId, fetch.key, fetch.kind, bytes, mime,
                          fetch.key);
    }
    void fail(const QString &category = QStringLiteral("unavailable"))
    {
        if (fetches.isEmpty())
            return;
        const Fetch fetch = fetches.takeFirst();
        Q_EMIT mediaFailed(fetch.opId, fetch.key, fetch.kind, category);
    }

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
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return events.value(roomId);
    }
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
};

} // namespace

class AiTranscriptionTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_cacheHome;
    FakeClient *m_client = nullptr;
    std::unique_ptr<MediaBridge> m_bridge;
    std::unique_ptr<TimelineModel> m_model;
    QByteArray m_wav;

    const QString m_room = QStringLiteral("!room:example.org");
    const QString m_event = QStringLiteral("$voice");

    TimelineEvent voiceEvent() const
    {
        TimelineEvent event;
        event.eventId = m_event;
        event.roomId = m_room;
        event.sender = QStringLiteral("@alice:example.org");
        event.senderDisplayName = QStringLiteral("Alice");
        event.type = TimelineEvent::Audio;
        event.status = TimelineEvent::Sent;
        event.mediaIsVoice = true;
        event.mediaKey = QStringLiteral("media:voice");
        event.mediaSourceAvailable = true;
        event.mediaMimetype = QStringLiteral("audio/wav");
        event.mediaDurationMs = 100;
        event.mediaSize = m_wav.size();
        event.timestamp = QDateTime::currentDateTimeUtc();
        return event;
    }

    void setEvents(const QList<TimelineEvent> &events)
    {
        m_client->events.insert(m_room, events);
        m_model->reloadFromBackend();
    }

    void setEvent(const TimelineEvent &event)
    {
        setEvents({ event });
    }

    PreparerContext context()
    {
        PreparerContext context;
        context.client = m_client;
        context.media = m_bridge.get();
        context.modelFor = [this](const QString &roomId, const QString &) {
            return roomId == m_room ? m_model.get() : nullptr;
        };
        return context;
    }

    std::unique_ptr<SourcePreparer> makePreparer()
    {
        return lightning::ai::createTranscriptionPreparer(context());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_cacheHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_CACHE_HOME", m_cacheHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        qRegisterMetaType<lightning::ai::JobResult>("lightning::ai::JobResult");
        m_wav = makeWav(16000, 1, 1600, 440.0, 0.5);
    }

    void init()
    {
        m_client = new FakeClient;
        m_bridge = std::make_unique<MediaBridge>();
        m_bridge->setClient(m_client);
        m_model = std::make_unique<TimelineModel>();
        m_model->setClient(m_client);
        m_model->setRoomId(m_room);
        setEvent(voiceEvent());
        m_client->fetches.clear();
    }

    void cleanup()
    {
        m_model.reset();
        m_bridge.reset();
        delete m_client;
        m_client = nullptr;
    }

    void acceptsOnlySentVoiceAndAudioRows()
    {
        auto preparer = makePreparer();
        QVERIFY(preparer);

        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent image = voiceEvent();
        image.type = TimelineEvent::Image;
        image.mediaIsVoice = false;
        setEvent(image);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent text = voiceEvent();
        text.type = TimelineEvent::TextMessage;
        text.mediaIsVoice = false;
        setEvent(text);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent redacted = voiceEvent();
        redacted.redacted = true;
        setEvent(redacted);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent undecryptable = voiceEvent();
        undecryptable.undecryptable = true;
        setEvent(undecryptable);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent echo = voiceEvent();
        echo.isLocalEcho = true;
        setEvent(echo);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent sending = voiceEvent();
        sending.status = TimelineEvent::Sending;
        setEvent(sending);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent noSource = voiceEvent();
        noSource.mediaSourceAvailable = false;
        setEvent(noSource);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent noKey = voiceEvent();
        noKey.mediaKey.clear();
        setEvent(noKey);
        QVERIFY(!preparer->accepts(m_room, m_event));
    }

    void spoilerNeedsRevealConsent()
    {
        TimelineEvent event = voiceEvent();
        event.mediaSpoiler = true;
        setEvent(event);

        auto preparer = makePreparer();
        bool called = false;
        bool hadRequest = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {}, [&](std::optional<JobRequest> request,
                                                   ErrorCode result) {
            called = true;
            hadRequest = request.has_value();
            error = result;
        });
        QVERIFY(called);
        QVERIFY(!hadRequest);
        QCOMPARE(error, ErrorCode::SourceUnavailable);
        QCOMPARE(m_client->fetches.size(), 0);

        bool revealedCalled = false;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("revealed"), true } },
                          [&](std::optional<JobRequest>, ErrorCode) {
                              revealedCalled = true;
                          });
        QVERIFY(!revealedCalled);
        QCOMPARE(m_client->fetches.size(), 1);
    }

    void preparesBoundedMono16kPayload()
    {
        auto preparer = makePreparer();
        bool called = false;
        std::optional<JobRequest> prepared;
        ErrorCode error = ErrorCode::None;
        const QString originalBody =
            m_model->data(m_model->index(0, 0), TimelineModel::BodyRole).toString();

        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            prepared = std::move(request);
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(m_wav);
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);

        QCOMPARE(error, ErrorCode::None);
        QVERIFY(prepared.has_value());
        const JobRequest &request = *prepared;
        QCOMPARE(request.capability, Capability::Transcription);
        QCOMPARE(request.source.accountId, QStringLiteral("@me:example.org"));
        QCOMPARE(request.source.roomId, m_room);
        QCOMPARE(request.source.eventIds, QStringList{ m_event });
        QVERIFY(request.source.threadRootId.isEmpty());
        QCOMPARE(request.source.contentHash.size(), 32);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("pcm16"));
        QCOMPARE(request.payloadInfo.value(QStringLiteral("sampleRate")).toInt(),
                 16000);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("channels")).toInt(), 1);
        QCOMPARE(request.payload.size(), qsizetype(1600 * 2));
        QCOMPARE(m_model->data(m_model->index(0, 0), TimelineModel::BodyRole)
                     .toString(),
                 originalBody);
    }

    void malformedAudioIsUnsupported()
    {
        auto preparer = makePreparer();
        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(QByteArrayLiteral("not an audio container"));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QCOMPARE(error, ErrorCode::UnsupportedFormat);
    }

    void oversizedDurationIsRejectedBeforeFetch()
    {
        TimelineEvent event = voiceEvent();
        event.mediaDurationMs = 21 * 60 * 1000;
        setEvent(event);

        auto preparer = makePreparer();
        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::InputTooLarge);
        QCOMPARE(m_client->fetches.size(), 0);
    }

    void oversizedMediaBytesAreRejected()
    {
        TimelineEvent event = voiceEvent();
        event.mediaSize = 0;
        setEvent(event);

        auto preparer = makePreparer();
        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(QByteArray(50 * 1024 * 1024 + 1, '\0'));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QCOMPARE(error, ErrorCode::InputTooLarge);
    }

    void concurrentClaimantStillReceivesTheBytes()
    {
        bool claimantOk = false;
        QByteArray claimantBytes;
        connect(m_bridge.get(), &MediaBridge::mediaBytesForStar, this,
                [&](const QString &, bool ok, const QByteArray &bytes,
                    const QString &) {
            claimantOk = ok;
            claimantBytes = bytes;
        });

        auto preparer = makePreparer();
        bool called = false;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest>, ErrorCode) {
            called = true;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(m_wav);
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QVERIFY(claimantOk);
        QCOMPARE(claimantBytes, m_wav);
    }

    void equalLengthDifferentBytesChangeIdentity()
    {
        const QByteArray first = makeWav(16000, 1, 1600, 440.0, 0.5);
        const QByteArray second = makeWav(16000, 1, 1600, 880.0, 0.5);
        QCOMPARE(first.size(), second.size());

        auto prepareHash = [this](const QByteArray &bytes) {
            auto preparer = makePreparer();
            bool called = false;
            QByteArray hash;
            preparer->prepare(m_room, m_event, {},
                              [&](std::optional<JobRequest> request,
                                  ErrorCode) {
                called = true;
                if (request)
                    hash = request->source.contentHash;
            });
            m_client->succeed(bytes);
            for (int i = 0; i < 1500 && !called; ++i)
                QTest::qWait(10);
            return hash;
        };

        const QByteArray firstHash = prepareHash(first);
        const QByteArray secondHash = prepareHash(second);
        QVERIFY(!firstHash.isEmpty());
        QVERIFY(!secondHash.isEmpty());
        QVERIFY(firstHash != secondHash);
    }

    void replacementDuringDecodeCannotPublish()
    {
        auto preparer = makePreparer();
        bool called = false;
        ErrorCode error = ErrorCode::None;
        bool published = false;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            error = result;
            published = request.has_value();
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(m_wav);

        TimelineEvent replaced = voiceEvent();
        replaced.mediaDurationMs = 200;
        setEvent(replaced);

        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QCOMPARE(error, ErrorCode::SourceChanged);
        QVERIFY(!published);
    }

    void cancellationDropsThePendingPreparation()
    {
        auto preparer = makePreparer();
        bool called = false;
        preparer->prepare(m_room, m_event, {},
                          [&](std::optional<JobRequest>, ErrorCode) {
            called = true;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        preparer.reset();
        m_client->succeed(m_wav);
        QTest::qWait(200);
        QVERIFY(!called);
    }

    void factoryRequiresAModelResolver()
    {
        QVERIFY(makePreparer());
        PreparerContext empty;
        QVERIFY(!lightning::ai::createTranscriptionPreparer(empty));
    }
};

QTEST_MAIN(AiTranscriptionTest)
#include "AiTranscriptionTest.moc"
