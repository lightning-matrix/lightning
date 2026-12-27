
#include "app/ForwardController.h"
#include "matrix/MatrixClient.h"
#include "media/MediaBridge.h"

#include <QFile>
#include <QSignalSpy>
#include <QBuffer>
#include <QImage>
#include <QImageReader>
#include <QtTest/QtTest>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    struct Fetch { quint64 opId; QString mediaKey; };
    QList<Fetch> fetches;
    bool rejectFetches = false;

    bool supportsMediaBridge() const override { return true; }
    quint64 fetchMedia(const QString &mediaKey, int,
                       int) override
    {
        if (rejectFetches)
            return 0;
        const quint64 op = nextOp++;
        fetches.append({ op, mediaKey });
        return op;
    }
    quint64 fetchMxcThumbnail(const QString &, int, int) override { return 0; }
    void cancelMediaFetch(quint64) override {}

    void succeed(quint64 opId, const QByteArray &bytes,
                const QString &mime = QStringLiteral("image/png"))
    {
        Q_EMIT mediaReady(opId, QString(), 0, bytes, mime, QString());
    }
    void fail(quint64 opId, const QString &category)
    {
        Q_EMIT mediaFailed(opId, QString(), 0, category);
    }
    void emitLoggedOut() { Q_EMIT loggedOut(); }

    struct TextSend { QString roomId; QString body; QVariantMap bodySpec; };
    struct AttachmentSend {
        QString roomId; QByteArray bytes; QString filename; QString mime;
        int width; int height; QString caption;
        quint64 op = 0; QString rootId;
    };
    QList<TextSend> textSends;
    QList<AttachmentSend> attachmentSends;
    quint64 nextSendOp = 1;
    bool rejectNextAttachment = false;

    void sendTextMessage(const QString &roomId, const QString &body) override
    {
        textSends.append({ roomId, body, {} });
    }
    void sendTextMessage(const QString &roomId, const QString &body,
                         const QStringList &,
                         const QVariantMap &bodySpec) override
    {
        textSends.append({ roomId, body, bodySpec });
    }
    struct ThreadSend { QString roomId; QString rootId; QString body; QVariantMap bodySpec; };
    QList<ThreadSend> threadSends;
    void sendThreadReplyTo(const QString &roomId, const QString &rootId,
                           const QString &, const QString &body) override
    {
        threadSends.append({ roomId, rootId, body, {} });
    }
    void sendThreadReplyTo(const QString &roomId, const QString &rootId,
                           const QString &, const QString &body,
                           const QStringList &,
                           const QVariantMap &bodySpec) override
    {
        threadSends.append({ roomId, rootId, body, bodySpec });
    }
    struct RoomSend {
        quint64 op; QString roomId; QString body; QString rootId;
        bool threadPath = false;
        QVariantMap bodySpec;
    };
    QList<RoomSend> roomSends;
    bool refuseRoomSends = false;
    int queuedRoomSends = 0;
    bool roomMessageSupported = true;
    bool supportsAcknowledgedTextSend() const override { return roomMessageSupported; }
    quint64 sendThreadTextAcked(const QString &roomId, const QString &rootId,
                                const QString &body) override
    {
        return sendThreadTextAcked(roomId, rootId, body, {});
    }
    quint64 sendThreadTextAcked(const QString &roomId, const QString &rootId,
                                const QString &body,
                                const QVariantMap &bodySpec) override
    {
        if (refuseRoomSends)
            return 0;
        const quint64 op = nextSendOp++;
        roomSends.append({ op, roomId, body, rootId, true, bodySpec });
        threadSends.append({ roomId, rootId, body, bodySpec });
        return op;
    }
    quint64 sendRoomTextAcked(const QString &roomId, const QString &body) override
    {
        return sendRoomTextAcked(roomId, body, {});
    }
    quint64 sendRoomTextAcked(const QString &roomId, const QString &body,
                              const QVariantMap &bodySpec) override
    {
        if (refuseRoomSends)
            return 0;
        const quint64 op = nextSendOp++;
        ++queuedRoomSends;
        roomSends.append({ op, roomId, body, QString(), false, bodySpec });
        textSends.append({ roomId, body, bodySpec });
        return op;
    }
    void ack(const RoomSend &send, bool ok)
    {
        Q_EMIT roomSendFinished(send.op, send.roomId, ok,
                                ok ? QString() : QStringLiteral("forbidden"));
    }
    void ackPending(const RoomSend &send)
    {
        Q_EMIT roomSendFinished(send.op, send.roomId, false,
                                QStringLiteral("pending"));
    }
    void emitSendsAbandoned() { Q_EMIT sendsAbandoned(); }
    void ackAll(bool ok = true)
    {
        const QList<RoomSend> pending = roomSends;
        for (const RoomSend &send : pending)
            ack(send, ok);
    }
    QString openRoomId;
    bool roomScopedSupported = true;

    quint64 sendAttachmentBytes(const QString &roomId, const QByteArray &bytes,
                               const QString &filename, const QString &mime,
                               int width, int height,
                               const QString &) override
    {
        if (!openRoomId.isEmpty() && roomId != openRoomId)
            return 0;
        attachmentSends.append({ roomId, bytes, filename, mime, width, height });
        if (rejectNextAttachment) {
            rejectNextAttachment = false;
            return 0;
        }
        return nextSendOp++;
    }

    bool supportsRoomScopedAttachmentSend() const override
    { return roomScopedSupported; }
    bool spoilerSupported = true;
    QList<QString> spoilerSends;
    bool supportsSpoilerMedia() const override { return spoilerSupported; }
    quint64 sendSpoilerMedia(const QString &roomId, const QString &,
                             const QString &, const QByteArray &,
                             const QString &, const QString &, const QString &,
                             int, int, qint64, bool, const QByteArray &, int, int,
                             const QString &) override
    {
        spoilerSends.append(roomId);
        lastSpoilerOp = nextSendOp++;
        return lastSpoilerOp;
    }
    quint64 lastSpoilerOp = 0;
    bool captionedSupported = false;
    bool supportsCaptionedAttachmentBytes() const override
    { return captionedSupported; }
    quint64 sendCaptionedAttachmentBytes(const QString &roomId,
                                         const QString &rootId,
                                         const QByteArray &bytes,
                                         const QString &filename,
                                         const QString &mime,
                                         const QString &caption,
                                         int width, int height,
                                         const QString &) override
    {
        const quint64 op = nextSendOp++;
        attachmentSends.append({ roomId, bytes, filename, mime, width, height,
                                 caption, op, rootId });
        return op;
    }
    quint64 sendThreadAttachmentBytes(const QString &roomId,
                                      const QString &rootId,
                                      const QByteArray &bytes,
                                      const QString &filename,
                                      const QString &mime,
                                      int width, int height,
                                      const QString &) override
    {
        const quint64 op = nextSendOp++;
        attachmentSends.append({ roomId, bytes, filename, mime, width, height,
                                 QString(), op, rootId });
        return op;
    }
    void settle(AttachmentSend send, bool ok = true)
    {
        Q_EMIT attachmentQueueFinished(send.op, send.roomId, ok,
                                       ok ? QString() : QStringLiteral("rejected"), ok);
    }
    void settleSpoiler()
    {
        Q_EMIT attachmentQueueFinished(lastSpoilerOp, QString(), true, QString(), true);
    }
    quint64 sendAttachmentBytesToRoom(const QString &roomId,
                                      const QByteArray &bytes,
                                      const QString &filename,
                                      const QString &mime,
                                      const QString &caption,
                                      int width, int height) override
    {
        const quint64 op = rejectNextAttachment ? 0 : nextSendOp++;
        rejectNextAttachment = false;
        attachmentSends.append({ roomId, bytes, filename, mime, width, height,
                                 caption, op, QString() });
        return op;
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
    QList<RoomInfo> roomList;
    QList<RoomInfo> rooms() const override { return roomList; }
    void emitRoomsChanged() { Q_EMIT roomsChanged(); }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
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

const QString kRoomA = QStringLiteral("!a:example.org");
const QString kRoomB = QStringLiteral("!b:example.org");
const QString kEventA = QStringLiteral("$eventA");
const QString kEventB = QStringLiteral("$eventB");

static QByteArray realPngBytes()
{
    return QByteArray::fromHex(
        "89504e470d0a1a0a0000000d494844520000000100000001080200000"
        "0907753de0000000c49444154789c63f8cfc0000003010100c9fe92ef"
        "0000000049454e44ae426082");
}

static QByteArray realGifBytes()
{
    return QByteArray::fromHex(
        "47494638396101000100800000000000ffffff21f90401000000"
        "002c00000000010001000002024401003b");
}

// A 64x32 stored JPEG, red 16x16 top-left on blue, carrying EXIF `orientation`.
static QByteArray rotatedJpeg(int orientation)
{
    QImage image(64, 32, QImage::Format_RGB32);
    image.fill(Qt::blue);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            image.setPixel(x, y, qRgb(255, 0, 0));
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", 95);
    QByteArray tiff("MM\0*\0\0\0\x08\0\1\x01\x12\0\3\0\0\0\1", 18);
    tiff.append(char(0));
    tiff.append(char(orientation));
    tiff.append(QByteArray(6, '\0'));
    const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray segment("\xFF\xE1", 2);
    segment.append(char((payload.size() + 2) >> 8));
    segment.append(char((payload.size() + 2) & 0xFF));
    jpeg.insert(2, segment + payload);
    return jpeg;
}

static bool isRed(QRgb c) { return qRed(c) > 200 && qBlue(c) < 60; }

QVariantMap textSnapshot(const QString &body = QStringLiteral("hello there"))
{
    QVariantMap m;
    m.insert(QStringLiteral("body"), body);
    m.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Alice"));
    return m;
}

QVariantMap mediaSnapshot(const QString &mediaKey,
                         const QString &filename = QStringLiteral("cat.png"),
                         const QString &mime = QStringLiteral("image/png"))
{
    QVariantMap m;
    m.insert(QStringLiteral("isImage"), true);
    m.insert(QStringLiteral("mediaKey"), mediaKey);
    m.insert(QStringLiteral("mediaFilename"), filename);
    m.insert(QStringLiteral("mediaMimetype"), mime);
    m.insert(QStringLiteral("mediaWidth"), 100);
    m.insert(QStringLiteral("mediaHeight"), 80);
    return m;
}

QVariantMap selectedText(const QString &eventId, const QString &body)
{
    QVariantMap m = textSnapshot(body);
    m.insert(QStringLiteral("eventId"), eventId);
    return m;
}

QVariantMap selectedMedia(const QString &eventId)
{
    QVariantMap m = mediaSnapshot(QStringLiteral("key:") + eventId);
    m.insert(QStringLiteral("eventId"), eventId);
    return m;
}

}

