
#include "matrix/MatrixClient.h"
#include "media/StagedImageStore.h"
#include "models/AttachmentQueueModel.h"
#include "models/MessageComposer.h"

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QMimeData>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtTest/QtTest>

#include <utility>

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    quint64 nextOp = 1;
    quint64 lastOpId = 0;
    int fileSends = 0;
    int byteSends = 0;
    QString lastMime;
    QString lastFilename;
    qint64 serverLimit = 0;
    bool rejectSends = false;
    bool capturePathBytes = false;
    QByteArray lastPathBytes;
    QByteArray handedBytes;
    int handoffs = 0;

    void recordBytes(const QByteArray &bytes)
    {
        if (!capturePathBytes)
            return;
        handedBytes = bytes;
        ++handoffs;
    }
    QByteArray payload() const { return handedBytes; }

    // The real backend reopens a path at dispatch; capture what it would read.
    bool readPath(const QString &path)
    {
        if (!capturePathBytes)
            return true;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            lastPathBytes.clear();
            return false;
        }
        lastPathBytes = file.readAll();
        recordBytes(lastPathBytes);
        return !lastPathBytes.isEmpty();
    }

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString userId = QStringLiteral("@me:example.org");
    QString currentUserId() const override { return userId; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    using MatrixClient::sendTextMessage;
    void sendTextMessage(const QString &room, const QString &body) override
    {
        put(room, body);
    }

    // The backend's send order: a send fills the place begun for it, any other
    // goes to the end, and nothing passes a place that is still open.
    struct Slot {
        quint64 place = 0;
        QString room;
        QString what;
        bool open = false;
    };
    QList<Slot> order;
    quint64 nextPlace = 1000;
    quint64 begun = 0;
    quint64 reserveSendPlace(const QString &room, const QString &root) override
    {
        order.append({++nextPlace, lane(room, root), {}, true});
        return nextPlace;
    }
    void beginSendPlace(quint64 place) override { begun = place; }
    void endSendPlace(quint64 place) override
    {
        if (begun == place)
            begun = 0;
        for (Slot &slot : order) {
            if (slot.place == place)
                slot.open = false;
        }
    }
    static QString lane(const QString &room, const QString &root = QString())
    {
        return room + QLatin1Char('|') + root;
    }
    void put(const QString &room, const QString &what,
             const QString &root = QString())
    {
        const QString target = lane(room, root);
        for (Slot &slot : order) {
            if (begun != 0 && slot.place == begun && slot.open
                && slot.room == target) {
                begun = 0;
                slot.open = false;
                slot.what = what;
                return;
            }
        }
        order.append({0, target, what, false});
    }
    QStringList wire(const QString &room, const QString &root = QString()) const
    {
        QStringList out;
        for (const Slot &slot : order) {
            if (slot.room != lane(room, root))
                continue;
            if (slot.open)
                break;
            if (!slot.what.isEmpty())
                out << slot.what;
        }
        return out;
    }
    int openPlaces() const
    {
        int open = 0;
        for (const Slot &slot : order)
            open += slot.open ? 1 : 0;
        return open;
    }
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

    bool supportsAttachmentSend() const override { return true; }
    qint64 maxUploadSize() const override { return serverLimit; }
    QString lastFilePath;
    int lastFileWidth = 0;
    int lastFileHeight = 0;
    quint64 sendAttachment(const QString &room, const QString &path,
                           const QString &filename, const QString &mime,
                           const QString &caption,
                           int width, int height, bool, qint64 durationMs,
                           const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++fileSends;
        put(room, filename);
        lastFilePath = path;
        lastFilename = filename;
        lastFileWidth = width;
        lastFileHeight = height;
        lastReplyTo = replyTo;
        lastCaption = caption;
        lastMime = mime;
        lastDurationMs = durationMs;
        lastOpId = nextOp++;
        return lastOpId;
    }
    QString lastReplyTo;
    QString lastCaption;
    int videoSends = 0;
    QByteArray lastThumbnail;
    int lastThumbWidth = 0;
    int lastThumbHeight = 0;
    int lastVideoWidth = 0;
    int lastVideoHeight = 0;
    qint64 lastDurationMs = 0;
    quint64 sendVideo(const QString &room, const QString &,
                      const QString &filename, const QString &mime,
                      const QString &, int width, int height,
                      qint64 durationMs, const QByteArray &thumbnail,
                      int thumbnailWidth, int thumbnailHeight,
                      const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++videoSends;
        put(room, filename);
        lastReplyTo = replyTo;
        lastMime = mime;
        lastFilename = filename;
        lastVideoWidth = width;
        lastVideoHeight = height;
        lastDurationMs = durationMs;
        lastThumbnail = thumbnail;
        lastThumbWidth = thumbnailWidth;
        lastThumbHeight = thumbnailHeight;
        lastOpId = nextOp++;
        return lastOpId;
    }
    int imageThumbSends = 0;
    int lastImageWidth = 0;
    int lastImageHeight = 0;
    quint64 sendImageWithThumbnail(const QString &, const QString &,
                                   const QString &mime, const QString &,
                                   int width, int height,
                                   const QByteArray &thumbnail,
                                   int thumbnailWidth,
                                   int thumbnailHeight,
                                   const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++imageThumbSends;
        lastReplyTo = replyTo;
        lastMime = mime;
        lastImageWidth = width;
        lastImageHeight = height;
        lastThumbnail = thumbnail;
        lastThumbWidth = thumbnailWidth;
        lastThumbHeight = thumbnailHeight;
        lastOpId = nextOp++;
        return lastOpId;
    }
    QByteArray lastBytes;
    quint64 sendAttachmentBytes(const QString &room, const QByteArray &bytes,
                                const QString &filename, const QString &mime,
                                int, int, const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++byteSends;
        put(room, filename);
        lastBytes = bytes;
        lastReplyTo = replyTo;
        lastFilename = filename;
        lastMime = mime;
        lastOpId = nextOp++;
        return lastOpId;
    }
    quint64 sendThreadAttachmentBytes(const QString &room,
                                      const QString &rootEventId,
                                      const QByteArray &bytes,
                                      const QString &filename,
                                      const QString &mime,
                                      int, int,
                                      const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++byteSends;
        put(room, filename, rootEventId);
        lastBytes = bytes;
        lastReplyTo = replyTo;
        lastFilename = filename;
        lastMime = mime;
        lastOpId = nextOp++;
        return lastOpId;
    }
    bool spoilerSupport = true;
    int spoilerSends = 0;
    QString lastSpoilerThread;
    QString lastSpoilerPath;
    bool supportsSpoilerMedia() const override { return spoilerSupport; }
    quint64 sendSpoilerMedia(const QString &spoilerRoom, const QString &threadRootId,
                             const QString &localPath, const QByteArray &bytes,
                             const QString &filename, const QString &mime,
                             const QString &caption, int, int, qint64, bool,
                             const QByteArray &, int, int,
                             const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        if (localPath.isEmpty())
            recordBytes(bytes);
        else if (!readPath(localPath))
            return 0;
        ++spoilerSends;
        put(spoilerRoom, filename, threadRootId);
        lastSpoilerThread = threadRootId;
        lastSpoilerPath = localPath;
        lastFilename = filename;
        lastMime = mime;
        lastCaption = caption;
        lastReplyTo = replyTo;
        lastOpId = nextOp++;
        return lastOpId;
    }
    int voiceSends = 0;
    QString lastVoiceRoom;
    quint64 sendVoiceMessage(const QString &roomId, const QString &,
                             const QString &, qint64,
                             const QList<int> &,
                             const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++voiceSends;
        put(roomId, QStringLiteral("voice"));
        lastReplyTo = replyTo;
        lastVoiceRoom = roomId;
        lastOpId = nextOp++;
        return lastOpId;
    }
};

