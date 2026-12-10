#include "ai/AiPreparers.h"
#include "ai/AiTypes.h"
#include "ai/OcrPreparer.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "media/MediaBridge.h"
#include "models/TimelineModel.h"

#include <QBuffer>
#include <QDateTime>
#include <QHash>
#include <QImage>
#include <QImageWriter>
#include <QList>
#include <QStringList>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <cstring>
#include <memory>

using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::PreparerContext;
using lightning::ai::SourcePreparer;
using lightning::ai::SourceScope;

namespace {

QByteArray encodeImage(const QImage &image, const QByteArray &format)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    QImageWriter writer(&buffer, format);
    return writer.write(image) ? bytes : QByteArray();
}

QByteArray makePng(int width, int height, int gray = 0xff)
{
    QImage image(width, height, QImage::Format_Grayscale8);
    image.fill(gray);
    return encodeImage(image, QByteArrayLiteral("png"));
}

quint32 crc32(const char *data, int length)
{
    static quint32 table[256];
    static bool ready = false;
    if (!ready) {
        for (quint32 i = 0; i < 256; ++i) {
            quint32 value = i;
            for (int bit = 0; bit < 8; ++bit)
                value = (value & 1u) ? 0xedb88320u ^ (value >> 1)
                                     : value >> 1;
            table[i] = value;
        }
        ready = true;
    }
    quint32 value = 0xffffffffu;
    for (int i = 0; i < length; ++i)
        value = table[(value ^ static_cast<unsigned char>(data[i])) & 0xffu]
            ^ (value >> 8);
    return value ^ 0xffffffffu;
}

QByteArray pngChunk(const char *type, const QByteArray &data)
{
    QByteArray out;
    auto put32 = [&out](quint32 value) {
        char bytes[4];
        qToBigEndian(value, bytes);
        out.append(bytes, 4);
    };
    put32(quint32(data.size()));
    out.append(type, 4);
    out.append(data);
    const QByteArray crcInput = QByteArray(type, 4) + data;
    put32(crc32(crcInput.constData(), int(crcInput.size())));
    return out;
}

QByteArray bmpHeader(int width, int height)
{
    QByteArray bmp(54, '\0');
    bmp[0] = 'B';
    bmp[1] = 'M';
    const auto put32 = [&bmp](int at, quint32 value) {
        qToLittleEndian(value, bmp.data() + at);
    };
    const auto put16 = [&bmp](int at, quint16 value) {
        qToLittleEndian(value, bmp.data() + at);
    };
    put32(2, 54);
    put32(10, 54);
    put32(14, 40);
    put32(18, quint32(width));
    put32(22, quint32(height));
    put16(26, 1);
    put16(28, 24);
    return bmp;
}

QByteArray animatedPng()
{
    QByteArray png = makePng(16, 16);
    if (png.size() < 33)
        return png;
    QByteArray control;
    char bytes[4];
    qToBigEndian(quint32(2), bytes);
    control.append(bytes, 4);
    control.append(QByteArray(4, '\0'));
    png.insert(33, pngChunk("acTL", control));
    return png;
}