class ForwardMessageTest : public QObject
{
    Q_OBJECT

    struct Rig {
        FakeClient client;
        MediaBridge bridge;
        ForwardController fwd;
        Rig()
        {
            bridge.setClient(&client);
            fwd.setClient(&client);
            fwd.setMediaBridge(&bridge);
        }
        void send(const QVariantList &snapshots, const QStringList &rooms)
        {
            fwd.beginSelection(kRoomA, snapshots);
            QVariantList targets;
            for (const QString &room : rooms)
                targets.append(QVariantMap{ { QStringLiteral("roomId"), room } });
            fwd.sendSelection(targets);
        }
    };

private Q_SLOTS:

    void aMixedSelectionGoesOutInOrderWithOneDownloadPerAttachment()
    {
        Rig rig;
        const QString x = QStringLiteral("!x:e.org");
        const QString y = QStringLiteral("!y:e.org");
        rig.send({ selectedText(QStringLiteral("$1"), QStringLiteral("before")),
                   selectedMedia(QStringLiteral("$2")),
                   selectedText(QStringLiteral("$3"), QStringLiteral("after")) },
                 { x, y });

        QCOMPARE(rig.fwd.progressTotal(), 6);
        QCOMPARE(rig.client.textSends.size(), 2);
        QCOMPARE(rig.client.fetches.size(), 1);
        QVERIFY(rig.client.attachmentSends.isEmpty());

        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QCOMPARE(rig.client.fetches.size(), 1);
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        QCOMPARE(rig.client.attachmentSends.at(0).roomId, x);
        QCOMPARE(rig.client.attachmentSends.at(1).roomId, y);
        QCOMPARE(rig.client.attachmentSends.at(0).filename, QStringLiteral("cat.png"));
        QVERIFY(rig.client.attachmentSends.at(0).caption.isEmpty());
        QCOMPARE(rig.client.textSends.size(), 4);
        // The shared op counter shows the later text was handed over last.
        QVERIFY(rig.client.roomSends.at(2).op > rig.client.attachmentSends.at(1).op);

        QVERIFY(rig.fwd.busy());
        rig.client.ackAll();
        for (const auto &send : rig.client.attachmentSends)
            rig.client.settle(send);
        QCOMPARE(rig.fwd.progressDone(), 6);
        QCOMPARE(rig.fwd.failureCount(), 0);
        QVERIFY(!rig.fwd.busy());
    }

    void nothingOvertakesASpoilerThatIsStillUploading()
    {
        Rig rig;
        QVariantMap spoiler = selectedMedia(QStringLiteral("$1"));
        spoiler.insert(QStringLiteral("mediaSpoiler"), true);
        rig.send({ spoiler, selectedText(QStringLiteral("$2"), QStringLiteral("after")) },
                 { kRoomB });
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QCOMPARE(rig.client.spoilerSends.size(), 1);
        QVERIFY(rig.client.attachmentSends.isEmpty());
        QVERIFY(rig.client.textSends.isEmpty());
        rig.client.settleSpoiler();
        QCOMPARE(rig.client.textSends.size(), 1);
    }

    void aFailedDownloadStopsOnlyThatMessageAndRetryFetchesItAgain()
    {
        Rig rig;
        rig.send({ selectedMedia(QStringLiteral("$1")),
                   selectedMedia(QStringLiteral("$2")),
                   selectedText(QStringLiteral("$3"), QStringLiteral("after")) },
                 { kRoomB });
        rig.client.fail(rig.client.fetches.at(0).opId, QStringLiteral("network"));
        QCOMPARE(rig.client.fetches.size(), 2);
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 1);
        rig.client.settle(rig.client.attachmentSends.at(0));
        rig.client.ackAll();
        QVERIFY(!rig.fwd.busy());
        QCOMPARE(rig.fwd.failureCount(), 1);
        QCOMPARE(rig.fwd.retryableCount(), 1);

        rig.fwd.retryFailures();
        QCOMPARE(rig.fwd.progressTotal(), 1);
        QCOMPARE(rig.client.fetches.size(), 3);
        QCOMPARE(rig.client.fetches.at(2).mediaKey, QStringLiteral("key:$1"));
        rig.client.succeed(rig.client.fetches.at(2).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        QCOMPARE(rig.client.textSends.size(), 1);
        rig.client.settle(rig.client.attachmentSends.at(1));
        QCOMPARE(rig.fwd.failureCount(), 0);
        QVERIFY(!rig.fwd.busy());
    }