QString writeFile(const QTemporaryDir &dir, const QString &name,
                  const QByteArray &content)
{
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(content);
    file.close();
    return path;
}

// Keeps every worker busy, so a paste stays unencoded until release().
class PoolHold
{
public:
    PoolHold()
        : m_threads(QThreadPool::globalInstance()->maxThreadCount())
    {
        for (int i = 0; i < m_threads; ++i)
            QThreadPool::globalInstance()->start([this] {
                m_started.release();
                m_gate.acquire();
            });
        m_held = m_started.tryAcquire(m_threads, 10000);
    }
    ~PoolHold() { release(); }
    bool held() const { return m_held; }
    void release()
    {
        if (std::exchange(m_released, true))
            return;
        m_gate.release(m_threads);
        QThreadPool::globalInstance()->waitForDone();
    }

private:
    int m_threads;
    QSemaphore m_started;
    QSemaphore m_gate;
    bool m_held = false;
    bool m_released = false;
};

bool pasteLargePicture(MessageComposer &composer)
{
    QImage image(2000, 1500, QImage::Format_RGB32);
    image.fill(Qt::darkCyan);
    QGuiApplication::clipboard()->setImage(image);
    return composer.pasteFromClipboard();
}

const QByteArray kClip = QByteArray::fromHex(
    "000000206674797069736f6d0000020069736f6d69736f32617663316d703431");

QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray tinyPng()
{
    QByteArray png = QByteArray::fromHex(
        "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c489"
        "0000000d4944415478da63fcff9fa10e0003030101c9fe92ef0000000049454e44"
        "ae426082");
    return png;
}

}

class AttachmentOrderTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rowsAreDispatchedOneAtATimeInTrayOrder()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);

        QTemporaryDir dir;
        for (const char *name : { "a.bin", "b.bin", "c.bin" })
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QString::fromLatin1(name), QByteArray(16, 'a'))));
        QCOMPARE(composer.attachments()->rowCount(), 3);

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("a.bin")));

        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {},
            true, QStringLiteral("txn-%1").arg(client.lastOpId));
        QCOMPARE(client.fileSends, 2);
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("b.bin")));

        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, false,
                                              QStringLiteral("rejected"));
        QCOMPARE(client.fileSends, 3);
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("c.bin")));
    }

    void aSpoilerRowTakesTheSpoilerPathAndAPlainRowDoesNot()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("secret.png"), tinyPng())));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("plain.png"), tinyPng())));
        auto *model = composer.attachments();
        QCOMPARE(model->rowCount(), 2);
        QVERIFY(model->data(model->index(0), AttachmentQueueModel::SpoilerAllowedRole).toBool());
        model->setSpoilerAt(0, true);
        QVERIFY(model->data(model->index(0), AttachmentQueueModel::SpoilerRole).toBool());

        composer.send();
        QCOMPARE(client.spoilerSends, 1);
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.lastFilename, QStringLiteral("secret.png"));
        QCOMPARE(client.lastMime, QStringLiteral("image/png"));
        QVERIFY(client.lastSpoilerThread.isEmpty());
        QVERIFY(!client.lastSpoilerPath.isEmpty());

        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {},
            true, QStringLiteral("txn-%1").arg(client.lastOpId));
        QCOMPARE(client.spoilerSends, 1);
        QCOMPARE(client.fileSends, 1);
    }

    void aSpoilerFileReplacedAfterReviewIsNotSentInstead()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = tinyPng();
        const QString path =
            writeFile(dir, QStringLiteral("secret.png"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *model = composer.attachments();
        model->setSpoilerAt(0, true);
        QVERIFY(model->entries().at(0).spoiler);

        QImage replacement(3, 2, QImage::Format_ARGB32);
        replacement.fill(Qt::green);
        QByteArray replacementBytes;
        QBuffer buffer(&replacementBytes);
        buffer.open(QIODevice::WriteOnly);
        QVERIFY(replacement.save(&buffer, "PNG"));
        QVERIFY(writeFile(dir, QStringLiteral("secret.png"), replacementBytes)
                == path);
        QVERIFY(replacementBytes != reviewed);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.spoilerSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void onlyMediaOnASupportingClientCanBeMarked()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.bin"), QByteArray(16, 'a'))));
        auto *model = composer.attachments();
        QVERIFY(!model->data(model->index(0), AttachmentQueueModel::SpoilerAllowedRole).toBool());
        model->setSpoilerAt(0, true);
        QVERIFY(!model->data(model->index(0), AttachmentQueueModel::SpoilerRole).toBool());

        client.spoilerSupport = false;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("pic.png"), tinyPng())));
        QVERIFY(!model->data(model->index(1), AttachmentQueueModel::SpoilerAllowedRole).toBool());
        model->setSpoilerAt(1, true);
        QVERIFY(!model->data(model->index(1), AttachmentQueueModel::SpoilerRole).toBool());

        composer.send();
        QCOMPARE(client.spoilerSends, 0);
        QCOMPARE(client.fileSends, 1);
    }

    void leavingTheRoomStillSendsWhatWasAlreadySent()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        for (const char *name : { "a.bin", "b.bin" })
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QString::fromLatin1(name), QByteArray(16, 'a'))));
        composer.send();
        QCOMPARE(client.fileSends, 1);

        composer.setRoomId(QStringLiteral("!other:example.org"));
        QCOMPARE(client.fileSends, 2);
    }

    void eachRoomKeepsItsOwnTrayWithItsSpoilers()
    {
        FakeClient client;
        MessageComposer composer;
        StagedImageStore staged;
        composer.attachments()->setStagedImages(&staged);
        composer.setClient(&client);
        const QString roomA = QStringLiteral("!a:example.org");
        const QString roomB = QStringLiteral("!b:example.org");
        composer.setRoomId(roomA);
        auto *model = composer.attachments();

        QVERIFY(model->addImageData(tinyPng(), QStringLiteral("image/png"), 1, 1)
                    .isEmpty());
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("shot.png"), tinyPng())));
        model->setSpoilerAt(0, true);
        QCOMPARE(model->rowCount(), 2);

        composer.setRoomId(roomB);
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(staged.count(), 1);
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("other.png"), tinyPng())));
        QCOMPARE(model->rowCount(), 1);

        composer.setRoomId(roomA);
        QCOMPARE(model->rowCount(), 2);
        QVERIFY(model->data(model->index(0), AttachmentQueueModel::SpoilerRole).toBool());
        QVERIFY(!model->data(model->index(1), AttachmentQueueModel::SpoilerRole).toBool());
        QCOMPARE(model->data(model->index(1), AttachmentQueueModel::FileNameRole)
                     .toString(), QStringLiteral("shot.png"));

        composer.send();
        QCOMPARE(client.spoilerSends, 1);
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, roomA, true, {},
            true, QStringLiteral("txn-%1").arg(client.lastOpId));
        QCOMPARE(client.fileSends, 1);
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, roomA, true, {},
            true, QStringLiteral("txn-%1").arg(client.lastOpId));
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(staged.count(), 0);

        composer.setRoomId(roomB);
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(model->data(model->index(0), AttachmentQueueModel::FileNameRole)
                     .toString(), QStringLiteral("other.png"));
    }

    void aFileChangedSinceAttachSendsTheReviewedBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed(64, 'a');
        const QString path = writeFile(dir, QStringLiteral("notes.bin"),
                                       reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *model = composer.attachments();

        QFile replaced(path);
        QVERIFY(replaced.open(QIODevice::WriteOnly));
        replaced.write(QByteArray(32, 'b'));
        replaced.close();

        // The reviewed snapshot is sent; the changed content never leaves.
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), reviewed);
        QCOMPARE(model->entries().first().state,
                 QStringLiteral("dispatching"));
    }

    void anUnchangedFileStillSendsAfterTheDriftCheck()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("notes.bin"),
                                       QByteArray(64, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), QByteArray(64, 'a'));
    }

    void anUploadFinishingWhileItsRoomIsAwayIsSettledThere()
    {
        for (const bool accepted : {true, false}) {
            FakeClient client;
            MessageComposer composer;
            composer.setClient(&client);
            const QString roomA = QStringLiteral("!a:example.org");
            composer.setRoomId(roomA);
            QTemporaryDir dir;
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QStringLiteral("a.bin"), QByteArray(16, 'a'))));
            composer.send();
            QCOMPARE(client.fileSends, 1);

            composer.setRoomId(QStringLiteral("!b:example.org"));
            Q_EMIT client.attachmentQueueFinished(client.lastOpId, roomA,
                                                  accepted, {}, accepted,
                                                  accepted ? QStringLiteral("txn-test") : QString());
            composer.setRoomId(roomA);
            QCOMPARE(composer.attachments()->rowCount(), accepted ? 0 : 1);
            if (!accepted)
                QCOMPARE(composer.attachments()->entries().first().state,
                         QStringLiteral("failed"));
        }
    }

    void anInlineThreadKeepsItsOwnTray()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!a:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("main.bin"), QByteArray(16, 'a'))));

        composer.setThreadTargetRootId(QStringLiteral("$root"));
        QCOMPARE(composer.attachments()->rowCount(), 0);
        composer.setThreadTargetRootId(QString());
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void leavingTheRoomFromAnInlineThreadKeepsTheTrayWithTheThread()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString roomA = QStringLiteral("!a:example.org");
        composer.setRoomId(roomA);
        composer.setThreadTargetRootId(QStringLiteral("$root"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("thread.bin"), QByteArray(16, 'a'))));

        composer.setRoomId(QString());
        composer.setRoomId(roomA);
        QCOMPARE(composer.attachments()->rowCount(), 0);
        composer.setThreadTargetRootId(QStringLiteral("$root"));
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void signingOutOrSwitchingAccountDropsEveryTray()
    {
        for (const bool viaLogout : {true, false}) {
            FakeClient client;
            MessageComposer composer;
            StagedImageStore staged;
            composer.attachments()->setStagedImages(&staged);
            composer.setClient(&client);
            composer.setRoomId(QStringLiteral("!a:example.org"));
            QVERIFY(composer.attachments()
                        ->addImageData(tinyPng(), QStringLiteral("image/png"), 1, 1)
                        .isEmpty());
            composer.setRoomId(QStringLiteral("!b:example.org"));
            QVERIFY(composer.attachments()
                        ->addImageData(tinyPng(), QStringLiteral("image/png"), 1, 1)
                        .isEmpty());
            QCOMPARE(staged.count(), 2);

            if (viaLogout)
                client.logout();
            else
                composer.discardAllAttachments();
            QCOMPARE(staged.count(), 0);
            composer.setRoomId(QStringLiteral("!a:example.org"));
            QCOMPARE(composer.attachments()->rowCount(), 0);
            composer.setRoomId(QStringLiteral("!b:example.org"));
            QCOMPARE(composer.attachments()->rowCount(), 0);
        }
    }

    void aTextSentWhileAPasteIsEncodedGoesOutAfterIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        PoolHold hold;
        QVERIFY(hold.held());

        composer.setText(QStringLiteral("look at this"));
        QVERIFY(pasteLargePicture(composer));
        composer.send();
        composer.setText(QStringLiteral("second"));
        composer.send();
        QCOMPARE(client.byteSends, 0);
        QCOMPARE(client.wire(room), QStringList());

        hold.release();
        QTRY_COMPARE(client.byteSends, 1);
        QCOMPARE(client.wire(room),
                 (QStringList{client.lastFilename, QStringLiteral("look at this"),
                              QStringLiteral("second")}));
        QCOMPARE(client.openPlaces(), 0);
    }

    // Firefox with glycin 2.2 offers a coloured PNG beside a gray JPEG.
    void aPastedBrowserPictureKeepsItsColour()
    {
        QImage picture(32, 32, QImage::Format_ARGB32);
        picture.fill(QColor(255, 0, 0));
        const auto encoded = [](const QImage &image, const char *as) {
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, as);
            return bytes;
        };
        auto *mime = new QMimeData;
        mime->setData(QStringLiteral("image/png"), encoded(picture, "PNG"));
        mime->setData(QStringLiteral("image/jpeg"),
                      encoded(picture.convertToFormat(QImage::Format_Grayscale8),
                              "JPG"));
        QGuiApplication::clipboard()->setMimeData(mime);

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QVERIFY(composer.pasteFromClipboard());
        QCOMPARE(composer.attachments()->rowCount(), 1);
        const QImage staged = QImage::fromData(
            composer.attachments()->entries().constFirst().data, "PNG");
        QCOMPARE(staged.size(), picture.size());
        QCOMPARE(staged.pixelColor(4, 4), QColor(255, 0, 0));
    }

    void enterOnAPictureStillBeingEncodedSendsIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        PoolHold hold;
        QVERIFY(hold.held());
        QVERIFY(pasteLargePicture(composer));
        QVERIFY(composer.canSend());
        composer.send();
        QVERIFY(!composer.canSend());
        composer.setText(QStringLiteral("after"));
        composer.send();

        hold.release();
        QTRY_COMPARE(client.byteSends, 1);
        QCOMPARE(client.wire(room),
                 (QStringList{client.lastFilename, QStringLiteral("after")}));
    }

    void aPasteSentBeforeLeavingTheRoomStillGoesToThatRoom()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        const QString other = QStringLiteral("!other:example.org");
        composer.setRoomId(room);
        PoolHold hold;
        QVERIFY(hold.held());
        QVERIFY(pasteLargePicture(composer));
        composer.setText(QStringLiteral("first"));
        composer.send();
        composer.setRoomId(other);
        composer.setText(QStringLiteral("elsewhere"));
        composer.send();
        QCOMPARE(client.wire(other), QStringList{QStringLiteral("elsewhere")});

        hold.release();
        QTRY_COMPARE(client.byteSends, 1);
        QCOMPARE(client.wire(room),
                 (QStringList{client.lastFilename, QStringLiteral("first")}));
        QCOMPARE(client.wire(other), QStringList{QStringLiteral("elsewhere")});
        QCOMPARE(composer.attachments()->rowCount(), 0);
        QCOMPARE(client.openPlaces(), 0);
    }

    void aPasteStillBeingEncodedWaitsInTheRoomItWasPastedIn()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        PoolHold hold;
        QVERIFY(hold.held());
        QVERIFY(pasteLargePicture(composer));
        composer.setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY(composer.pasteFromClipboard());

        hold.release();
        QTRY_COMPARE(composer.attachments()->rowCount(), 1);
        composer.setRoomId(room);
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(client.byteSends, 0);
        composer.send();
        QTRY_COMPARE(client.byteSends, 1);
        QCOMPARE(client.wire(room), QStringList{client.lastFilename});
    }

    void aDropBetweenTwoPastesKeepsTheClipboardsFile()
    {
        const auto reset = qScopeGuard([] {
            AttachmentQueueModel::setPortalRetrieveHook({});
        });
        QTemporaryDir dir;
        const auto exported = [&dir](const QString &name) {
            const QString path = dir.filePath(name);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly))
                file.write("x");
            return path;
        };
        QHash<QString, QString> answers{
            { QStringLiteral("clip"), exported(QStringLiteral("clip.bin")) },
            { QStringLiteral("drag"), exported(QStringLiteral("drag.bin")) } };
        AttachmentQueueModel::setPortalRetrieveHook(
            [&answers](const QString &key,
                       std::function<void(bool, const QStringList &)> done) {
                const QString path = answers.take(key);
                done(!path.isEmpty(), path.isEmpty() ? QStringList() : QStringList{ path });
            });
        const QUrl hostPath = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("not-in-the-sandbox/file.bin")));
        auto *mime = new QMimeData;
        mime->setUrls({ hostPath });
        mime->setData(QStringLiteral("application/vnd.portal.filetransfer"), "clip");
        QGuiApplication::clipboard()->setMimeData(mime);

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QVERIFY(composer.pasteFromClipboard());
        composer.addDroppedAttachments({ hostPath }, QStringLiteral("drag"));
        QCOMPARE(composer.attachments()->rowCount(), 2);

        composer.setRoomId(QStringLiteral("!other:example.org"));
        QVERIFY(composer.pasteFromClipboard());
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()->entries().constFirst().fileName,
                 QStringLiteral("clip.bin"));
    }

    void aPasteOfAnEndedSessionIsNeverSentAndGivesUpItsPlace()
    {
        FakeClient client;
        FakeClient next;
        next.userId = QStringLiteral("@next:example.org");
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        PoolHold hold;
        QVERIFY(hold.held());
        QVERIFY(pasteLargePicture(composer));
        composer.setText(QStringLiteral("typed"));
        composer.send();
        QCOMPARE(client.openPlaces(), 1);

        composer.setClient(&next);
        QCOMPARE(client.openPlaces(), 0);
        QCOMPARE(client.wire(room), QStringList{QStringLiteral("typed")});
        composer.setRoomId(QString());
        composer.setRoomId(room);
        hold.release();
        QTest::qWait(50);
        QCOMPARE(client.byteSends, 0);
        QCOMPARE(next.byteSends, 0);
        QCOMPARE(composer.attachments()->rowCount(), 0);
    }

    void laterMessagesStayBehindAFileThatIsStillBeingPrepared()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QString tag;
        composer.attachments()->setPosterRequestHook(
            [&tag](const QString &t, const QString &) { tag = t; });
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), kClip)));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.bin"), QByteArray(16, 'a'))));
        QVERIFY(!tag.isEmpty());

        composer.send();
        composer.setText(QStringLiteral("text"));
        composer.send();
        const QString voice =
            writeFile(dir, QStringLiteral("v.ogg"), QByteArray(16, 'v'));
        composer.sendVoiceMessage(voice, QStringLiteral("audio/ogg"), 900, {});
        QCOMPARE(client.wire(room), QStringList());

        composer.attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.fileSends, 0);
        const quint64 video = client.nextOp - 1;
        Q_EMIT client.attachmentQueueFinished(video, room, true, {}, true,
                                              QStringLiteral("txn"));
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("clip.mp4"), QStringLiteral("notes.bin"),
                              QStringLiteral("text"), QStringLiteral("voice")}));
        QCOMPARE(client.openPlaces(), 0);
    }

    void aSecondSendDoesNotRetargetARowAlreadySent()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QString tag;
        composer.attachments()->setPosterRequestHook(
            [&tag](const QString &t, const QString &) { tag = t; });
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), kClip)));
        composer.send();
        composer.beginReply(QStringLiteral("$target"), QStringLiteral("Bob"), {});
        composer.setText(QStringLiteral("a reply"));
        composer.send();
        composer.attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.lastReplyTo, QString());
    }

    void removingAPreparingFileLetsTheRestGo()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        composer.attachments()->setPosterRequestHook(
            [](const QString &, const QString &) {});
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), kClip)));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.bin"), QByteArray(16, 'a'))));
        composer.setText(QStringLiteral("text"));
        composer.send();
        QCOMPARE(client.wire(room), QStringList());

        composer.attachments()->removeAt(0);
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("notes.bin"), QStringLiteral("text")}));
        QCOMPARE(client.openPlaces(), 0);
    }

    void aRetriedRowNeverWaitsForOneSentAfterIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(16, 'a'))));
        composer.send();
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, false,
                                              QStringLiteral("rejected"));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("b.bin"), QByteArray(16, 'b'))));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("c.bin"), QByteArray(16, 'c'))));
        composer.send();
        composer.attachments()->retryAt(0);
        composer.send();
        while (client.openPlaces() > 0 || composer.attachments()->rowCount() > 0) {
            const quint64 before = client.lastOpId;
            Q_EMIT client.attachmentQueueFinished(before, room, true, {}, true,
                                                  QStringLiteral("txn"));
            if (client.lastOpId == before)
                break;
        }
        QCOMPARE(client.openPlaces(), 0);
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("a.bin"), QStringLiteral("b.bin"),
                              QStringLiteral("c.bin"), QStringLiteral("a.bin")}));
    }

    void aHeldTextKeepsItsPlaceAndUndoGivesItUp()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setUndoSendSeconds(10);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QTemporaryDir dir;

        composer.setText(QStringLiteral("held"));
        composer.send();
        client.put(room, QStringLiteral("sticker"));
        QCOMPARE(client.wire(room), QStringList());
        composer.undoPendingSend();
        QCOMPARE(client.wire(room), QStringList{QStringLiteral("sticker")});

        composer.setText(QStringLiteral("held again"));
        composer.send();
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(16, 'a'))));
        composer.send();
        QVERIFY(!composer.undoPending());
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("sticker"), QStringLiteral("held again"),
                              QStringLiteral("a.bin")}));
        QCOMPARE(client.openPlaces(), 0);
    }

    void aRecordingBeingFinalizedKeepsItsPlace()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QTemporaryDir dir;
        composer.reserveVoicePlace();
        composer.setText(QStringLiteral("after"));
        composer.send();
        QCOMPARE(client.wire(room), QStringList());
        composer.sendVoiceMessage(
            writeFile(dir, QStringLiteral("v.ogg"), QByteArray(16, 'v')),
            QStringLiteral("audio/ogg"), 900, {});
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("voice"), QStringLiteral("after")}));

        composer.beginReply(QStringLiteral("$target"), QStringLiteral("Bob"), {});
        composer.reserveVoicePlace();
        composer.setRoomId(QStringLiteral("!other:example.org"));
        composer.sendVoiceMessage(
            writeFile(dir, QStringLiteral("w.ogg"), QByteArray(16, 'w')),
            QStringLiteral("audio/ogg"), 900, {});
        QCOMPARE(client.lastVoiceRoom, room);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$target"));
        QCOMPARE(client.openPlaces(), 0);

        composer.reserveVoicePlace();
        QVERIFY(composer.voicePlaceReserved());
        composer.discardAllAttachments();
        QVERIFY(!composer.voicePlaceReserved());
        QCOMPARE(client.openPlaces(), 0);
    }

    // Every kind that can finish preparing after the user left its room.
    void whatWasSentStillGoesToItsRoomAfterLeavingIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QStringList tags;
        composer.attachments()->setPosterRequestHook(
            [&tags](const QString &t, const QString &) { tags << t; });
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), kClip)));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("song.mp3"),
                      QByteArray("ID3\x03\x00\x00\x00", 7) + QByteArray(16, 'a'))));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("secret.png"), tinyPng())));
        composer.attachments()->setSpoilerAt(2, true);
        composer.setText(QStringLiteral("text"));
        composer.send();
        composer.setRoomId(QStringLiteral("!other:example.org"));
        QCOMPARE(client.wire(room), QStringList());

        QCOMPARE(tags.size(), 2);
        composer.attachments()->applyPoster(tags.at(1), {}, {}, {}, 1000);
        QCOMPARE(client.wire(room), QStringList());
        composer.attachments()->applyPoster(tags.at(0), {}, {}, {}, 1000);
        QCOMPARE(client.wire(room),
                 (QStringList{QStringLiteral("clip.mp4"), QStringLiteral("song.mp3"),
                              QStringLiteral("secret.png"), QStringLiteral("text")}));
        QCOMPARE(client.wire(QStringLiteral("!other:example.org")), QStringList());
        QCOMPARE(client.openPlaces(), 0);
    }

    void aSendRefusedAfterLeavingKeepsItsRowForRetry()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QString tag;
        composer.attachments()->setPosterRequestHook(
            [&tag](const QString &t, const QString &) { tag = t; });
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), kClip)));
        composer.send();
        composer.setRoomId(QStringLiteral("!other:example.org"));
        client.rejectSends = true;
        composer.attachments()->applyPoster(tag, {}, {}, {}, 1000);
        QCOMPARE(client.openPlaces(), 0);

        composer.setRoomId(room);
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()->entries().first().state,
                 QStringLiteral("failed"));
        client.rejectSends = false;
        composer.attachments()->retryAt(0);
        composer.send();
        QCOMPARE(client.wire(room), QStringList{QStringLiteral("clip.mp4")});
    }

    void destroyingAComposerReleasesAllOpenPlaces()
    {
        FakeClient client;
        const QString roomA = QStringLiteral("!roomA:example.org");
        const QString roomB = QStringLiteral("!roomB:example.org");
        QTemporaryDir dir;
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.attachments()->setPosterRequestHook(
                [](const QString &, const QString &) {});
            composer.setRoomId(roomA);
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QStringLiteral("parked.mp4"), kClip)));
            composer.send();

            // Leave roomA so parked.mp4 stays parked with an open place.
            composer.setRoomId(roomB);
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QStringLiteral("open.mp4"), kClip)));
            composer.send();
            composer.reserveVoicePlace();
            QCOMPARE(client.openPlaces(), 3);
        }
        QCOMPARE(client.openPlaces(), 0);
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(roomB);
            composer.setUndoSendSeconds(5);
            composer.setText(QStringLiteral("held"));
            composer.send();
            QVERIFY(composer.undoPending());
            QCOMPARE(client.openPlaces(), 1);
        }
        QCOMPARE(client.openPlaces(), 0);
        client.sendTextMessage(roomA, QStringLiteral("after-a"));
        client.sendTextMessage(roomB, QStringLiteral("after-b"));
        QCOMPARE(client.wire(roomA), QStringList{QStringLiteral("after-a")});
        QCOMPARE(client.wire(roomB), QStringList{QStringLiteral("after-b")});
    }

    void restoredRowsRestartTheirJobsBeforeTheTrayIsPumped()
    {
        FakeClient client;
        QTemporaryDir dir;
        AttachmentQueueModel tray;
        tray.setClient(&client);
        int asked = 0;
        tray.setPosterRequestHook(
            [&asked](const QString &, const QString &) { ++asked; });
        QCOMPARE(tray.addFile(QUrl::fromLocalFile(
                     writeFile(dir, QStringLiteral("clip.mp4"), kClip))),
                 QString());
        QCOMPARE(asked, 1);
        const auto parked = tray.takeAll();
        int askedWhenPumped = 0;
        connect(&tray, &AttachmentQueueModel::countChanged, this,
                [&] { askedWhenPumped = asked; });
        tray.restoreEntries(parked);
        QCOMPARE(askedWhenPumped, 2);
        QCOMPARE(asked, 2);
        tray.disconnect(this);
    }

    void anInlineThreadPasteNeverCrossesIntoTheMainRoomOrAnotherThread()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        const QString threadA = QStringLiteral("$threadA");
        const QString threadB = QStringLiteral("$threadB");
        composer.setRoomId(room);
        composer.setThreadTargetRootId(threadA);

        {
            PoolHold hold;
            QVERIFY(hold.held());
            QVERIFY(pasteLargePicture(composer));
            QVERIFY(composer.canSend());

            // Switching to the main room must not claim or show threadA's unsent paste.
            composer.setThreadTargetRootId(QString());
            QVERIFY(!composer.canSend());
            composer.setText(QStringLiteral("main-only"));
            composer.send();
            composer.setThreadTargetRootId(threadB);
            QVERIFY(!composer.canSend());

            hold.release();
            QThreadPool::globalInstance()->waitForDone();
            QCoreApplication::processEvents();
            QCOMPARE(client.byteSends, 0);
            QCOMPARE(composer.attachments()->rowCount(), 0);
            QCOMPARE(client.wire(room), QStringList{QStringLiteral("main-only")});
            QCOMPARE(client.openPlaces(), 0);
        }

        // The unsent one waits with threadA.
        composer.setThreadTargetRootId(threadA);
        QCOMPARE(composer.attachments()->rowCount(), 1);
        composer.attachments()->removeAt(0);

        // A sent paste from threadA must stay parked with threadA after leaving it.
        PoolHold hold;
        QVERIFY(hold.held());
        QVERIFY(pasteLargePicture(composer));
        composer.send();
        composer.setThreadTargetRootId(QString());

        hold.release();
        QTRY_COMPARE(client.byteSends, 1);
        QCOMPARE(client.wire(room, threadA), QStringList{client.lastFilename});
        QCOMPARE(client.wire(room), QStringList{QStringLiteral("main-only")});
        QCOMPARE(composer.attachments()->rowCount(), 0);
        QCOMPARE(client.openPlaces(), 0);
    }
};

int main(int argc, char **argv)
{
    // Pasting needs a clipboard, never the desktop's.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    AttachmentOrderTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "AttachmentOrderTest.moc"