QByteArray makeGif(int width, int height, int frames)
{
    QByteArray gif("GIF89a");
    const auto le16 = [&gif](int value) {
        gif.append(char(value & 0xff));
        gif.append(char((value >> 8) & 0xff));
    };
    le16(width);
    le16(height);
    gif.append(char(0x80));
    gif.append('\0');
    gif.append('\0');
    gif.append(QByteArray("\xff\x00\x00\x00\x00\xff", 6));
    gif.append(QByteArray("\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19));
    for (int i = 0; i < frames; ++i) {
        gif.append(QByteArray("\x21\xf9\x04\x00\x0a\x00\x00\x00", 8));
        gif.append(char(0x2c));
        le16(0);
        le16(0);
        le16(1);
        le16(1);
        gif.append('\0');
        gif.append(char(0x02));
        gif.append(QByteArray("\x02\x44\x01\x00", 4));
    }
    gif.append(char(0x3b));
    return gif;
}

QByteArray animatedWebp(int width, int height)
{
    QByteArray webp("RIFF");
    webp.append(QByteArray("\x16\x00\x00\x00", 4));
    webp.append("WEBPVP8X");
    webp.append(QByteArray("\x0a\x00\x00\x00", 4));
    webp.append(char(0x02));
    webp.append(QByteArray(3, '\0'));
    for (const int value : { width - 1, height - 1 }) {
        webp.append(char(value & 0xff));
        webp.append(char((value >> 8) & 0xff));
        webp.append(char((value >> 16) & 0xff));
    }
    return webp;
}

QByteArray makeTiff(int width, int height, const QList<int> &pageValues)
{
    const int pages = int(pageValues.size());
    const qsizetype ifdSize = 2 + 10 * 12 + 4;
    const qsizetype dataStart = 8 + pages * ifdSize;
    const qsizetype pageBytes = qsizetype(width) * height;
    QByteArray tiff(dataStart + pages * pageBytes, '\0');
    auto put16 = [&tiff](qsizetype at, quint16 value) {
        qToLittleEndian(value, tiff.data() + at);
    };
    auto put32 = [&tiff](qsizetype at, quint32 value) {
        qToLittleEndian(value, tiff.data() + at);
    };
    tiff[0] = 'I';
    tiff[1] = 'I';
    put16(2, 42);
    put32(4, 8);
    for (int page = 0; page < pages; ++page) {
        const qsizetype ifd = 8 + page * ifdSize;
        const qsizetype data = dataStart + page * pageBytes;
        put16(ifd, 10);
        int entry = 0;
        const auto add = [&](quint16 tag, quint16 type, quint32 count,
                             quint32 value) {
            const qsizetype at = ifd + 2 + entry * 12;
            ++entry;
            put16(at, tag);
            put16(at + 2, type);
            put32(at + 4, count);
            put32(at + 8, value);
        };
        add(256, 3, 1, quint32(width));
        add(257, 3, 1, quint32(height));
        add(258, 3, 1, 8);
        add(259, 3, 1, 1);
        add(262, 3, 1, 1);
        add(273, 4, 1, quint32(data));
        add(277, 3, 1, 1);
        add(278, 4, 1, quint32(height));
        add(279, 4, 1, quint32(pageBytes));
        add(284, 3, 1, 1);
        put32(ifd + 2 + 10 * 12,
              page + 1 < pages ? quint32(8 + (page + 1) * ifdSize) : 0);
        std::memset(tiff.data() + data, pageValues.at(page),
                    size_t(pageBytes));
    }
    return tiff;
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
    void succeed(const QByteArray &bytes,
                 const QString &mime = QStringLiteral("image/png"))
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
    QString currentUserId() const override
    {
        return QStringLiteral("@me:example.org");
    }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return events.value(roomId);
    }
    QString displayNameFor(const QString &, const QString &id) const override
    {
        return id;
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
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

class AiOcrTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_cacheHome;
    FakeClient *m_client = nullptr;
    std::unique_ptr<MediaBridge> m_bridge;
    std::unique_ptr<TimelineModel> m_model;
    bool m_hideMedia = false;

    const QString m_room = QStringLiteral("!room:example.org");
    const QString m_event = QStringLiteral("$image");
    const QString m_mediaKey = QStringLiteral("media:image");

    TimelineEvent imageEvent(int width = 64, int height = 48) const
    {
        TimelineEvent event;
        event.eventId = m_event;
        event.roomId = m_room;
        event.sender = QStringLiteral("@alice:example.org");
        event.senderDisplayName = QStringLiteral("Alice");
        event.type = TimelineEvent::Image;
        event.status = TimelineEvent::Sent;
        event.mediaKey = m_mediaKey;
        event.mediaSourceAvailable = true;
        event.mediaThumbAvailable = true;
        event.mediaMimetype = QStringLiteral("image/png");
        event.mediaWidth = width;
        event.mediaHeight = height;
        event.mediaSize = 1024;
        event.timestamp = QDateTime::currentDateTimeUtc();
        return event;
    }

    void setEvents(const QList<TimelineEvent> &events)
    {
        m_client->events.insert(m_room, events);
        m_model->reloadFromBackend();
    }

    void setEvent(const TimelineEvent &event) { setEvents({ event }); }

    PreparerContext context()
    {
        PreparerContext context;
        context.client = m_client;
        context.media = m_bridge.get();
        context.modelFor = [this](const QString &roomId, const QString &) {
            return roomId == m_room ? m_model.get() : nullptr;
        };
        context.modelForSource = [this](const SourceScope &source,
                                        const QString &) {
            return source.roomId == m_room ? m_model.get() : nullptr;
        };
        context.isMediaHidden = [this](const QString &key) {
            return m_hideMedia
                && (key == m_mediaKey || key == m_event);
        };
        return context;
    }

    std::unique_ptr<SourcePreparer> makePreparer()
    {
        return lightning::ai::createOcrPreparer(context());
    }

    static void prepare(SourcePreparer *preparer,
                        std::function<void(std::optional<JobRequest>,
                                           ErrorCode)> done,
                        const QVariantMap &params = {})
    {
        QVERIFY(preparer);
        preparer->prepare(QStringLiteral("!room:example.org"),
                          QStringLiteral("$image"), params, std::move(done));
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
    }

    void init()
    {
        m_hideMedia = false;
        m_client = new FakeClient;
        m_bridge = std::make_unique<MediaBridge>();
        m_bridge->setClient(m_client);
        m_model = std::make_unique<TimelineModel>();
        m_model->setClient(m_client);
        m_model->setRoomId(m_room);
        setEvent(imageEvent());
        m_client->fetches.clear();
    }

    void cleanup()
    {
        m_model.reset();
        m_bridge.reset();
        delete m_client;
        m_client = nullptr;
    }

    void acceptsOnlySupportedImageRows()
    {
        auto preparer = makePreparer();
        QVERIFY(preparer);
        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent file = imageEvent();
        file.type = TimelineEvent::File;
        file.mediaMimetype = QStringLiteral("image/png");
        setEvent(file);
        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent gif = imageEvent();
        gif.mediaMimetype = QStringLiteral("image/gif");
        setEvent(gif);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent svg = imageEvent();
        svg.mediaMimetype = QStringLiteral("image/svg+xml");
        setEvent(svg);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent nonImage = imageEvent();
        nonImage.type = TimelineEvent::File;
        nonImage.mediaMimetype = QStringLiteral("application/pdf");
        setEvent(nonImage);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent text = imageEvent();
        text.type = TimelineEvent::TextMessage;
        setEvent(text);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent redacted = imageEvent();
        redacted.redacted = true;
        setEvent(redacted);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent undecryptable = imageEvent();
        undecryptable.undecryptable = true;
        setEvent(undecryptable);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent echo = imageEvent();
        echo.isLocalEcho = true;
        setEvent(echo);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent sending = imageEvent();
        sending.status = TimelineEvent::Sending;
        setEvent(sending);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent failed = imageEvent();
        failed.status = TimelineEvent::Failed;
        setEvent(failed);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent noSource = imageEvent();
        noSource.mediaSourceAvailable = false;
        setEvent(noSource);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent noKey = imageEvent();
        noKey.mediaKey.clear();
        setEvent(noKey);
        QVERIFY(!preparer->accepts(m_room, m_event));

        setEvent(imageEvent());
        m_hideMedia = true;
        QVERIFY(!preparer->accepts(m_room, m_event));
        m_hideMedia = false;
        QVERIFY(preparer->accepts(m_room, m_event));
    }

    void mislabeledSvgAndAnimatedFormatsAreRefused()
    {
        const QList<QByteArray> refused{
            QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"),
            makeGif(16, 16, 2),
            animatedPng(),
            animatedWebp(16, 16),
        };
        for (const QByteArray &bytes : refused) {
            auto preparer = makePreparer();
            QVERIFY(preparer);
            bool called = false;
            ErrorCode error = ErrorCode::None;
            prepare(preparer.get(),
                    [&](std::optional<JobRequest>, ErrorCode result) {
                called = true;
                error = result;
            });
            QCOMPARE(m_client->fetches.size(), 1);
            m_client->succeed(bytes);
            QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
            QCOMPARE(error, ErrorCode::UnsupportedFormat);
            m_client->fetches.clear();
        }
    }

    void hiddenAndSpoileredMediaNeedConsent()
    {
        auto hiddenPreparer = makePreparer();
        QVERIFY(hiddenPreparer);
        m_hideMedia = true;
        bool hiddenCalled = false;
        ErrorCode hiddenError = ErrorCode::None;
        prepare(hiddenPreparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            hiddenCalled = true;
            hiddenError = result;
        });
        QVERIFY(hiddenCalled);
        QCOMPARE(hiddenError, ErrorCode::SourceUnavailable);
        QCOMPARE(m_client->fetches.size(), 0);
        m_hideMedia = false;

        TimelineEvent spoiler = imageEvent();
        spoiler.mediaSpoiler = true;
        spoiler.mediaSpoilerReason = QStringLiteral("Spoiler");
        setEvent(spoiler);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        QVERIFY(preparer->accepts(m_room, m_event));

        bool coveredCalled = false;
        ErrorCode coveredError = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            coveredCalled = true;
            coveredError = result;
        });
        QVERIFY(coveredCalled);
        QCOMPARE(coveredError, ErrorCode::SourceUnavailable);
        QCOMPARE(m_client->fetches.size(), 0);

        bool revealedCalled = false;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode) {
            revealedCalled = true;
        }, { { QStringLiteral("revealed"), true } });
        QCOMPARE(m_client->fetches.size(), 1);
        QVERIFY(!revealedCalled);
    }

    void preparesScaledGray8ForHugeImage()
    {
        const QByteArray png = makePng(9000, 3000, 0x40);
        QVERIFY(!png.isEmpty());
        TimelineEvent event = imageEvent(9000, 3000);
        event.mediaSize = png.size();
        setEvent(event);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        std::optional<JobRequest> prepared;
        ErrorCode error = ErrorCode::None;
        const QString originalBody =
            m_model->data(m_model->index(0, 0), TimelineModel::BodyRole)
                .toString();
        prepare(preparer.get(),
                [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            prepared = std::move(request);
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(png);
        QTRY_VERIFY_WITH_TIMEOUT(called, 60000);

        QCOMPARE(error, ErrorCode::None);
        QVERIFY(prepared.has_value());
        const JobRequest &request = *prepared;
        QCOMPARE(request.capability, Capability::Ocr);
        QCOMPARE(request.source.accountId, QStringLiteral("@me:example.org"));
        QCOMPARE(request.source.roomId, m_room);
        QCOMPARE(request.source.eventIds, QStringList{ m_event });
        QCOMPARE(request.source.contentHash.size(), 32);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("gray8"));
        QCOMPARE(request.payloadInfo.value(QStringLiteral("width")).toInt(),
                 6000);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("height")).toInt(),
                 2000);
        QCOMPARE(request.payloadInfo.value(QStringLiteral("stride")).toInt(),
                 6000);
        QCOMPARE(request.payload.size(), qsizetype(6000) * 2000);
        QCOMPARE(m_model->data(m_model->index(0, 0), TimelineModel::BodyRole)
                     .toString(),
                 originalBody);
    }

    void multiPageTiffChoosesTheRequestedPage()
    {
        const QByteArray tiff = makeTiff(40, 30, { 10, 20, 30 });
        TimelineEvent event = imageEvent(40, 30);
        event.mediaMimetype = QStringLiteral("image/tiff");
        event.mediaSize = tiff.size();
        setEvent(event);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        std::optional<JobRequest> prepared;
        ErrorCode error = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            prepared = std::move(request);
            error = result;
        }, { { QStringLiteral("page"), 2 } });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(tiff, QStringLiteral("image/tiff"));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);

        QCOMPARE(error, ErrorCode::None);
        QVERIFY(prepared.has_value());
        QCOMPARE(prepared->payloadInfo.value(QStringLiteral("pages")).toInt(),
                 3);
        QCOMPARE(prepared->payloadInfo.value(QStringLiteral("page")).toInt(), 2);
        QCOMPARE(prepared->payloadInfo.value(QStringLiteral("width")).toInt(),
                 40);
        QCOMPARE(prepared->payloadInfo.value(QStringLiteral("height")).toInt(),
                 30);
        QCOMPARE(prepared->payload.size(), qsizetype(40) * 30);
        QCOMPARE(static_cast<unsigned char>(prepared->payload.at(0)),
                 static_cast<unsigned char>(30));

        bool outOfRangeCalled = false;
        ErrorCode outOfRange = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            outOfRangeCalled = true;
            outOfRange = result;
        }, { { QStringLiteral("page"), 3 } });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(tiff, QStringLiteral("image/tiff"));
        QTRY_VERIFY_WITH_TIMEOUT(outOfRangeCalled, 20000);
        QCOMPARE(outOfRange, ErrorCode::UnsupportedFormat);

        bool negativeCalled = false;
        ErrorCode negative = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            negativeCalled = true;
            negative = result;
        }, { { QStringLiteral("page"), -1 } });
        QVERIFY(negativeCalled);
        QCOMPARE(negative, ErrorCode::UnsupportedFormat);
        QCOMPARE(m_client->fetches.size(), 0);
    }

    void equalLengthDifferentBytesChangeIdentity()
    {
        QImage first(64, 64, QImage::Format_Grayscale8);
        first.fill(10);
        QImage second(64, 64, QImage::Format_Grayscale8);
        second.fill(200);
        const QByteArray firstBytes = encodeImage(first, QByteArrayLiteral("bmp"));
        const QByteArray secondBytes =
            encodeImage(second, QByteArrayLiteral("bmp"));
        QVERIFY(!firstBytes.isEmpty());
        QCOMPARE(firstBytes.size(), secondBytes.size());

        TimelineEvent event = imageEvent(64, 64);
        event.mediaMimetype = QStringLiteral("image/bmp");
        event.mediaSize = firstBytes.size();
        setEvent(event);

        auto prepareHash = [this](const QByteArray &bytes) {
            auto preparer = makePreparer();
            bool called = false;
            QByteArray hash;
            prepare(preparer.get(),
                    [&](std::optional<JobRequest> request, ErrorCode) {
                called = true;
                if (request)
                    hash = request->source.contentHash;
            });
            m_client->succeed(bytes, QStringLiteral("image/bmp"));
            for (int i = 0; i < 2000 && !called; ++i)
                QTest::qWait(10);
            return hash;
        };

        const QByteArray firstHash = prepareHash(firstBytes);
        const QByteArray secondHash = prepareHash(secondBytes);
        QCOMPARE(firstHash.size(), 32);
        QCOMPARE(secondHash.size(), 32);
        QVERIFY(firstHash != secondHash);
    }

    void decoderFailureIsUnsupported()
    {
        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        ErrorCode error = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(QByteArrayLiteral("not an image"));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QCOMPARE(error, ErrorCode::UnsupportedFormat);
    }

    void oversizedMediaIsRejected()
    {
        TimelineEvent oversized = imageEvent();
        oversized.mediaSize = 50 * 1024 * 1024 + 1;
        setEvent(oversized);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        ErrorCode error = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::InputTooLarge);
        QCOMPARE(m_client->fetches.size(), 0);

        TimelineEvent unknownSize = imageEvent();
        unknownSize.mediaSize = 0;
        setEvent(unknownSize);

        bool fetchedCalled = false;
        ErrorCode fetchedError = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            fetchedCalled = true;
            fetchedError = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(QByteArray(50 * 1024 * 1024 + 1, '\0'));
        QTRY_VERIFY_WITH_TIMEOUT(fetchedCalled, 20000);
        QCOMPARE(fetchedError, ErrorCode::InputTooLarge);
    }

    void hugeDimensionsAreRejectedBeforeDecode()
    {
        const QByteArray bmp = bmpHeader(10000, 10000);
        TimelineEvent event = imageEvent(10000, 10000);
        event.mediaMimetype = QStringLiteral("image/bmp");
        event.mediaSize = bmp.size();
        setEvent(event);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        ErrorCode error = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode result) {
            called = true;
            error = result;
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(bmp, QStringLiteral("image/bmp"));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QCOMPARE(error, ErrorCode::InputTooLarge);
    }

    void concurrentClaimantsStillReceiveTheBytes()
    {
        bool claimantOk = false;
        QByteArray claimantBytes;
        connect(m_bridge.get(), &MediaBridge::mediaBytesForStar, this,
                [&](const QString &, bool ok, const QByteArray &bytes,
                    const QString &) {
            claimantOk = ok;
            claimantBytes = bytes;
        });

        const QByteArray png = makePng(32, 24, 0x20);
        auto preparer = makePreparer();
        QVERIFY(preparer);
        int completed = 0;
        auto done = [&](std::optional<JobRequest> request, ErrorCode) {
            if (request)
                ++completed;
        };
        prepare(preparer.get(), done);
        prepare(preparer.get(), done);
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(png);
        QTRY_COMPARE_WITH_TIMEOUT(completed, 2, 20000);
        QVERIFY(claimantOk);
        QCOMPARE(claimantBytes, png);
    }

    void replacementDuringDecodeCannotPublish()
    {
        const QByteArray png = makePng(9000, 3000, 0x10);
        TimelineEvent event = imageEvent(9000, 3000);
        event.mediaSize = png.size();
        setEvent(event);

        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        bool published = false;
        ErrorCode error = ErrorCode::None;
        prepare(preparer.get(),
                [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            error = result;
            published = request.has_value();
        });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(png);

        TimelineEvent replaced = event;
        replaced.edited = true;
        replaced.timestamp = event.timestamp.addSecs(1);
        setEvent(replaced);

        QTRY_VERIFY_WITH_TIMEOUT(called, 60000);
        QCOMPARE(error, ErrorCode::SourceChanged);
        QVERIFY(!published);
    }

    void cancellationDropsThePendingPreparation()
    {
        auto preparer = makePreparer();
        QVERIFY(preparer);
        bool called = false;
        prepare(preparer.get(),
                [&](std::optional<JobRequest>, ErrorCode) { called = true; });
        QCOMPARE(m_client->fetches.size(), 1);
        preparer.reset();
        m_client->succeed(makePng(16, 16));
        QTest::qWait(200);
        QVERIFY(!called);
    }

    void sourceScopedRequestUsesTheCapturedView()
    {
        TimelineEvent event = imageEvent();
        event.threadRootId = QStringLiteral("$thread");
        event.mediaSize = 1024;
        setEvent(event);

        SourceScope scope;
        scope.accountId = QStringLiteral("@me:example.org");
        scope.accountGeneration = 7;
        scope.paneId = QStringLiteral("pane-1");
        scope.roomId = m_room;
        scope.threadRootId = QStringLiteral("$thread");
        scope.composerGeneration = 9;

        auto preparer = makePreparer();
        QVERIFY(preparer);
        QVERIFY(preparer->acceptsSource(scope, m_event));

        bool called = false;
        std::optional<JobRequest> prepared;
        preparer->prepareForSource(
            scope, m_room, m_event, {},
            [&](std::optional<JobRequest> request, ErrorCode) {
                called = true;
                prepared = std::move(request);
            });
        QCOMPARE(m_client->fetches.size(), 1);
        m_client->succeed(makePng(16, 16));
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QVERIFY(prepared.has_value());
        QCOMPARE(prepared->source.accountId, QStringLiteral("@me:example.org"));
        QCOMPARE(prepared->source.threadRootId, QStringLiteral("$thread"));
    }

    void factoryRequiresAModelResolver()
    {
        QVERIFY(makePreparer());
        PreparerContext empty;
        QVERIFY(!lightning::ai::createOcrPreparer(empty));
    }
};

QTEST_MAIN(AiOcrTest)
#include "AiOcrTest.moc"