    void anAttachmentOneRoomRefusesIsRetriedOnlyThere()
    {
        Rig rig;
        const QString y = QStringLiteral("!y:e.org");
        rig.send({ selectedMedia(QStringLiteral("$1")) }, { kRoomB, y });
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        rig.client.settle(rig.client.attachmentSends.at(0));
        rig.client.settle(rig.client.attachmentSends.at(1), false);
        QCOMPARE(rig.fwd.failureCount(), 1);
        rig.fwd.retryFailures();
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 3);
        QCOMPARE(rig.client.attachmentSends.at(2).roomId, y);
    }

    void stoppingKeepsWhatWasSentAndOffersTheRest()
    {
        Rig rig;
        rig.send({ selectedText(QStringLiteral("$1"), QStringLiteral("before")),
                   selectedMedia(QStringLiteral("$2")),
                   selectedText(QStringLiteral("$3"), QStringLiteral("after")) },
                 { kRoomB });
        rig.fwd.cancelSending();
        QVERIFY2(rig.fwd.busy(), "a copy already handed over is still settling");
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QVERIFY(rig.client.attachmentSends.isEmpty());
        rig.client.ackAll();
        QVERIFY(!rig.fwd.busy());
        QCOMPARE(rig.fwd.progressDone(), 3);
        QCOMPARE(rig.fwd.failureCount(), 2);
        QCOMPARE(rig.fwd.retryableCount(), 2);
        QCOMPARE(rig.client.textSends.size(), 1);
    }

    void losingTheSessionDuringADownloadSendsNothingMore()
    {
        for (const bool signOut : { true, false }) {
            Rig rig;
            rig.send({ selectedMedia(QStringLiteral("$1")),
                       selectedText(QStringLiteral("$2"), QStringLiteral("after")) },
                     { kRoomB });
            if (signOut)
                rig.client.emitLoggedOut();
            else
                rig.client.emitSendsAbandoned();
            QVERIFY(!rig.fwd.busy());
            QCOMPARE(rig.fwd.progressDone(), 2);
            QCOMPARE(rig.fwd.failureCount(), 2);
            QCOMPARE(rig.fwd.retryableCount(), 0);
            rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
            rig.fwd.retryFailures();
            QVERIFY(rig.client.attachmentSends.isEmpty());
            QVERIFY(rig.client.textSends.isEmpty());
        }
    }

    void theOriginalSenderGoesIntoTheAttachmentsCaption()
    {
        Rig rig;
        QVariantMap bare = selectedMedia(QStringLiteral("$1"));
        bare.insert(QStringLiteral("body"), QStringLiteral("cat.png"));
        bare.insert(QStringLiteral("senderName"), QStringLiteral("Ann @room"));
        QVariantMap captioned = selectedMedia(QStringLiteral("$2"));
        captioned.insert(QStringLiteral("body"), QStringLiteral("look"));
        captioned.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));

        rig.fwd.setForwardMode(QStringLiteral("context"));
        rig.send({ bare, captioned }, { kRoomB });
        rig.fwd.setForwardMode(QStringLiteral("content"));
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());

        QCOMPARE(rig.client.attachmentSends.size(), 2);
        QCOMPARE(rig.client.attachmentSends.at(0).filename, QStringLiteral("cat.png"));
        const QString first = rig.client.attachmentSends.at(0).caption;
        QVERIFY2(first.contains(QStringLiteral("Ann")), qPrintable(first));
        QVERIFY2(!first.contains(QStringLiteral("cat.png")), qPrintable(first));
        QVERIFY2(!first.contains(QStringLiteral("@room")),
                 "a sender's name would notify the target room");
        const QString second = rig.client.attachmentSends.at(1).caption;
        QVERIFY2(second.contains(QStringLiteral("Ann")), qPrintable(second));
        QVERIFY2(second.endsWith(QStringLiteral("\nlook")), qPrintable(second));
        QVERIFY(rig.client.textSends.isEmpty());
    }

    void unforwardableMessagesSayWhyAndTheRestStillGoes()
    {
        Rig rig;
        const auto flagged = [](const QString &id, const QString &flag) {
            QVariantMap m = selectedText(id, QStringLiteral("placeholder"));
            m.insert(flag, true);
            return m;
        };
        rig.fwd.beginSelection(kRoomA, {
            flagged(QStringLiteral("$1"), QStringLiteral("undecryptable")),
            flagged(QStringLiteral("$2"), QStringLiteral("isPoll")),
            flagged(QStringLiteral("$3"), QStringLiteral("redacted")),
            selectedText(QStringLiteral("$4"), QStringLiteral("fine")),
        });
        QCOMPARE(rig.fwd.blockedMessages().size(), 3);
        rig.fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });
        QCOMPARE(rig.client.textSends.size(), 1);
        QCOMPARE(rig.client.textSends.at(0).body, QStringLiteral("fine"));
        rig.client.ackAll();
        QVERIFY(!rig.fwd.busy());
        QCOMPARE(rig.fwd.failureCount(), 3);
        QCOMPARE(rig.fwd.retryableCount(), 0);
        QSet<QString> reasons;
        const QVariantList failures = rig.fwd.failures();
        for (const QVariant &failure : failures)
            reasons.insert(failure.toMap().value(QStringLiteral("message")).toString());
        QCOMPARE(reasons.size(), 3);
    }

    void anAttachmentForAThreadStaysInThatThread()
    {
        Rig rig;
        QVariantMap captioned = selectedMedia(QStringLiteral("$2"));
        captioned.insert(QStringLiteral("body"), QStringLiteral("look"));
        const QVariantList target{ QVariantMap{
            { QStringLiteral("roomId"), kRoomB },
            { QStringLiteral("threadRootId"), QStringLiteral("$root") } } };

        rig.fwd.beginSelection(kRoomA, { selectedMedia(QStringLiteral("$1")), captioned });
        rig.fwd.sendSelection(target);
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 1);
        QCOMPARE(rig.client.attachmentSends.at(0).rootId, QStringLiteral("$root"));
        QCOMPARE(rig.fwd.failureCount(), 1);
        QCOMPARE(rig.client.fetches.size(), 1);

        rig.client.captionedSupported = true;
        rig.fwd.beginSelection(kRoomA, { captioned });
        rig.fwd.sendSelection(target);
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        QCOMPARE(rig.client.attachmentSends.at(1).rootId, QStringLiteral("$root"));
        QCOMPARE(rig.client.attachmentSends.at(1).caption, QStringLiteral("look"));
    }

    void largeFilesAreHandedOverOneAtATime()
    {
        Rig rig;
        QVariantMap file = selectedMedia(QStringLiteral("$1"));
        file.remove(QStringLiteral("isImage"));
        file.insert(QStringLiteral("isFile"), true);
        file.insert(QStringLiteral("mediaMimetype"), QStringLiteral("application/zip"));
        rig.send({ file, selectedMedia(QStringLiteral("$2")) },
                 { kRoomB, QStringLiteral("!y:e.org") });
        rig.client.succeed(rig.client.fetches.at(0).opId,
                           QByteArray(65 * 1024 * 1024, 'z'));
        QCOMPARE(rig.client.attachmentSends.size(), 1);
        rig.client.settle(rig.client.attachmentSends.at(0));
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        QCOMPARE(rig.client.fetches.size(), 1);
        rig.client.settle(rig.client.attachmentSends.at(1));
        QCOMPARE(rig.client.fetches.size(), 2);
    }

    void aCoveredSpoilerInACaptionIsRefusedOnBothPaths_data()
    {
        QTest::addColumn<QString>("html");
        QTest::newRow("raw") << QStringLiteral("<span data-mx-spoiler>the butler</span>");
        QTest::newRow("sanitized")
            << QStringLiteral("<a href=\"spoiler:toggle\"><span>the butler</span></a>");
    }

    void aCoveredSpoilerInACaptionIsRefusedOnBothPaths()
    {
        QFETCH(QString, html);
        QVariantMap picture = selectedMedia(QStringLiteral("$1"));
        picture.insert(QStringLiteral("body"), QStringLiteral("the butler"));
        picture.insert(QStringLiteral("formattedBody"), html);

        Rig rig;
        rig.fwd.beginSelection(kRoomA, { picture });
        QCOMPARE(rig.fwd.blockedMessages().size(), 1);
        rig.fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });
        QCOMPARE(rig.fwd.failureCount(), 1);
        QCOMPARE(rig.fwd.retryableCount(), 0);

        rig.fwd.begin(kRoomA, kEventA, picture);
        QVERIFY(rig.fwd.active());
        rig.fwd.forwardTo(kRoomB);
        QVERIFY(!rig.fwd.busy());
        QVERIFY2(rig.fwd.error().contains(QStringLiteral("Spoiler")),
                 qPrintable(rig.fwd.error()));
        QVERIFY(rig.client.fetches.isEmpty());
        QVERIFY(rig.client.attachmentSends.isEmpty());
    }

    void aCaptionNeverNotifiesTheTargetRoom()
    {
        Rig rig;
        QVariantMap picture = selectedMedia(QStringLiteral("$1"));
        picture.insert(QStringLiteral("body"), QStringLiteral("@room look"));
        rig.send({ picture }, { kRoomB });
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        rig.client.settle(rig.client.attachmentSends.at(0));
        rig.fwd.begin(kRoomA, kEventA, picture);
        rig.fwd.forwardTo(kRoomB);
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        for (const auto &send : std::as_const(rig.client.attachmentSends)) {
            QVERIFY(send.caption.endsWith(QStringLiteral("look")));
            QVERIFY(!send.caption.contains(QStringLiteral("@room")));
        }
    }

    void aStoppedForwardSettlesBehindANewOne()
    {
        Rig rig;
        QSignalSpy notices(&rig.fwd, &ForwardController::notice);
        rig.send({ selectedText(QStringLiteral("$1"), QStringLiteral("one")),
                   selectedText(QStringLiteral("$2"), QStringLiteral("two")),
                   selectedMedia(QStringLiteral("$3")) }, { kRoomB });
        rig.fwd.cancelSending();
        QVERIFY(rig.fwd.busy());
        rig.fwd.settleInBackground();
        QVERIFY(!rig.fwd.busy());

        rig.send({ selectedText(QStringLiteral("$4"), QStringLiteral("new")) }, { kRoomB });
        QCOMPARE(rig.fwd.progressTotal(), 1);
        rig.client.ack(rig.client.roomSends.at(0), false);
        QCOMPARE(rig.fwd.progressDone(), 0);
        QCOMPARE(rig.fwd.failureCount(), 0);
        QCOMPARE(notices.count(), 0);
        rig.client.ack(rig.client.roomSends.at(1), true);
        QCOMPARE(notices.count(), 1);
        rig.client.ack(rig.client.roomSends.at(2), true);
        QCOMPARE(rig.fwd.progressDone(), 1);
        QVERIFY(!rig.fwd.busy());
        QCOMPARE(notices.count(), 1);
    }

    void anUnreadResultIsReportedWhenItsDialogIsTakenAway()
    {
        Rig rig;
        QSignalSpy notices(&rig.fwd, &ForwardController::notice);
        rig.send({ selectedText(QStringLiteral("$1"), QStringLiteral("a")),
                   selectedText(QStringLiteral("$2"), QStringLiteral("b")) },
                 { kRoomB });
        rig.client.ack(rig.client.roomSends.at(0), false);
        rig.client.ack(rig.client.roomSends.at(1), true);
        QVERIFY(!rig.fwd.busy());
        QCOMPARE(rig.fwd.failureCount(), 1);
        QCOMPARE(notices.count(), 0);

        rig.fwd.settleInBackground();
        QCOMPARE(notices.count(), 1);
        rig.fwd.settleInBackground();
        QCOMPARE(notices.count(), 1);
    }

    void aDialogClosedMidRunLosesNothingAndNothingReplacesTheRun()
    {
        Rig rig;
        QSignalSpy notices(&rig.fwd, &ForwardController::notice);
        rig.send({ selectedMedia(QStringLiteral("$1")),
                   selectedMedia(QStringLiteral("$2")),
                   selectedText(QStringLiteral("$3"), QStringLiteral("after")) },
                 { kRoomB });
        rig.fwd.settleInBackground();
        rig.fwd.cancelSelecting();
        QVERIFY(rig.fwd.busy());

        rig.fwd.beginSelecting(kRoomA);
        QVERIFY(!rig.fwd.selecting());
        rig.fwd.beginSelection(kRoomA, { selectedText(QStringLiteral("$4"),
                                                      QStringLiteral("new")) });
        QVERIFY(!rig.fwd.selectionActive());
        rig.fwd.begin(kRoomA, kEventA, textSnapshot());
        QVERIFY(!rig.fwd.active());
        QCOMPARE(notices.count(), 3);

        rig.client.fail(rig.client.fetches.at(0).opId, QStringLiteral("network"));
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.client.textSends.size(), 1);
        QVERIFY(!rig.fwd.busy());
        rig.client.settle(rig.client.attachmentSends.at(0));
        QCOMPARE(notices.count(), 3);
        rig.client.ackAll();
        QCOMPARE(notices.count(), 4);
    }

    void losingTheSessionReportsAForwardLeftInTheBackground()
    {
        Rig rig;
        QSignalSpy notices(&rig.fwd, &ForwardController::notice);
        rig.send({ selectedMedia(QStringLiteral("$1")) }, { kRoomB });
        rig.fwd.settleInBackground();
        rig.client.emitSendsAbandoned();
        QCOMPARE(notices.count(), 1);
        QVERIFY(!rig.fwd.busy());
        QVERIFY(rig.fwd.unstoredSends().isEmpty());
    }

    void aFileThatIsNoPictureIsNotOfferedForRetry()
    {
        Rig rig;
        rig.send({ selectedMedia(QStringLiteral("$1")) }, { kRoomB });
        rig.client.succeed(rig.client.fetches.at(0).opId,
                           QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"));
        QCOMPARE(rig.fwd.failureCount(), 1);
        QCOMPARE(rig.fwd.retryableCount(), 0);
        QVERIFY(rig.client.attachmentSends.isEmpty());
    }

    void stoppingAnnouncesTheUnsentCopiesOnce()
    {
        Rig rig;
        rig.send({ selectedMedia(QStringLiteral("$1")),
                   selectedMedia(QStringLiteral("$2")),
                   selectedMedia(QStringLiteral("$3")) },
                 { kRoomB, QStringLiteral("!y:e.org") });
        QSignalSpy changed(&rig.fwd, &ForwardController::changed);
        rig.fwd.cancelSending();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(rig.fwd.failureCount(), 6);
        QVERIFY(!rig.fwd.busy());
    }

    void aForwardIsUnstoredUntilTheBackendTakesIt()
    {
        Rig rig;
        QVERIFY(rig.fwd.unstoredSends().isEmpty());
        rig.send({ selectedMedia(QStringLiteral("$1")),
                   selectedText(QStringLiteral("$2"), QStringLiteral("after")) },
                 { kRoomB });
        const QSet<quint64> batch = rig.fwd.unstoredSends();
        QCOMPARE(batch.size(), 1);
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QCOMPARE(rig.fwd.unstoredSends(), batch);
        rig.fwd.settleInBackground();
        QCOMPARE(rig.fwd.unstoredSends(), batch);
        rig.client.settle(rig.client.attachmentSends.at(0));
        QVERIFY2(rig.fwd.unstoredSends().isEmpty(),
                 "a text already handed over keeps the session waiting");

        rig.fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$x")));
        QVERIFY(rig.fwd.unstoredSends().isEmpty());
        rig.fwd.forwardTo(kRoomB);
        const QSet<quint64> single = rig.fwd.unstoredSends();
        QCOMPARE(single.size(), 1);
        QVERIFY(single != batch);
        rig.client.succeed(rig.client.fetches.at(1).opId, realGifBytes());
        QCOMPARE(rig.fwd.unstoredSends(), single);
        rig.client.settle(rig.client.attachmentSends.at(1));
        QVERIFY(rig.fwd.unstoredSends().isEmpty());
    }

    void aStickersDescriptionIsNotACaption()
    {
        Rig rig;
        QVariantMap sticker = selectedMedia(QStringLiteral("$1"));
        sticker.remove(QStringLiteral("isImage"));
        sticker.insert(QStringLiteral("isSticker"), true);
        sticker.insert(QStringLiteral("mediaFilename"), QString());
        sticker.insert(QStringLiteral("body"), QStringLiteral("cat waving"));
        rig.send({ sticker }, { kRoomB });
        rig.client.succeed(rig.client.fetches.at(0).opId, realGifBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 1);
        QVERIFY(rig.client.attachmentSends.at(0).caption.isEmpty());
    }

    void theSelectionSnapshotDescribesAttachments()
    {
        QFile file(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString qml = QString::fromUtf8(file.readAll());
        const int at = qml.indexOf(QStringLiteral("app.forward.toggleSelected("));
        QVERIFY(at > 0);
        const QString block =
            qml.mid(at, qml.indexOf(QStringLiteral("})"), at) - at);
        for (const char *field : { "isPoll:", "mediaMimetype:", "mediaWidth:",
                                   "mediaHeight:", "mediaSpoiler:", "previewBody:" })
            QVERIFY2(block.contains(QLatin1String(field)), field);
    }

    void oneSelectedPictureUsesTheForwardThatCanCarryIt()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        const QString room = QStringLiteral("!source:example.org");
        const QVariantMap picture{
            { QStringLiteral("isImage"), true },
            { QStringLiteral("body"), QStringLiteral("shot.png") },
            { QStringLiteral("mediaKey"), QStringLiteral("$pic") },
        };
        fwd.beginSelecting(room);
        fwd.toggleSelected(QStringLiteral("$pic"), picture);
        QVERIFY(fwd.forwardSelectedAttachment());
        QVERIFY(fwd.active());
        QCOMPARE(fwd.sourceRoomId(), room);
        QCOMPARE(fwd.sourceEventId(), QStringLiteral("$pic"));
        QVERIFY(!fwd.selecting());
        QCOMPARE(fwd.selectedCount(), 0);
        fwd.cancel();

        fwd.beginSelecting(room);
        fwd.toggleSelected(QStringLiteral("$pic"), picture);
        fwd.toggleSelected(QStringLiteral("$text"),
                           { { QStringLiteral("body"), QStringLiteral("hi") } });
        QVERIFY(!fwd.forwardSelectedAttachment());
        QCOMPARE(fwd.selectedCount(), 2);
    }

    void aBridgedMessageKeepsItsLinksWhenForwarded()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QVariantMap bridged = selectedText(
            QStringLiteral("$a"), QStringLiteral("Check this repo and https://example.org/docs"));
        bridged.insert(QStringLiteral("formattedBody"), QStringLiteral(
            "Check <a href=\"https://github.com/x/y?a=1&amp;b=2\" style=\"color:#123456\">this repo</a>"
            " and <a href=\"https://example.org/docs\">https://example.org/docs</a>"
            " <a href=\"mention:@bob:example.org\">@bob</a>"));
        fwd.beginSelection(QStringLiteral("!src:example.org"), { bridged });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).body, QStringLiteral(
            "Check [this repo](https://github.com/x/y?a=1&b=2) and https://example.org/docs"));
    }

    void aSingleBridgedForwardKeepsItsLinks()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QVariantMap bridged = textSnapshot(QStringLiteral("see the repo"));
        bridged.insert(QStringLiteral("formattedBody"), QStringLiteral(
            "see the <a href=\"https://github.com/x/y\">repo</a>"));
        fwd.begin(QStringLiteral("!a:e.org"), QStringLiteral("$e"), bridged);
        fwd.forwardTo(QStringLiteral("!b:e.org"));
        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).body,
                 QStringLiteral("see the [repo](https://github.com/x/y)"));
    }

    void everyMessageReachesEveryDestination()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("first")),
            selectedText(QStringLiteral("$b"), QStringLiteral("second")),
        });
        QVERIFY(fwd.selectionActive());
        fwd.sendSelection({
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } },
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!y:e.org") } },
        });

        QCOMPARE(client.textSends.size(), 4);
        client.ackAll();
        QCOMPARE(fwd.progressTotal(), 4);
        QCOMPARE(fwd.progressDone(), 4);
        QCOMPARE(fwd.failureCount(), 0);
    }

    void aSelectionIsForwardedInTimelineOrderNotClickOrder()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelecting(QStringLiteral("!src:example.org"));
        QVariantMap two = textSnapshot(QStringLiteral("two"));
        two.insert(QStringLiteral("timestampMs"), qint64(2000));
        QVariantMap one = textSnapshot(QStringLiteral("one"));
        one.insert(QStringLiteral("timestampMs"), qint64(1000));
        fwd.toggleSelected(QStringLiteral("$two"), two);
        fwd.toggleSelected(QStringLiteral("$one"), one);
        fwd.sendSelection({
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } },
            QVariantMap{ { QStringLiteral("roomId"), QStringLiteral("!y:e.org") } },
        });
        QStringList toX, toY;
        for (const auto &send : client.roomSends)
            (send.roomId == QLatin1String("!x:e.org") ? toX : toY) << send.body;
        const QStringList expected{ QStringLiteral("one"), QStringLiteral("two") };
        QCOMPARE(toX, expected);
        QCOMPARE(toY, expected);
    }

    void anOrderedRangeKeepsModelOrderEvenWhenTimestampsDisagree()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        auto first = selectedText(QStringLiteral("$a"), QStringLiteral("first"));
        auto second = selectedText(QStringLiteral("$b"), QStringLiteral("second"));
        first.insert(QStringLiteral("timestampMs"), qint64(2000));
        second.insert(QStringLiteral("timestampMs"), qint64(1000));
        fwd.beginSelection(QStringLiteral("!src:example.org"), {first, second});
        fwd.sendSelection({QVariantMap{
            {QStringLiteral("roomId"), QStringLiteral("!x:e.org")},
        }});
        QCOMPARE(client.roomSends.size(), 2);
        QCOMPARE(client.roomSends.at(0).body, QStringLiteral("first"));
        QCOMPARE(client.roomSends.at(1).body, QStringLiteral("second"));
    }

    void aBatchCannotBeDispatchedTwice()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(kRoomA, {selectedText(kEventA, QStringLiteral("one"))});
        const QVariantList target{QVariantMap{{QStringLiteral("roomId"), kRoomB}}};
        fwd.sendSelection(target);
        fwd.sendSelection(target);
        QCOMPARE(client.roomSends.size(), 1);
        client.ackAll();
        fwd.sendSelection(target);
        QCOMPARE(client.roomSends.size(), 1);
    }

    void aThreadDestinationSendsIntoThatThread()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") },
            { QStringLiteral("threadRootId"), QStringLiteral("$root") },
        } });
        QCOMPARE(client.threadSends.size(), 1);
        QCOMPARE(client.threadSends.at(0).rootId, QStringLiteral("$root"));
        QVERIFY(client.textSends.isEmpty());
    }

    void oneFailureAmongManyIsReportedAsThatPair()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("fine")),
            selectedMedia(QStringLiteral("$m")),
        });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        client.ackAll();

        QCOMPARE(fwd.progressTotal(), 2);
        QCOMPARE(fwd.progressDone(), 2);
        QCOMPARE(fwd.failureCount(), 1);
        const QVariantMap failure = fwd.failures().at(0).toMap();
        QCOMPARE(failure.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$m"));
        QCOMPARE(failure.value(QStringLiteral("roomId")).toString(),
                 QStringLiteral("!x:e.org"));
        QVERIFY(!failure.value(QStringLiteral("message")).toString().isEmpty());
        QCOMPARE(client.textSends.size(), 1);
    }

    void retryResendsOnlyTheFailures()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("fine")),
            selectedMedia(QStringLiteral("$m")),
        });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QCOMPARE(client.textSends.size(), 1);
        client.ackAll();
        QCOMPARE(fwd.failureCount(), 1);

        fwd.retryFailures();
        QCOMPARE(fwd.progressTotal(), 1);
        QVERIFY2(client.textSends.size() == 1,
                 "retry resent a message that had already succeeded");
    }

    void aTextCopyIsNotSentUntilTheServerAcceptsIt()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });

        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(fwd.progressDone(), 0);
        QVERIFY(fwd.busy());

        client.ack(client.roomSends.at(0), true);
        QCOMPARE(fwd.progressDone(), 1);
        QCOMPARE(fwd.failureCount(), 0);
        QVERIFY(!fwd.busy());
    }

    void anImmediateRefusalIsAFailureNotASentCopy()
    {
        FakeClient client;
        client.refuseRoomSends = true;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });

        QCOMPARE(fwd.progressDone(), 1);
        QCOMPARE(fwd.failureCount(), 1);
        QVERIFY(!fwd.busy());
        QVERIFY(client.textSends.isEmpty());
    }

    void twoByTwoWithOneRejectedPairIsThreeSentAndOneRetriable()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("first")),
            selectedText(QStringLiteral("$b"), QStringLiteral("second")),
        });
        const QString x = QStringLiteral("!x:e.org");
        const QString y = QStringLiteral("!y:e.org");
        fwd.sendSelection({
            QVariantMap{ { QStringLiteral("roomId"), x } },
            QVariantMap{ { QStringLiteral("roomId"), y } },
        });
        QCOMPARE(client.roomSends.size(), 4);
        QCOMPARE(fwd.progressDone(), 0);

        // Out of order, and the rejected pair is $a -> y.
        client.ack(client.roomSends.at(3), true);
        client.ack(client.roomSends.at(1), false);
        QVERIFY(fwd.busy());
        client.ack(client.roomSends.at(2), true);
        client.ack(client.roomSends.at(0), true);

        QVERIFY(!fwd.busy());
        QCOMPARE(fwd.progressTotal(), 4);
        QCOMPARE(fwd.progressDone(), 4);
        QCOMPARE(fwd.failureCount(), 1);
        const QVariantMap failure = fwd.failures().at(0).toMap();
        QCOMPARE(failure.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$a"));
        QCOMPARE(failure.value(QStringLiteral("roomId")).toString(), y);
        QVERIFY(!failure.value(QStringLiteral("message")).toString().isEmpty());

        // A late duplicate answer for a settled pair changes nothing.
        client.ack(client.roomSends.at(0), false);
        QCOMPARE(fwd.failureCount(), 1);
        QCOMPARE(fwd.progressDone(), 4);

        fwd.retryFailures();
        QCOMPARE(client.roomSends.size(), 5);
        QCOMPARE(client.roomSends.at(4).roomId, y);
        QCOMPARE(client.roomSends.at(4).body, QStringLiteral("first"));
        QCOMPARE(fwd.progressTotal(), 1);
        QCOMPARE(fwd.progressDone(), 0);
        client.ack(client.roomSends.at(4), true);
        QCOMPARE(fwd.progressDone(), 1);
        QCOMPARE(fwd.failureCount(), 0);
        QVERIFY(!fwd.busy());
    }

    void aThreadDestinationIsAcknowledgedLikeARoom()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") },
            { QStringLiteral("threadRootId"), QStringLiteral("$root") },
        } });
        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).rootId, QStringLiteral("$root"));
        QVERIFY(client.roomSends.at(0).threadPath);
        QCOMPARE(fwd.progressDone(), 0);

        client.ack(client.roomSends.at(0), false);
        QCOMPARE(fwd.failureCount(), 1);
        fwd.retryFailures();
        QCOMPARE(client.roomSends.size(), 2);
        QCOMPARE(client.roomSends.at(1).rootId, QStringLiteral("$root"));
    }

    void aSignOutSettlesInFlightCopiesAsUnconfirmed()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QVERIFY(fwd.busy());

        client.emitLoggedOut();
        QVERIFY2(!fwd.busy(), "the dialog keeps saying Sending after sign-out");
        QCOMPARE(fwd.progressDone(), 1);
        QCOMPARE(fwd.unconfirmedCount(), 1);
        QCOMPARE(fwd.failureCount(), 0);

        client.ack(client.roomSends.at(0), false);
        QCOMPARE(fwd.failureCount(), 0);
        QCOMPARE(fwd.progressDone(), 1);
    }

    void aDroppedBackendHandleSettlesInFlightCopiesAsUnconfirmed()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("one")),
            selectedText(QStringLiteral("$b"), QStringLiteral("two")),
        });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        client.ack(client.roomSends.at(0), true);

        client.emitSendsAbandoned();
        QVERIFY(!fwd.busy());
        QCOMPARE(fwd.progressDone(), 2);
        QCOMPARE(fwd.unconfirmedCount(), 1);
        QCOMPARE(fwd.failureCount(), 0);
    }

    void anAccountSwitchIgnoresTheOldClientsAnswers()
    {
        FakeClient first;
        ForwardController fwd;
        fwd.setClient(&first);
        const QVariantList target{ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } };
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection(target);

        // The next account's op ids start where the first one's did.
        FakeClient second;
        fwd.setClient(&second);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$b"),
                                         QStringLiteral("again")) });
        fwd.sendSelection(target);
        QCOMPARE(second.roomSends.at(0).op, first.roomSends.at(0).op);

        first.ack(first.roomSends.at(0), false);
        QCOMPARE(fwd.progressDone(), 0);
        second.ack(second.roomSends.at(0), true);
        QCOMPARE(fwd.progressDone(), 1);
        QCOMPARE(fwd.failureCount(), 0);
    }

    void aRangeCannotBeRetriedAfterChangingAccounts()
    {
        FakeClient first;
        FakeClient second;
        ForwardController fwd;
        fwd.setClient(&first);
        fwd.beginSelection(kRoomA, {selectedText(kEventA, QStringLiteral("hello"))});
        const QVariantList target{QVariantMap{{QStringLiteral("roomId"), kRoomB}}};
        fwd.sendSelection(target);
        QCOMPARE(first.roomSends.size(), 1);
        first.ack(first.roomSends.first(), false);
        QCOMPARE(fwd.failureCount(), 1);

        fwd.setClient(&second);
        QVERIFY(!fwd.selectionActive());
        fwd.sendSelection(target);
        fwd.retryFailures();
        QVERIFY(second.roomSends.isEmpty());
    }

    void anUnconfirmedCopyIsNeitherSentNorOfferedForRetry()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"), {
            selectedText(QStringLiteral("$a"), QStringLiteral("one")),
            selectedText(QStringLiteral("$b"), QStringLiteral("two")),
        });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        client.ack(client.roomSends.at(0), true);
        client.ackPending(client.roomSends.at(1));

        QVERIFY(!fwd.busy());
        QCOMPARE(fwd.progressDone(), 2);
        QCOMPARE(fwd.failureCount(), 0);
        QCOMPARE(fwd.unconfirmedCount(), 1);
        fwd.retryFailures();
        QCOMPARE(client.roomSends.size(), 2);
    }

    void aNewSelectionIgnoresThePreviousBatchsAnswers()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });

        fwd.beginSelecting(QStringLiteral("!src:example.org"));
        QVERIFY(!fwd.busy());
        client.ack(client.roomSends.at(0), false);
        QCOMPARE(fwd.progressDone(), 0);
        QCOMPARE(fwd.failureCount(), 0);
    }

    void aSingleForwardDoesNotEndARunningBatch()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("single")));
        QVERIFY2(fwd.busy(), "a single forward ended the running batch's progress");
        client.ack(client.roomSends.at(0), true);
        QCOMPARE(fwd.progressDone(), 1);
        QVERIFY(!fwd.busy());
    }

    void aRoomTargetUsesTheQueuedAcknowledgedSend()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QCOMPARE(client.queuedRoomSends, 1);

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("single")));
        client.ackAll();
        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("single")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.queuedRoomSends, 2);
    }

    void anUnconfirmedSingleForwardIsNotReportedAsFailed()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy failed(&fwd, &ForwardController::forwardFailed);
        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("hi")));
        fwd.forwardTo(kRoomB);
        client.ackPending(client.roomSends.at(0));
        QCOMPARE(failed.count(), 0);
    }

    void aSingleTextForwardTheServerRefusesIsReported()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy failed(&fwd, &ForwardController::forwardFailed);

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("hi")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).rootId, QString());

        client.ack(client.roomSends.at(0), false);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(0).toString(), kRoomB);
    }

    void aSingleTextForwardRefusedAtDispatchKeepsTheDialogOpen()
    {
        FakeClient client;
        client.refuseRoomSends = true;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("hi")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(forwarded.count(), 0);
        QVERIFY(fwd.active());
        QVERIFY(!fwd.busy());
        QVERIFY(!fwd.error().isEmpty());
        QVERIFY(client.textSends.isEmpty());
    }

    void aBackendWithoutASendResultStillForwardsTheSelection()
    {
        FakeClient client;
        client.roomMessageSupported = false;
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.beginSelection(QStringLiteral("!src:example.org"),
                           { selectedText(QStringLiteral("$a"),
                                         QStringLiteral("hello")) });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QVERIFY(client.roomSends.isEmpty());
        QCOMPARE(client.textSends.size(), 1);
        QCOMPARE(fwd.progressDone(), 1);
        QVERIFY(!fwd.busy());
    }

    void contextModeAttributesAndIsNeverTheDefault()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QCOMPARE(fwd.forwardMode(), QStringLiteral("content"));
        fwd.setForwardMode(QStringLiteral("nonsense"));
        QCOMPARE(fwd.forwardMode(), QStringLiteral("content"));

        QVariantMap snap = selectedText(QStringLiteral("$a"),
                                        QStringLiteral("the body"));
        snap.insert(QStringLiteral("senderName"), QStringLiteral("Ann"));
        snap.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Secret"));
        fwd.beginSelection(QStringLiteral("!src:example.org"), { snap });

        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        QVERIFY2(!client.textSends.at(0).body.contains(QStringLiteral("Secret")),
                 "content mode leaked the source room's name");

        client.textSends.clear();
        fwd.setForwardMode(QStringLiteral("context"));
        fwd.beginSelection(QStringLiteral("!src:example.org"), { snap });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });
        const QString body = client.textSends.at(0).body;
        QVERIFY2(body.contains(QStringLiteral("Ann")), qPrintable(body));
        QVERIFY2(body.contains(QStringLiteral("Secret")), qPrintable(body));
        QVERIFY2(body.contains(QStringLiteral("the body")), qPrintable(body));
    }

    void beginRefusesRedactedEvent()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = textSnapshot();
        snap.insert(QStringLiteral("redacted"), true);
        fwd.begin(kRoomA, kEventA, snap);

        QVERIFY(!fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void beginRefusesLocalEcho()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = textSnapshot();
        snap.insert(QStringLiteral("isLocalEcho"), true);
        fwd.begin(kRoomA, kEventA, snap);

        QVERIFY(!fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void beginRefusesUndecryptableEvent()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = textSnapshot();
        snap.insert(QStringLiteral("undecryptable"), true);
        fwd.begin(kRoomA, kEventA, snap);

        QVERIFY(!fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void bothForwardSnapshotsCarryTheLocationFlag()
    {
        QFile file(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString qml = QString::fromUtf8(file.readAll());
        QCOMPARE(qml.count(QStringLiteral("app.forward.toggleSelected(")), 1);
        QCOMPARE(qml.count(QStringLiteral("app.forward.begin(")), 1);
        QCOMPARE(qml.count(QStringLiteral("isLocation: model.isLocation === true")), 2);
        const int toggle = qml.indexOf(QStringLiteral("app.forward.toggleSelected("));
        const int begin = qml.indexOf(QStringLiteral("app.forward.begin("));
        for (const int at : {toggle, begin}) {
            const int close = qml.indexOf(QStringLiteral("})"), at);
            QVERIFY(close > at);
            QVERIFY2(qml.mid(at, close - at)
                         .contains(QStringLiteral("isLocation: model.isLocation === true")),
                     "a forward snapshot omits isLocation");
        }
    }

    void beginRefusesALocationInsteadOfSendingItAsText()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = textSnapshot(QStringLiteral("Vilnius"));
        snap.insert(QStringLiteral("isLocation"), true);
        fwd.begin(kRoomA, kEventA, snap);

        QVERIFY(!fwd.active());
        QVERIFY(fwd.error().contains(QStringLiteral("Locations")));

        fwd.toggleSelected(QStringLiteral("$loc"), snap);
        QVERIFY(!fwd.isSelected(QStringLiteral("$loc")));
    }

    void aSpoilerTextIsConcealedInThePreview()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = textSnapshot(QStringLiteral("the butler did it"));
        snap.insert(QStringLiteral("formattedBody"),
                    QStringLiteral("whodunnit: <span data-mx-spoiler>the butler "
                                   "did it</span>"));
        fwd.begin(kRoomA, kEventA, snap);
        QVERIFY(fwd.active());
        QVERIFY2(!fwd.previewText().contains(QStringLiteral("butler")),
                 qPrintable(fwd.previewText()));
        QVERIFY2(fwd.previewText().contains(QStringLiteral("whodunnit")),
                 qPrintable(fwd.previewText()));
        QVERIFY(fwd.previewText().contains(QStringLiteral("█")));

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("plain words")));
        QCOMPARE(fwd.previewText(), QStringLiteral("Alice — plain words"));

        QFile file(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString qml = QString::fromUtf8(file.readAll());
        const int begin = qml.indexOf(QStringLiteral("app.forward.begin("));
        QVERIFY(begin > 0);
        const int close = qml.indexOf(QStringLiteral("})"), begin);
        QVERIFY2(qml.mid(begin, close - begin)
                     .contains(QStringLiteral("previewBody: root.timelineModel.replyPreviewForEvent(")),
                 "the forward snapshot omits the model's concealed preview");
    }

    void aTextSpoilerIsRefusedAtSendInsteadOfRevealed()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        QVariantMap snap = textSnapshot(QStringLiteral("* secret spoiler content"));
        snap.insert(QStringLiteral("formattedBody"),
                    QStringLiteral("<ul><li><span data-mx-spoiler>secret "
                                   "spoiler content</span></li></ul>"));
        fwd.begin(kRoomA, kEventA, snap);
        QVERIFY(fwd.active());

        fwd.forwardTo(kRoomB);

        QVERIFY(client.roomSends.isEmpty());
        QVERIFY(client.textSends.isEmpty());
        QCOMPARE(forwarded.count(), 0);
        QVERIFY(fwd.active());
        QVERIFY(!fwd.busy());
        QVERIFY2(fwd.error().contains(QStringLiteral("Spoiler")),
                 qPrintable(fwd.error()));
    }

    void aSanitizedSpoilerMarkerIsRefusedAtSend()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        QVariantMap snap = textSnapshot(QStringLiteral("secret spoiler content"));
        snap.insert(QStringLiteral("formattedBody"),
                    QStringLiteral("<a href=\"spoiler:toggle\" "
                                   "style=\"text-decoration:none\">"
                                   "<span style=\"background-color:#808080;"
                                   "color:#808080\">████</span></a>"));
        fwd.begin(kRoomA, kEventA, snap);
        fwd.forwardTo(kRoomB);

        QVERIFY(client.roomSends.isEmpty());
        QVERIFY(client.textSends.isEmpty());
        QCOMPARE(forwarded.count(), 0);
        QVERIFY2(fwd.error().contains(QStringLiteral("Spoiler")),
                 qPrintable(fwd.error()));
    }

    void aSpoilerCannotBeSelectedForForwarding()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap = selectedText(
            QStringLiteral("$spoiler"), QStringLiteral("secret spoiler content"));
        snap.insert(QStringLiteral("formattedBody"),
                    QStringLiteral("<span data-mx-spoiler>secret spoiler "
                                   "content</span>"));

        fwd.beginSelecting(QStringLiteral("!src:example.org"));
        fwd.toggleSelected(QStringLiteral("$spoiler"), snap);
        QVERIFY(!fwd.isSelected(QStringLiteral("$spoiler")));
        QCOMPARE(fwd.selectedCount(), 0);
        QVERIFY2(fwd.error().contains(QStringLiteral("Spoiler")),
                 qPrintable(fwd.error()));

        // A keyboard range bypasses toggleSelected, so the pump must refuse it too.
        fwd.cancelSelecting();
        QVariantMap plain = selectedText(QStringLiteral("$plain"),
                                         QStringLiteral("plain words"));
        fwd.beginSelection(QStringLiteral("!src:example.org"), { snap, plain });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), QStringLiteral("!x:e.org") } } });

        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).body, QStringLiteral("plain words"));
        client.ackAll();
        QCOMPARE(fwd.progressTotal(), 2);
        QCOMPARE(fwd.progressDone(), 2);
        QCOMPARE(fwd.failureCount(), 1);
        const QVariantMap failure = fwd.failures().at(0).toMap();
        QCOMPARE(failure.value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$spoiler"));
        QVERIFY2(failure.value(QStringLiteral("message")).toString()
                     .contains(QStringLiteral("Spoiler")),
                 qPrintable(failure.value(QStringLiteral("message")).toString()));
    }

    void beginRefusesEmptyTextBody()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("   ")));

        QVERIFY(!fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void beginRefusesMediaWithNoMediaKey()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap snap;
        snap.insert(QStringLiteral("isImage"), true);
        fwd.begin(kRoomA, kEventA, snap);

        QVERIFY(!fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void textForwardSendsPlainBodyWithNoRelationThenNavigates()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, textSnapshot(QStringLiteral("hi from A")));
        QVERIFY(fwd.active());

        fwd.forwardTo(kRoomB);

        QCOMPARE(client.textSends.size(), 1);
        QCOMPARE(client.textSends.first().roomId, kRoomB);
        QCOMPARE(client.textSends.first().body, QStringLiteral("hi from A"));
        QCOMPARE(client.attachmentSends.size(), 0);

        QCOMPARE(forwarded.count(), 1);
        QCOMPARE(forwarded.first().at(0).toString(), kRoomB);
        QVERIFY(!fwd.active());
        QVERIFY(!fwd.busy());
    }

    void mediaForwardRefetchesFreshBytesAndReuploadsThem()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);

        QCOMPARE(client.fetches.size(), 1);
        QCOMPARE(client.fetches.first().mediaKey, QStringLiteral("$mediaX"));
        QCOMPARE(client.attachmentSends.size(), 0);
        QVERIFY(fwd.busy());

        const QByteArray realBytes = realGifBytes();
        client.succeed(client.fetches.first().opId, realBytes);

        QCOMPARE(client.attachmentSends.size(), 1);
        const auto &sent = client.attachmentSends.first();
        QCOMPARE(sent.roomId, kRoomB);
        QCOMPARE(sent.bytes, realBytes);
        QCOMPARE(sent.filename, QStringLiteral("cat.png"));
        QCOMPARE(sent.mime, QStringLiteral("image/gif"));
        QCOMPARE(sent.width, 1);
        QCOMPARE(sent.height, 1);

        QCOMPARE(forwarded.count(), 1);
        QCOMPARE(forwarded.first().at(0).toString(), kRoomB);
        QVERIFY(!fwd.active());
    }

    void aCaptionTravelsWithTheMediaAndAFileNameBodyDoesNot()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        QVariantMap captioned = mediaSnapshot(QStringLiteral("$mediaX"));
        captioned.insert(QStringLiteral("body"), QStringLiteral("look at this"));
        fwd.begin(kRoomA, kEventA, captioned);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().caption, QStringLiteral("look at this"));
        QCOMPARE(client.textSends.size(), 0);

        QVariantMap bare = mediaSnapshot(QStringLiteral("$mediaY"));
        bare.insert(QStringLiteral("body"), QStringLiteral("CAT.png"));
        fwd.begin(kRoomA, kEventA, bare);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.last().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 2);
        QVERIFY(client.attachmentSends.last().caption.isEmpty());

        QVariantMap filenameLess =
            mediaSnapshot(QStringLiteral("$mediaZ"), QString{});
        filenameLess.insert(QStringLiteral("body"),
                            QStringLiteral("look at this"));
        fwd.begin(kRoomA, kEventA, filenameLess);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.last().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 3);
        QCOMPARE(client.attachmentSends.last().caption,
                 QStringLiteral("look at this"));

        filenameLess.insert(QStringLiteral("body"),
                            QStringLiteral("holiday photo.PNG"));
        fwd.begin(kRoomA, kEventA, filenameLess);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.last().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 4);
        QCOMPARE(client.attachmentSends.last().caption, QString());
        QCOMPARE(client.attachmentSends.last().filename,
                 QStringLiteral("holiday photo.PNG"));
    }

    void aReplyFallbackIsNotForwardedAsTheCaption()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        QVariantMap reply = mediaSnapshot(QStringLiteral("$mediaR"));
        reply.insert(QStringLiteral("body"),
                     QStringLiteral("> <@a:x> hi\n\nthe caption"));
        fwd.begin(kRoomA, kEventA, reply);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.last().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.last().caption, QStringLiteral("the caption"));
    }

    void aSpoilerIsForwardedWithItsMarkerOrNotAtAll()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        QVariantMap snapshot = mediaSnapshot(QStringLiteral("$mediaX"));
        snapshot.insert(QStringLiteral("mediaSpoiler"), true);
        fwd.begin(kRoomA, kEventA, snapshot);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.spoilerSends, QList<QString>{ kRoomB });
        QCOMPARE(client.attachmentSends.size(), 0);

        client.spoilerSupported = false;
        fwd.begin(kRoomA, kEventA, snapshot);
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.last().opId, realGifBytes());
        QCOMPARE(client.spoilerSends.size(), 1);
        QCOMPARE(client.attachmentSends.size(), 0);
        QVERIFY(!fwd.error().isEmpty());
    }

    void mediaFetchFailureLeavesDialogOpenWithError()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);

        client.fail(client.fetches.first().opId, QStringLiteral("network"));

        QCOMPARE(forwarded.count(), 0);
        QVERIFY(fwd.active());
        QVERIFY(!fwd.busy());
        QVERIFY(!fwd.error().isEmpty());
        QCOMPARE(client.attachmentSends.size(), 0);
    }

    void attachmentDispatchFailureLeavesDialogOpenWithError()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        client.rejectNextAttachment = true;
        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, realGifBytes());

        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(forwarded.count(), 0);
        QVERIFY(fwd.active());
        QVERIFY(!fwd.error().isEmpty());
    }

    void secondBeginInvalidatesFirstForwardsPendingFetch()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaA")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);
        const quint64 staleOp = client.fetches.first().opId;

        fwd.begin(kRoomA, kEventB, mediaSnapshot(QStringLiteral("$mediaB")));
        fwd.forwardTo(kRoomA);
        QCOMPARE(client.fetches.size(), 2);

        client.succeed(staleOp, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 0);
        QCOMPARE(forwarded.count(), 0);
        QVERIFY(fwd.busy());

        client.succeed(client.fetches.at(1).opId, realPngBytes());
        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().roomId, kRoomA);
        QCOMPARE(client.attachmentSends.first().bytes, realPngBytes());
        QCOMPARE(forwarded.count(), 1);
    }

    void cancelledForwardIgnoresLateMediaAnswer()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);

        fwd.cancel();
        QVERIFY(!fwd.active());

        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 0);
        QCOMPARE(forwarded.count(), 0);
    }

    void unrelatedMediaBridgeTrafficIsIgnored()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);

        bridge.fetchFullForStar(QStringLiteral("$someoneElsesMedia"));
        QCOMPARE(client.fetches.size(), 2);
        client.succeed(client.fetches.at(1).opId, realPngBytes());

        QCOMPARE(client.attachmentSends.size(), 0);
        QVERIFY(fwd.busy());

        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().bytes, realGifBytes());
    }

    void secondForwardToWhileBusyIsANoOp()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);
        QVERIFY(fwd.busy());

        fwd.forwardTo(kRoomA);
        QCOMPARE(client.fetches.size(), 1);

        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().roomId, kRoomB);
    }

    void logoutResetsAnInProgressForward()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaX")));
        fwd.forwardTo(kRoomB);
        QVERIFY(fwd.active());

        client.emitLoggedOut();
        QVERIFY(!fwd.active());
        QVERIFY(!fwd.busy());

        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 0);
    }
    void forwardedFilenameIsSanitized()
    {
        QCOMPARE(ForwardController::sanitizedForwardFilename(
                     QStringLiteral("../../../etc/passwd")),
                 QStringLiteral("passwd"));
        QCOMPARE(ForwardController::sanitizedForwardFilename(
                     QStringLiteral("C:\\Windows\\System32\\evil.dll")),
                 QStringLiteral("evil.dll"));
        QCOMPARE(ForwardController::sanitizedForwardFilename(
                     QStringLiteral(".bashrc")),
                 QStringLiteral("bashrc"));
        QCOMPARE(ForwardController::sanitizedForwardFilename(
                     QStringLiteral("holiday.jpg")),
                 QStringLiteral("holiday.jpg"));
        QVERIFY(ForwardController::sanitizedForwardFilename(
                    QString(400, QLatin1Char('a'))).size() <= 128);
    }

    void unverifiableImageClaimIsRefusedRatherThanReUploaded()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$svg")));
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.fetches.size(), 1);

        client.succeed(client.fetches.first().opId,
                       QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"));

        QCOMPARE(client.attachmentSends.size(), 0);
        QVERIFY(!fwd.error().isEmpty());
        QVERIFY2(fwd.active(),
                 "the dialog must stay open so the refusal is visible");
    }

    void mediaForwardsToARoomWhoseTimelineIsNotOpen()
    {
        FakeClient client;
        client.openRoomId = kRoomA;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);
        QSignalSpy forwarded(&fwd, &ForwardController::forwarded);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaA")));
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, realGifBytes());

        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().roomId, kRoomB);
        QCOMPARE(forwarded.count(), 1);
        QVERIFY(fwd.error().isEmpty());
    }

    void backendWithoutRoomScopedSendStillForwardsIntoTheOpenRoom()
    {
        FakeClient client;
        client.roomScopedSupported = false;
        client.openRoomId = kRoomA;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$mediaA")));
        fwd.forwardTo(kRoomA);
        client.succeed(client.fetches.first().opId, realGifBytes());
        QCOMPARE(client.attachmentSends.size(), 1);
        QVERIFY(fwd.error().isEmpty());
    }

    void aLargeImageIsNotMistakenForUnsafeContent()
    {
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        QImage big(5120, 2880, QImage::Format_RGB32);
        big.fill(Qt::blue);
        QByteArray png;
        QBuffer buf(&png);
        buf.open(QIODevice::WriteOnly);
        QVERIFY(big.save(&buf, "PNG"));
        buf.close();

        fwd.begin(kRoomA, kEventA, mediaSnapshot(QStringLiteral("$big")));
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, png);

        QCOMPARE(client.attachmentSends.size(), 1);
        QCOMPARE(client.attachmentSends.first().mime, QStringLiteral("image/png"));
        QCOMPARE(client.attachmentSends.first().width, 5120);
        QVERIFY2(fwd.error().isEmpty(), "a large PNG is ordinary content");
    }

    void aRotatedPhotoIsForwardedWithItsDisplayedSize_data()
    {
        QTest::addColumn<int>("orientation");
        QTest::addColumn<QSize>("displayed");
        QTest::addColumn<QPoint>("redAt");
        QTest::newRow("upright") << 1 << QSize(64, 32) << QPoint(8, 8);
        QTest::newRow("180") << 3 << QSize(64, 32) << QPoint(56, 24);
        QTest::newRow("90cw") << 6 << QSize(32, 64) << QPoint(24, 8);
        QTest::newRow("90ccw") << 8 << QSize(32, 64) << QPoint(8, 56);
    }

    void aRotatedPhotoIsForwardedWithItsDisplayedSize()
    {
        QFETCH(int, orientation);
        QFETCH(QSize, displayed);
        QFETCH(QPoint, redAt);
        FakeClient client;
        MediaBridge bridge;
        bridge.setClient(&client);
        ForwardController fwd;
        fwd.setClient(&client);
        fwd.setMediaBridge(&bridge);

        const QByteArray original = rotatedJpeg(orientation);
        fwd.begin(kRoomA, kEventA,
                  mediaSnapshot(QStringLiteral("$photo"),
                                QStringLiteral("photo.jpg"),
                                QStringLiteral("image/jpeg")));
        fwd.forwardTo(kRoomB);
        client.succeed(client.fetches.first().opId, original,
                       QStringLiteral("image/jpeg"));

        QCOMPARE(client.attachmentSends.size(), 1);
        const auto &sent = client.attachmentSends.first();
        QCOMPARE(QSize(sent.width, sent.height), displayed);
        QCOMPARE(sent.bytes, original);
        QByteArray bytes = sent.bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        reader.setAutoTransform(true);
        const QImage shown = reader.read();
        QCOMPARE(shown.size(), displayed);
        QVERIFY(isRed(shown.pixel(redAt)));
        QVERIFY(!isRed(shown.pixel(displayed.width() - 1 - redAt.x(),
                                   displayed.height() - 1 - redAt.y())));
    }

    void aQuotedMessageKeepsBlockquoteSeparateFromItsAnswer()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap quoted = textSnapshot(QStringLiteral("> quoted text\nmy answer"));
        quoted.insert(QStringLiteral("forwardHtml"), QStringLiteral(
            "<blockquote><p>quoted text</p></blockquote><p>my answer</p>"));
        fwd.begin(kRoomA, kEventA, quoted);
        fwd.forwardTo(kRoomB);

        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).body, QStringLiteral("> quoted text\nmy answer"));
        QCOMPARE(client.roomSends.at(0).bodySpec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("html"));
        QCOMPARE(client.roomSends.at(0).bodySpec.value(QStringLiteral("html")).toString(),
                 QStringLiteral("<blockquote><p>quoted text</p></blockquote><p>my answer</p>"));

        QVariantMap noCaret = selectedText(QStringLiteral("$q"),
                                           QStringLiteral("quoted text\nmy answer"));
        noCaret.insert(QStringLiteral("forwardHtml"), QStringLiteral(
            "<blockquote><p>quoted text</p></blockquote><p>my answer</p>"));
        fwd.beginSelection(kRoomA, { noCaret });
        fwd.sendSelection({ QVariantMap{
            { QStringLiteral("roomId"), kRoomB },
            { QStringLiteral("threadRootId"), QStringLiteral("$root") } } });
        QCOMPARE(client.roomSends.size(), 2);
        QVERIFY(client.roomSends.at(1).threadPath);
        QCOMPARE(client.roomSends.at(1).bodySpec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("html"));
        QCOMPARE(client.roomSends.at(1).bodySpec.value(QStringLiteral("html")).toString(),
                 QStringLiteral("<blockquote><p>quoted text</p></blockquote><p>my answer</p>"));
    }

    void aReplyFallbackIsDroppedWhileATypedQuoteStays()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap replyWithQuote = selectedText(
            QStringLiteral("$r1"),
            QStringLiteral("> <@alice:e.org> orig https://secret.example\n\n> writer quote\nmy answer"));
        replyWithQuote.insert(QStringLiteral("forwardHtml"), QStringLiteral(
            "<mx-reply><blockquote><a href=\"https://matrix.to/#/!src/$e\">In reply to</a> "
            "<a href=\"https://matrix.to/#/@alice:e.org\">@alice:e.org</a><br>"
            "<a href=\"https://secret.example\">orig</a></blockquote></mx-reply>"
            "<blockquote><p>writer quote</p></blockquote><p>my answer</p>"));

        QVariantMap plainReply = selectedText(
            QStringLiteral("$r2"),
            QStringLiteral("> <@alice:e.org> orig\n\njust thanks"));
        plainReply.insert(QStringLiteral("forwardHtml"), QStringLiteral(
            "<mx-reply><blockquote>orig</blockquote></mx-reply>just thanks"));

        fwd.beginSelection(kRoomA, { replyWithQuote, plainReply });
        fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });

        QCOMPARE(client.roomSends.size(), 2);
        QCOMPARE(client.roomSends.at(0).body,
                 QStringLiteral("> writer quote\nmy answer"));
        QVERIFY(!client.roomSends.at(0).body.contains(QStringLiteral("secret.example")));
        QCOMPARE(client.roomSends.at(0).bodySpec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("html"));
        QCOMPARE(client.roomSends.at(0).bodySpec.value(QStringLiteral("html")).toString(),
                 QStringLiteral("<blockquote><p>writer quote</p></blockquote><p>my answer</p>"));

        QCOMPARE(client.roomSends.at(1).body, QStringLiteral("just thanks"));
        QCOMPARE(client.roomSends.at(1).bodySpec.value(QStringLiteral("format")).toString(),
                 QStringLiteral("plain"));
        QVERIFY(!client.roomSends.at(1).bodySpec.contains(QStringLiteral("html")));
    }

    void listsCodeBlocksCustomEmojiAndContextAttributionStayFormatted()
    {
        FakeClient client;
        ForwardController fwd;
        fwd.setClient(&client);

        QVariantMap rich = selectedText(
            QStringLiteral("$rich"), QStringLiteral("- a\n- b\nfn main() {}\nhi :blob:"));
        rich.insert(QStringLiteral("senderName"), QStringLiteral("Ann <admin>"));
        rich.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Dev & Ops"));
        rich.insert(QStringLiteral("forwardHtml"), QStringLiteral(
            "<ul><li>a</li><li>b</li></ul>"
            "<pre><code class=\"language-rust\">fn main() {}</code></pre>"
            "<p>hi <img data-mx-emoticon src=\"mxc://e.org/blob\" alt=\":blob:\" title=\"blob\" height=\"32\"></p>"));

        fwd.setForwardMode(QStringLiteral("context"));
        fwd.beginSelection(kRoomA, { rich });
        fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });

        QCOMPARE(client.roomSends.size(), 1);
        const QString html =
            client.roomSends.at(0).bodySpec.value(QStringLiteral("html")).toString();
        QVERIFY2(html.startsWith(QStringLiteral("<p>Forwarded from Ann &lt;admin&gt;")),
                 qPrintable(html));
        QVERIFY2(html.contains(QStringLiteral("Dev &amp; Ops</p><ul><li>a</li><li>b</li></ul>")),
                 qPrintable(html));
        QVERIFY(html.contains(QStringLiteral("<pre><code class=\"language-rust\">fn main() {}</code></pre>")));
        QVERIFY(html.contains(QStringLiteral("data-mx-emoticon src=\"mxc://e.org/blob\"")));
    }

    void bothForwardSnapshotsCarryForwardHtml()
    {
        QFile file(QStringLiteral(QML_DIR "/MessageDelegate.qml"));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString qml = QString::fromUtf8(file.readAll());
        const int toggle = qml.indexOf(QStringLiteral("app.forward.toggleSelected("));
        const int begin = qml.indexOf(QStringLiteral("app.forward.begin("));
        for (const int at : {toggle, begin}) {
            QVERIFY(at > 0);
            const int close = qml.indexOf(QStringLiteral("})"), at);
            QVERIFY(close > at);
            QVERIFY2(qml.mid(at, close - at)
                         .contains(QStringLiteral("forwardHtml:")),
                     "a forward snapshot omits forwardHtml");
        }
    }

    void contextModeAddsPermalinkForPublicPlainHtmlAndMedia()
    {
        Rig rig;
        RoomInfo pub;
        pub.id = kRoomA;
        pub.name = QStringLiteral("Public");
        pub.joinRule = QStringLiteral("public");
        pub.encrypted = false;
        pub.encryptionKnown = true;
        pub.viaServers = { QStringLiteral("example.org"),
                           QStringLiteral("backup.org") };
        pub.viaServersKnown = true;
        rig.client.roomList = { pub };

        QVariantMap plain = selectedText(QStringLiteral("$e1"),
                                         QStringLiteral("hello world"));
        plain.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
        plain.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Public"));

        QVariantMap rich = selectedText(QStringLiteral("$e2"),
                                        QStringLiteral("hi bold"));
        rich.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
        rich.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Public"));
        rich.insert(QStringLiteral("forwardHtml"), QStringLiteral("<p><b>hi</b> bold</p>"));

        QVariantMap bareImg = selectedMedia(QStringLiteral("$m1"));
        bareImg.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
        bareImg.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Public"));

        QVariantMap capImg = selectedMedia(QStringLiteral("$m2"));
        capImg.insert(QStringLiteral("body"), QStringLiteral("nice photo"));
        capImg.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
        capImg.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Public"));

        rig.fwd.setForwardMode(QStringLiteral("context"));
        rig.fwd.beginSelection(kRoomA, { plain, rich, bareImg, capImg });
        QVERIFY(rig.fwd.sourceAllowsLink());
        rig.fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });

        QCOMPARE(rig.client.roomSends.size(), 2);
        const QString link1 = QStringLiteral(
            "https://matrix.to/#/!a:example.org/$e1?via=example.org&via=backup.org");
        QVERIFY2(rig.client.roomSends.at(0).body.contains(link1),
                 qPrintable(rig.client.roomSends.at(0).body));
        QVERIFY(rig.client.roomSends.at(0).body.endsWith(QStringLiteral("\nhello world")));
        QCOMPARE(rig.client.roomSends.at(0).bodySpec
                     .value(QStringLiteral("format")).toString(),
                 QStringLiteral("plain"));

        const QString link2 = QStringLiteral(
            "https://matrix.to/#/!a:example.org/$e2?via=example.org&via=backup.org");
        const QString link2Html = QStringLiteral(
            "https://matrix.to/#/!a:example.org/$e2?via=example.org&amp;via=backup.org");
        QVERIFY2(rig.client.roomSends.at(1).body.contains(link2),
                 qPrintable(rig.client.roomSends.at(1).body));
        const QString html = rig.client.roomSends.at(1).bodySpec
            .value(QStringLiteral("html")).toString();
        QVERIFY2(html.contains(QStringLiteral("<a href=\"%1\">%1</a></p><p><b>hi</b> bold</p>")
                                   .arg(link2Html)),
                 qPrintable(html));

        QCOMPARE(rig.client.fetches.size(), 1);
        rig.client.succeed(rig.client.fetches.last().opId, realPngBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 1);
        const QString linkM1 = QStringLiteral(
            "https://matrix.to/#/!a:example.org/$m1?via=example.org&via=backup.org");
        QVERIFY2(rig.client.attachmentSends.at(0).caption.contains(linkM1),
                 qPrintable(rig.client.attachmentSends.at(0).caption));
        rig.client.settle(rig.client.attachmentSends.at(0));

        QCOMPARE(rig.client.fetches.size(), 2);
        rig.client.succeed(rig.client.fetches.last().opId, realPngBytes());
        QCOMPARE(rig.client.attachmentSends.size(), 2);
        const QString linkM2 = QStringLiteral(
            "https://matrix.to/#/!a:example.org/$m2?via=example.org&via=backup.org");
        QVERIFY2(rig.client.attachmentSends.at(1).caption.contains(linkM2),
                 qPrintable(rig.client.attachmentSends.at(1).caption));
        QVERIFY(rig.client.attachmentSends.at(1).caption.endsWith(
            QStringLiteral("\nnice photo")));
    }

    void contextModeOmitsPermalinkForOneToOneAndInviteOnlyEncryptedRooms()
    {
        auto sendOnce = [](const RoomInfo &room, bool *allowsOut) {
            FakeClient client;
            client.roomList = { room };
            ForwardController fwd;
            fwd.setClient(&client);
            QVariantMap snap = selectedText(QStringLiteral("$ev"),
                                            QStringLiteral("body"));
            snap.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
            snap.insert(QStringLiteral("sourceRoomName"), room.name);
            fwd.setForwardMode(QStringLiteral("context"));
            fwd.beginSelection(room.id, { snap });
            *allowsOut = fwd.sourceAllowsLink();
            fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });
            return client.roomSends.isEmpty() ? QString() : client.roomSends.first().body;
        };

        auto makeRoom = [](bool isDirect, bool encrypted, bool encKnown,
                           const QString &joinRule) {
            RoomInfo r;
            r.id = kRoomA;
            r.name = QStringLiteral("Src");
            r.isDirect = isDirect;
            if (isDirect) {
                r.directUserId = QStringLiteral("@bob:example.org");
                r.directUserIds = { r.directUserId };
                r.activeMemberCount = 2;
            } else {
                r.activeMemberCount = 5;
            }
            r.encrypted = encrypted;
            r.encryptionKnown = encKnown;
            r.joinRule = joinRule;
            return r;
        };

        bool allows = true;
        // 1:1 chats (unencrypted and encrypted) must never emit a link.
        QString body = sendOnce(makeRoom(true, false, true, QStringLiteral("invite")), &allows);
        QVERIFY(!allows);
        QVERIFY(body.contains(QStringLiteral("Forwarded from Alice")));
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        body = sendOnce(makeRoom(true, true, true, QStringLiteral("invite")), &allows);
        QVERIFY(!allows);
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        // Invite-only encrypted room and unknown encrypted/joinRule fail closed.
        body = sendOnce(makeRoom(false, true, true, QStringLiteral("invite")), &allows);
        QVERIFY(!allows);
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        body = sendOnce(makeRoom(false, true, true, QString()), &allows);
        QVERIFY(!allows);
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        body = sendOnce(makeRoom(false, false, false, QStringLiteral("invite")), &allows);
        QVERIFY(!allows);
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        body = sendOnce(makeRoom(false, false, false, QStringLiteral("public")), &allows);
        QVERIFY(!allows);
        QVERIFY(!body.contains(QStringLiteral("matrix.to")));

        // Public encrypted, restricted encrypted, knock encrypted and unencrypted
        // invite-only rooms allow the link.
        for (const RoomInfo &allowed : {
                 makeRoom(false, true, true, QStringLiteral("public")),
                 makeRoom(false, true, true, QStringLiteral("restricted")),
                 makeRoom(false, true, true, QStringLiteral("knock")),
                 makeRoom(false, false, true, QStringLiteral("invite")),
             }) {
            body = sendOnce(allowed, &allows);
            QVERIFY(allows);
            QVERIFY2(body.contains(QStringLiteral("https://matrix.to/#/!a:example.org/$ev")),
                     qPrintable(body));
        }
    }

    void contentModeAndSingleForwardNeverAddPermalink()
    {
        FakeClient client;
        RoomInfo pub;
        pub.id = kRoomA;
        pub.name = QStringLiteral("Public");
        pub.joinRule = QStringLiteral("public");
        client.roomList = { pub };

        ForwardController fwd;
        fwd.setClient(&client);
        QVariantMap snap = selectedText(QStringLiteral("$ev1"),
                                        QStringLiteral("clean copy"));
        snap.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));
        snap.insert(QStringLiteral("sourceRoomName"), QStringLiteral("Public"));

        fwd.setForwardMode(QStringLiteral("content"));
        fwd.beginSelection(kRoomA, { snap });
        QVERIFY(fwd.sourceAllowsLink());
        fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });
        QCOMPARE(client.roomSends.size(), 1);
        QCOMPARE(client.roomSends.at(0).body, QStringLiteral("clean copy"));
        QVERIFY(!client.roomSends.at(0).body.contains(QStringLiteral("matrix.to")));

        fwd.begin(kRoomA, QStringLiteral("$ev1"), snap);
        fwd.forwardTo(kRoomB);
        QCOMPARE(client.roomSends.size(), 2);
        QCOMPARE(client.roomSends.at(1).body, QStringLiteral("clean copy"));
        QVERIFY(!client.roomSends.at(1).body.contains(QStringLiteral("matrix.to")));
    }

    void threadSourceRoomIdNeverLeaksCompositeDelimiterIntoPermalink()
    {
        FakeClient client;
        RoomInfo pub;
        pub.id = kRoomA;
        pub.name = QStringLiteral("Public");
        pub.joinRule = QStringLiteral("public");
        client.roomList = { pub };

        ForwardController fwd;
        fwd.setClient(&client);
        QVariantMap snap = selectedText(QStringLiteral("$reply"),
                                        QStringLiteral("in thread"));
        snap.insert(QStringLiteral("senderName"), QStringLiteral("Alice"));

        fwd.setForwardMode(QStringLiteral("context"));
        fwd.beginSelection(MatrixClient::threadTimelineId(kRoomA, QStringLiteral("$root")),
                           { snap });
        QVERIFY(fwd.sourceAllowsLink());
        fwd.sendSelection({ QVariantMap{ { QStringLiteral("roomId"), kRoomB } } });
        QCOMPARE(client.roomSends.size(), 1);
        const QString body = client.roomSends.at(0).body;
        QVERIFY(!body.contains(QChar(0x1f)));
        QVERIFY2(body.contains(QStringLiteral(
                     "https://matrix.to/#/!a:example.org/$reply?via=example.org")),
                 qPrintable(body));
    }

};

QTEST_MAIN(ForwardMessageTest)
#include "ForwardMessageTest.moc"
