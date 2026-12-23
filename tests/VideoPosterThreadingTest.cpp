
#include "media/VideoPosterExtractor.h"
#include "media/EmbeddedCoverArt.h"
#include "media/ShutdownThreadJoin.h"

#include "app/WorkPermits.h"

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDataStream>
#include <QFile>
#include <QImage>
#include <QMutex>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QPointer>

#include <atomic>
#include <memory>

namespace {

QtMessageHandler g_previousHandler = nullptr;
QStringList g_messages;
QMutex g_messagesMutex;

void captureMessages(QtMsgType type, const QMessageLogContext &context,
                     const QString &message)
{
    {
        QMutexLocker locker(&g_messagesMutex);
        g_messages.append(message);
    }
    if (g_previousHandler)
        g_previousHandler(type, context, message);
}

QStringList capturedMessages()
{
    QMutexLocker locker(&g_messagesMutex);
    return g_messages;
}

QByteArray be32Bytes(quint32 v)
{
    QByteArray b(4, '\0');
    b[0] = char((v >> 24) & 0xFF);
    b[1] = char((v >> 16) & 0xFF);
    b[2] = char((v >> 8) & 0xFF);
    b[3] = char(v & 0xFF);
    return b;
}

QByteArray be64Bytes(quint64 v)
{
    return be32Bytes(quint32(v >> 32)) + be32Bytes(quint32(v & 0xFFFFFFFFu));
}

QByteArray le32Bytes(quint32 v)
{
    QByteArray b(4, '\0');
    b[0] = char(v & 0xFF);
    b[1] = char((v >> 8) & 0xFF);
    b[2] = char((v >> 16) & 0xFF);
    b[3] = char((v >> 24) & 0xFF);
    return b;
}

QByteArray synchsafe32Bytes(quint32 v)
{
    QByteArray b(4, '\0');
    b[0] = char((v >> 21) & 0x7F);
    b[1] = char((v >> 14) & 0x7F);
    b[2] = char((v >> 7) & 0x7F);
    b[3] = char(v & 0x7F);
    return b;
}

QByteArray makeColorPng(const QColor &color, int w = 24, int h = 16)
{
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(color);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

QByteArray mp4Box(const char type[4], const QByteArray &payload)
{
    return be32Bytes(quint32(8 + payload.size())) + QByteArray(type, 4) + payload;
}

QByteArray mp4Box64(const char type[4], const QByteArray &payload)
{
    return be32Bytes(1) + QByteArray(type, 4)
        + be64Bytes(quint64(16 + payload.size())) + payload;
}

QByteArray makeMp4WithCover(const QByteArray &imgBytes,
                            bool quicktimeMeta = false,
                            bool mdatBeforeMoov = false,
                            bool use64BitMdat = false)
{
    const QByteArray ftyp = mp4Box("ftyp", QByteArrayLiteral("isom\x00\x00\x02\x00isommp41"));
    const QByteArray dataPayload = be32Bytes(14) + be32Bytes(0) + imgBytes;
    const QByteArray covr = mp4Box("covr", mp4Box("data", dataPayload));
    const QByteArray ilst = mp4Box("ilst", covr);
    const QByteArray metaPayload = quicktimeMeta ? ilst : (QByteArray(4, '\0') + ilst);
    const QByteArray moov = mp4Box("moov", mp4Box("udta", mp4Box("meta", metaPayload)));
    const QByteArray mdatPayload(64, '\xAA');
    const QByteArray mdat = use64BitMdat ? mp4Box64("mdat", mdatPayload)
                                         : mp4Box("mdat", mdatPayload);
    return mdatBeforeMoov ? (ftyp + mdat + moov) : (ftyp + moov + mdat);
}

QByteArray makeId3ApicFrame(const QByteArray &imgBytes, const QByteArray &mime,
                            unsigned char picType, bool v24)
{
    QByteArray body;
    body.append('\x03'); // UTF-8
    body.append(mime);
    body.append('\0');
    body.append(char(picType));
    body.append("cover");
    body.append('\0');
    body.append(imgBytes);
    const QByteArray sizeBytes = v24 ? synchsafe32Bytes(quint32(body.size()))
                                     : be32Bytes(quint32(body.size()));
    return QByteArrayLiteral("APIC") + sizeBytes + QByteArray(2, '\0') + body;
}

QByteArray makeMp3WithFrames(const QByteArray &frames, bool v24)
{
    QByteArray tag;
    tag.append("ID3");
    tag.append(char(v24 ? 4 : 3));
    tag.append('\0');
    tag.append('\0');
    tag.append(synchsafe32Bytes(quint32(frames.size())));
    tag.append(frames);
    tag.append(QByteArray(32, '\xFF'));
    return tag;
}

QByteArray makeFlacPicturePayload(const QByteArray &imgBytes,
                                  const QByteArray &mime, quint32 picType)
{
    QByteArray p;
    p.append(be32Bytes(picType));
    p.append(be32Bytes(quint32(mime.size())));
    p.append(mime);
    p.append(be32Bytes(0)); // description
    p.append(be32Bytes(0)); // width
    p.append(be32Bytes(0)); // height
    p.append(be32Bytes(0)); // depth
    p.append(be32Bytes(0)); // colors
    p.append(be32Bytes(quint32(imgBytes.size())));
    p.append(imgBytes);
    return p;
}

QByteArray makeFlacWithPicture(const QByteArray &imgBytes,
                               const QByteArray &mime, quint32 picType)
{
    const QByteArray pic = makeFlacPicturePayload(imgBytes, mime, picType);
    const quint32 len = quint32(pic.size());
    QByteArray out("fLaC", 4);
    out.append(char(0x80 | 6)); // isLast + PICTURE (6)
    out.append(char((len >> 16) & 0xFF));
    out.append(char((len >> 8) & 0xFF));
    out.append(char(len & 0xFF));
    out.append(pic);
    return out;
}

QByteArray makeOggPage(quint32 serial, quint32 seq, unsigned char headerType,
                       const QList<QByteArray> &segments)
{
    QByteArray page;
    page.append("OggS");
    page.append('\0');
    page.append(char(headerType));
    page.append(QByteArray(8, '\0')); // granule
    page.append(le32Bytes(serial));
    page.append(le32Bytes(seq));
    page.append(QByteArray(4, '\0')); // crc
    page.append(char(segments.size()));
    for (const QByteArray &seg : segments)
        page.append(char(seg.size()));
    for (const QByteArray &seg : segments)
        page.append(seg);
    return page;
}

QByteArray makeOggOpusWithPicture(const QByteArray &imgBytes,
                                  const QByteArray &mime, quint32 picType,
                                  bool multiPage)
{
    const QByteArray idPacket = QByteArrayLiteral("OpusHead")
        + QByteArray(11, '\0');
    const QByteArray commentField = QByteArrayLiteral("METADATA_BLOCK_PICTURE=")
        + makeFlacPicturePayload(imgBytes, mime, picType).toBase64();
    const QByteArray vendor = multiPage ? QByteArray(260, 'v') : QByteArrayLiteral("test");
    QByteArray commentPacket;
    commentPacket.append("OpusTags");
    commentPacket.append(le32Bytes(quint32(vendor.size())));
    commentPacket.append(vendor);
    commentPacket.append(le32Bytes(1));
    commentPacket.append(le32Bytes(quint32(commentField.size())));
    commentPacket.append(commentField);

    QByteArray out = makeOggPage(42, 0, 0x02, { idPacket });
    if (!multiPage && commentPacket.size() < 255) {
        out.append(makeOggPage(42, 1, 0x00, { commentPacket }));
        return out;
    }
    // Split commentPacket across 255-byte segments over two pages.
    QList<QByteArray> allSegs;
    qsizetype off = 0;
    while (off + 255 <= commentPacket.size()) {
        allSegs.append(commentPacket.mid(off, 255));
        off += 255;
    }
    allSegs.append(commentPacket.mid(off)); // < 255 terminates packet
    const int split = qMax(1, allSegs.size() / 2);
    out.append(makeOggPage(42, 1, 0x00, allSegs.mid(0, split)));
    out.append(makeOggPage(42, 2, 0x01, allSegs.mid(split)));
    return out;
}

QByteArray ebmlVintSize(quint64 size)
{
    if (size < 0x7F)
        return QByteArray(1, char(0x80 | size));
    if (size < 0x3FFF) {
        QByteArray b(2, '\0');
        b[0] = char(0x40 | ((size >> 8) & 0x3F));
        b[1] = char(size & 0xFF);
        return b;
    }
    QByteArray b(4, '\0');
    b[0] = char(0x10 | ((size >> 24) & 0x0F));
    b[1] = char((size >> 16) & 0xFF);
    b[2] = char((size >> 8) & 0xFF);
    b[3] = char(size & 0xFF);
    return b;
}

QByteArray ebmlElem(const QByteArray &idBytes, const QByteArray &payload)
{
    return idBytes + ebmlVintSize(quint64(payload.size())) + payload;
}

QByteArray makeMatroskaAttachedFile(const QByteArray &name,
                                    const QByteArray &mime,
                                    const QByteArray &data)
{
    QByteArray body;
    body.append(ebmlElem(QByteArray::fromHex("466e"), name));
    body.append(ebmlElem(QByteArray::fromHex("4660"), mime));
    body.append(ebmlElem(QByteArray::fromHex("465c"), data));
    return ebmlElem(QByteArray::fromHex("61a7"), body);
}

QByteArray makeMatroskaWithAttachments(const QByteArray &attachedFiles,
                                       bool viaSeekHead)
{
    const QByteArray ebmlHeader = ebmlElem(
        QByteArray::fromHex("1a45dfa3"),
        ebmlElem(QByteArray::fromHex("4282"), QByteArrayLiteral("matroska")));
    const QByteArray attachments =
        ebmlElem(QByteArray::fromHex("1941a469"), attachedFiles);
    QByteArray segBody;
    if (viaSeekHead) {
        const QByteArray cluster =
            ebmlElem(QByteArray::fromHex("1f43b675"), QByteArray(40, '\x55'));
        // Build a fixed-size SeekHead pointing past cluster to attachments.
        auto buildSeekHead = [](quint32 pos) {
            const QByteArray seek = ebmlElem(
                QByteArray::fromHex("4dbb"),
                ebmlElem(QByteArray::fromHex("53ab"), QByteArray::fromHex("1941a469"))
                    + ebmlElem(QByteArray::fromHex("53ac"), be32Bytes(pos)));
            return ebmlElem(QByteArray::fromHex("114d9b74"), seek);
        };
        const QByteArray probe = buildSeekHead(0);
        const quint32 attOffset = quint32(probe.size() + cluster.size());
        segBody = buildSeekHead(attOffset) + cluster + attachments;
    } else {
        segBody = attachments;
    }
    return ebmlHeader + ebmlElem(QByteArray::fromHex("18538067"), segBody);
}

QImage extractFromBytes(const QByteArray &bytes, int maxEdge = 640)
{
    QBuffer buf;
    buf.setData(bytes);
    buf.open(QIODevice::ReadOnly);
    return lightning::coverart::extractImage(buf, maxEdge);
}

}

class VideoPosterThreadingTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aBlockedMediaWorkerJoinReturnsAtItsBudgetAndDeletesAfterFinish()
    {
        class SlowWorker final : public QThread {
            void run() override { QThread::msleep(350); }
        };
        auto *worker = new SlowWorker;
        QPointer<QThread> guard(worker);
        worker->start();
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!lightning::media::quitAndJoinWorkerForShutdown(worker, 40));
        QVERIFY2(timer.elapsed() < 250,
                 "a blocked worker held the calling thread past its budget");
        QTRY_VERIFY_WITH_TIMEOUT(guard.isNull(), 1500);
    }

    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_path = m_dir.filePath(QStringLiteral("not-really-a-video.mp4"));
        QFile file(m_path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(QByteArray(4096, '\x01')), 4096);
        file.close();
        g_previousHandler = qInstallMessageHandler(captureMessages);
    }

    void cleanupTestCase() { qInstallMessageHandler(g_previousHandler); }

    // MUST run first: it is only honest while the Qt Multimedia backend is
    // still cold in this process. Once any extraction has run, the ~931 ms
    // initialization is paid and even the unfixed code returns quickly.
    void requestPosterDoesNotBlockTheCallingThread()
    {
        VideoPosterExtractor extractor;
        QElapsedTimer timer;
        timer.start();
        extractor.requestPoster(QStringLiteral("cold-start"), m_path);
        const qint64 blockedMs = timer.elapsed();
        QVERIFY2(blockedMs < 250,
                 qPrintable(QStringLiteral("requestPoster() blocked the "
                                           "calling thread for %1 ms")
                                .arg(blockedMs)));
        QSignalSpy spy(&extractor, &VideoPosterExtractor::posterReady);
        QVERIFY(spy.wait(15000));
    }

    void anAudioFileReportsItsLengthWithNoPoster()
    {
        const QString wav = writeSilentWav(
            m_dir.filePath(QStringLiteral("tone.wav")), 3000);
        QVERIFY(!wav.isEmpty());

        VideoPosterExtractor extractor;
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);
        extractor.requestPoster(QStringLiteral("audio"), wav);
        QVERIFY2(ready.wait(20000), "the extractor never answered for a WAV");

        const QList<QVariant> args = ready.takeFirst();
        QVERIFY2(args.at(1).toByteArray().isEmpty(),
                 "a WAV somehow produced a poster; this case no longer tests "
                 "the empty-poster branch");
        const qint64 duration = args.at(4).toLongLong();
        QVERIFY2(duration > 0,
                 qPrintable(QStringLiteral(
                     "an audio file reported duration %1: the empty-poster "
                     "branch is discarding the value it was given, which is "
                     "what makes an attached song send as 0:00")
                     .arg(duration)));
        QVERIFY2(duration > 2500 && duration < 3500,
                 qPrintable(QStringLiteral("expected ~3000 ms, got %1")
                                .arg(duration)));
    }

    void posterReadyArrivesOnTheCallersThread()
    {
        VideoPosterExtractor extractor;
        std::atomic<QThread *> deliveredOn{nullptr};
        std::atomic<bool> jpegEmpty{false};
        connect(&extractor, &VideoPosterExtractor::posterReady, this,
                [&](const QString &, const QByteArray &jpeg, const QSize &,
                    const QSize &, qint64) {
                    deliveredOn = QThread::currentThread();
                    jpegEmpty = jpeg.isEmpty();
                });
        QSignalSpy spy(&extractor, &VideoPosterExtractor::posterReady);
        extractor.requestPoster(QStringLiteral("delivery"), m_path);
        QVERIFY(spy.wait(15000));
        QCOMPARE(deliveredOn.load(), QThread::currentThread());
        QVERIFY(jpegEmpty.load());
    }

    void queuedRequestsAreServedInOrder()
    {
        VideoPosterExtractor extractor;
        QSignalSpy spy(&extractor, &VideoPosterExtractor::posterReady);
        extractor.requestPoster(QStringLiteral("first"), m_path);
        extractor.requestPoster(QStringLiteral("second"), m_path);
        extractor.requestPoster(QStringLiteral("first"), m_path);
        while (spy.count() < 2 && spy.wait(15000)) { }
        QCOMPARE(spy.count(), 2);
        QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("first"));
        QCOMPARE(spy.at(1).at(0).toString(), QStringLiteral("second"));
    }

    void cancellingJobsLetsTheNextOneStartAtOnce()
    {
        VideoPosterWorker worker;
        QSignalSpy ready(&worker, &VideoPosterWorker::posterReady);
        worker.enqueue(QStringLiteral("a"), m_path);
        worker.enqueue(QStringLiteral("b"), m_path);
        worker.enqueue(QStringLiteral("c"), m_path);
        QCOMPARE(worker.activeTagForTest(), QStringLiteral("a"));
        QCOMPARE(worker.queuedCountForTest(), 2);

        worker.cancel(QStringLiteral("b"));
        QCOMPARE(worker.activeTagForTest(), QStringLiteral("a"));
        QCOMPARE(worker.queuedCountForTest(), 1);
        worker.cancel(QStringLiteral("a"));
        QCOMPARE(worker.activeTagForTest(), QStringLiteral("c"));
        QCOMPARE(worker.queuedCountForTest(), 0);
        worker.cancel(QStringLiteral("gone"));
        QCOMPARE(worker.activeTagForTest(), QStringLiteral("c"));

        QVERIFY(ready.count() > 0 || ready.wait(15000));
        QTest::qWait(100);
        QCOMPARE(ready.count(), 1);
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("c"));
    }

    void aCancelledQueuedRequestIsNeverAnswered()
    {
        VideoPosterExtractor extractor;
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);
        extractor.requestPoster(QStringLiteral("first"), m_path);
        extractor.requestPoster(QStringLiteral("dropped"), m_path);
        extractor.requestPoster(QStringLiteral("last"), m_path);
        extractor.cancel(QStringLiteral("dropped"));
        while (ready.count() < 2 && ready.wait(15000)) { }
        QTest::qWait(100);
        QCOMPARE(ready.count(), 2);
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("first"));
        QCOMPARE(ready.at(1).at(0).toString(), QStringLiteral("last"));
    }


    void saturatedPermitsHoldPosterWorkUntilAGrant()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        VideoPosterExtractor extractor;
        extractor.setWorkPermits(permits);
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);

        extractor.requestPoster(QStringLiteral("held"), m_path);
        QTest::qWait(100);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(permits->optionalQueued(), 1);
        QCOMPARE(permits->optionalActive(), 0);

        permits->setOptionalLimit(1);
        QVERIFY2(ready.wait(15000), "the granted poster never ran");
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("held"));
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(permits->optionalActive(), 0);
    }

    void promotingAQueuedPosterDoesNotResumeOtherOptionalWork()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        VideoPosterExtractor extractor;
        extractor.setWorkPermits(permits);
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);

        extractor.requestPoster(QStringLiteral("optional"), m_path);
        extractor.requestPoster(QStringLiteral("send"), m_path);
        QCOMPARE(permits->optionalQueued(), 2);
        extractor.prioritize(QStringLiteral("send"));
        QCOMPARE(permits->optionalQueued(), 1);
        QVERIFY2(ready.wait(15000), "the promoted poster never ran");
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("send"));
        QCOMPARE(permits->interactiveActive(), 0);
        QCOMPARE(permits->optionalQueued(), 1);
    }

    void cancellingAQueuedPosterNeverStartsIt()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        VideoPosterExtractor extractor;
        extractor.setWorkPermits(permits);
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);

        extractor.requestPoster(QStringLiteral("kept"), m_path);
        extractor.requestPoster(QStringLiteral("dropped"), m_path);
        QTest::qWait(100);
        QCOMPARE(permits->optionalQueued(), 2);

        extractor.cancel(QStringLiteral("dropped"));
        QCOMPARE(permits->optionalQueued(), 1);
        permits->setOptionalLimit(1);
        QVERIFY2(ready.wait(15000), "the kept poster never ran");
        QTest::qWait(100);
        QCOMPARE(ready.count(), 1);
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("kept"));
        QCOMPARE(permits->optionalActive(), 0);
    }

    void failedPreparationReleasesItsPermitAndTheNextRequestRuns()
    {
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(1);
        std::unique_ptr<lightning::WorkPermits::Permit> held;
        permits->request(false, [&](lightning::WorkPermits::Permit permit) {
            held = std::make_unique<lightning::WorkPermits::Permit>(
                std::move(permit));
        });
        VideoPosterExtractor extractor;
        extractor.setWorkPermits(permits);
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);

        extractor.requestPoster(
            QStringLiteral("failed"),
            m_dir.filePath(QStringLiteral("missing.mp4")));
        QCOMPARE(permits->optionalQueued(), 1);
        QCOMPARE(permits->optionalActive(), 1);

        held.reset();
        QVERIFY2(ready.wait(15000), "the failed extraction never answered");
        QCOMPARE(ready.count(), 1);
        QCOMPARE(ready.at(0).at(0).toString(), QStringLiteral("failed"));
        QVERIFY(ready.at(0).at(1).toByteArray().isEmpty());
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);

        extractor.requestPoster(QStringLiteral("after"), m_path);
        QCOMPARE(permits->optionalActive(), 1);
        QVERIFY2(ready.wait(15000), "a later optional poster was not admitted");
        QCOMPARE(ready.count(), 2);
        QCOMPARE(ready.at(1).at(0).toString(), QStringLiteral("after"));
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
    }

    void workerStartsItsWatchdogWithoutACrossThreadWarning()
    {
        for (const QString &message : capturedMessages()) {
            QVERIFY2(!message.contains(QStringLiteral("another thread")),
                     qPrintable(QStringLiteral("cross-thread Qt warning: %1")
                                    .arg(message)));
        }
    }

    void embeddedCoverArtExtractsAllFiveContainers()
    {
        const QByteArray red = makeColorPng(QColor(220, 20, 20), 24, 16);
        const QByteArray green = makeColorPng(QColor(20, 200, 30), 20, 20);
        const QByteArray blue = makeColorPng(QColor(20, 40, 220), 32, 24);

        // MP4 (FullBox meta, 64-bit mdat before moov) and QuickTime MOV meta.
        {
            const QImage mp4 = extractFromBytes(makeMp4WithCover(red, false, true, true));
            QCOMPARE(mp4.size(), QSize(24, 16));
            QVERIFY(qRed(mp4.pixel(12, 8)) > 180);

            const QImage mov = extractFromBytes(makeMp4WithCover(green, true, false, false));
            QCOMPARE(mov.size(), QSize(20, 20));
            QVERIFY(qGreen(mov.pixel(10, 10)) > 160);
        }

        // MP3: ID3v2.3 (front cover prioritized over back cover) and ID3v2.4.
        {
            const QByteArray v23 = makeMp3WithFrames(
                makeId3ApicFrame(red, "image/png", 4, false)
                    + makeId3ApicFrame(blue, "image/png", 3, false),
                false);
            const QImage img23 = extractFromBytes(v23);
            QCOMPARE(img23.size(), QSize(32, 24));
            QVERIFY(qBlue(img23.pixel(16, 12)) > 180);

            const QByteArray v24 = makeMp3WithFrames(
                makeId3ApicFrame(green, "image/png", 3, true), true);
            const QImage img24 = extractFromBytes(v24);
            QCOMPARE(img24.size(), QSize(20, 20));
            QVERIFY(qGreen(img24.pixel(10, 10)) > 160);
        }

        // FLAC PICTURE block.
        {
            const QImage flac = extractFromBytes(makeFlacWithPicture(red, "image/png", 3));
            QCOMPARE(flac.size(), QSize(24, 16));
            QVERIFY(qRed(flac.pixel(12, 8)) > 180);
        }

        // Ogg/Opus multi-page METADATA_BLOCK_PICTURE.
        {
            const QImage opus = extractFromBytes(
                makeOggOpusWithPicture(blue, "image/png", 3, true));
            QCOMPARE(opus.size(), QSize(32, 24));
            QVERIFY(qBlue(opus.pixel(16, 12)) > 180);
        }

        // Matroska: skips attached font, picks cover.png both direct and via SeekHead.
        {
            const QByteArray files =
                makeMatroskaAttachedFile("font.ttf", "application/x-truetype-font",
                                         QByteArray(32, '\x00'))
                + makeMatroskaAttachedFile("cover.png", "image/png", green);
            const QImage direct = extractFromBytes(
                makeMatroskaWithAttachments(files, false));
            QCOMPARE(direct.size(), QSize(20, 20));
            QVERIFY(qGreen(direct.pixel(10, 10)) > 160);

            const QImage sought = extractFromBytes(
                makeMatroskaWithAttachments(files, true));
            QCOMPARE(sought.size(), QSize(20, 20));
            QVERIFY(qGreen(sought.pixel(10, 10)) > 160);
        }
    }

    void embeddedCoverArtRejectsHostileTruncatedOversizedHugeAndSvg()
    {
        const QByteArray svg = QByteArrayLiteral(
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\">"
            "<rect width=\"16\" height=\"16\" fill=\"red\"/></svg>");

        // SVG cover must be refused across every container even when disguised as PNG.
        QVERIFY(extractFromBytes(makeMp4WithCover(svg)).isNull());
        QVERIFY(extractFromBytes(makeMp3WithFrames(
            makeId3ApicFrame(svg, "image/svg+xml", 3, false), false)).isNull());
        QVERIFY(extractFromBytes(makeMp3WithFrames(
            makeId3ApicFrame(svg, "image/png", 3, false), false)).isNull());
        QVERIFY(extractFromBytes(makeFlacWithPicture(svg, "image/png", 3)).isNull());
        QVERIFY(extractFromBytes(makeOggOpusWithPicture(svg, "image/png", 3, true)).isNull());
        QVERIFY(extractFromBytes(makeMatroskaWithAttachments(
            makeMatroskaAttachedFile("cover.png", "image/png", svg), false)).isNull());

        // Truncated containers.
        const QByteArray goodMp4 = makeMp4WithCover(makeColorPng(Qt::red));
        for (int cut : { 4, 12, int(goodMp4.size() / 2), int(goodMp4.size() - 5) })
            QVERIFY(extractFromBytes(goodMp4.left(cut)).isNull());
        const QByteArray goodMp3 = makeMp3WithFrames(
            makeId3ApicFrame(makeColorPng(Qt::red), "image/png", 3, false), false);
        QVERIFY(extractFromBytes(goodMp3.left(goodMp3.size() / 2)).isNull());
        const QByteArray goodFlac = makeFlacWithPicture(makeColorPng(Qt::red), "image/png", 3);
        QVERIFY(extractFromBytes(goodFlac.left(goodFlac.size() - 8)).isNull());
        const QByteArray goodOgg = makeOggOpusWithPicture(makeColorPng(Qt::red), "image/png", 3, true);
        QVERIFY(extractFromBytes(goodOgg.left(goodOgg.size() / 2)).isNull());
        const QByteArray goodMkv = makeMatroskaWithAttachments(
            makeMatroskaAttachedFile("cover.png", "image/png", makeColorPng(Qt::red)), false);
        QVERIFY(extractFromBytes(goodMkv.left(goodMkv.size() - 10)).isNull());

        // Oversized and huge declared lengths (must never overflow or over-allocate).
        {
            // MP4 64-bit box declaring 0xFFFFFFFFFFFFFFFF.
            const QByteArray hugeMp4 =
                mp4Box("ftyp", QByteArrayLiteral("isom\x00\x00\x02\x00isom"))
                + be32Bytes(1) + QByteArrayLiteral("moov")
                + be64Bytes(quint64(0xFFFFFFFFFFFFFFFFULL))
                + QByteArray(16, '\0');
            QVERIFY(extractFromBytes(hugeMp4).isNull());

            // MP4 32-bit oversized box exceeding file size.
            const QByteArray oversizedMp4 =
                mp4Box("ftyp", QByteArrayLiteral("isom\x00\x00\x02\x00isom"))
                + be32Bytes(0x7FFFFFFFu) + QByteArrayLiteral("moov")
                + QByteArray(16, '\0');
            QVERIFY(extractFromBytes(oversizedMp4).isNull());

            // ID3v2 huge declared tag size (> file size).
            const QByteArray hugeId3 = QByteArrayLiteral("ID3\x03\x00\x00")
                + synchsafe32Bytes(0x0FFFFFFFu) + QByteArray(32, '\0');
            QVERIFY(extractFromBytes(hugeId3).isNull());

            // FLAC PICTURE block with huge declared dataLen (0xFFFFFFFF).
            QByteArray badFlacPic = makeFlacPicturePayload(QByteArray(8, 'x'), "image/png", 3);
            badFlacPic.replace(badFlacPic.size() - 12, 4, be32Bytes(0xFFFFFFFFu));
            QByteArray badFlac("fLaC", 4);
            badFlac.append(char(0x80 | 6));
            badFlac.append('\0');
            badFlac.append('\0');
            badFlac.append(char(badFlacPic.size()));
            badFlac.append(badFlacPic);
            QVERIFY(extractFromBytes(badFlac).isNull());

            // Ogg comment with huge declared length (0xFFFFFFFF).
            QByteArray badComment;
            badComment.append("OpusTags");
            badComment.append(le32Bytes(0));
            badComment.append(le32Bytes(1));
            badComment.append(le32Bytes(0xFFFFFFFFu));
            const QByteArray badOgg =
                makeOggPage(1, 0, 0x02, { QByteArrayLiteral("OpusHead") + QByteArray(11, '\0') })
                + makeOggPage(1, 1, 0x00, { badComment });
            QVERIFY(extractFromBytes(badOgg).isNull());

            // Matroska huge 8-byte VINT size on FileData.
            const QByteArray hugeMkv =
                ebmlElem(QByteArray::fromHex("1a45dfa3"),
                         ebmlElem(QByteArray::fromHex("4282"), "matroska"))
                + ebmlElem(QByteArray::fromHex("18538067"),
                           ebmlElem(QByteArray::fromHex("1941a469"),
                                    ebmlElem(QByteArray::fromHex("61a7"),
                                             QByteArray::fromHex("465c0100ffffffffffff")
                                                 + QByteArray(16, '\0'))));
            QVERIFY(extractFromBytes(hugeMkv).isNull());

            // Deeply nested MP4 boxes beyond kMaxDepth must terminate cleanly.
            QByteArray nested = mp4Box("data", be32Bytes(14) + be32Bytes(0)
                                                   + makeColorPng(Qt::red));
            for (int i = 0; i < lightning::coverart::kMaxDepth + 4; ++i)
                nested = mp4Box("udta", nested);
            const QByteArray deepMp4 =
                mp4Box("ftyp", QByteArrayLiteral("isom\x00\x00\x02\x00isom"))
                + mp4Box("moov", nested);
            QVERIFY(extractFromBytes(deepMp4).isNull());
        }

        // Corrupt bytes alone return null (VideoPosterWorker falls back to frame).
        QVERIFY(extractFromBytes(makeMp4WithCover(QByteArrayLiteral("\x89PNG\r\n\x1a\nbad-png"))).isNull());
    }

    void posterExtractorUsesEmbeddedCoverAndRespectsSizeRules()
    {
        const QByteArray bigBlue = makeColorPng(QColor(15, 30, 230), 900, 450);
        const QString mp4Path = m_dir.filePath(QStringLiteral("embedded-cover.mp4"));
        {
            QFile f(mp4Path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            const QByteArray bytes = makeMp4WithCover(bigBlue);
            QCOMPARE(f.write(bytes), bytes.size());
        }

        VideoPosterExtractor extractor;
        QSignalSpy ready(&extractor, &VideoPosterExtractor::posterReady);
        extractor.requestPoster(QStringLiteral("cover"), mp4Path);
        QVERIFY2(ready.wait(15000), "extractor never answered for embedded-cover MP4");
        const QList<QVariant> args = ready.takeFirst();
        QCOMPARE(args.at(0).toString(), QStringLiteral("cover"));
        const QByteArray jpeg = args.at(1).toByteArray();
        const QSize posterSize = args.at(2).toSize();
        QVERIFY(!jpeg.isEmpty());
        QVERIFY(jpeg.size() <= lightning::coverart::kMaxPosterBytes);
        QCOMPARE(posterSize, QSize(VideoPosterExtractor::kMaxEdge,
                                   VideoPosterExtractor::kMaxEdge / 2));
        const QImage decoded = QImage::fromData(jpeg, "JPG");
        QCOMPARE(decoded.size(), posterSize);
        QVERIFY(qBlue(decoded.pixel(decoded.width() / 2, decoded.height() / 2)) > 180);

        // SVG cover must never produce a poster.
        const QByteArray svg = QByteArrayLiteral(
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"/>");
        const QString svgMp4 = m_dir.filePath(QStringLiteral("svg-cover.mp4"));
        {
            QFile f(svgMp4);
            QVERIFY(f.open(QIODevice::WriteOnly));
            const QByteArray bytes = makeMp4WithCover(svg);
            QCOMPARE(f.write(bytes), bytes.size());
        }
        extractor.requestPoster(QStringLiteral("svg-cover"), svgMp4);
        QVERIFY(ready.wait(15000));
        QVERIFY(ready.takeFirst().at(1).toByteArray().isEmpty());
    }

private:
    static QString writeSilentWav(const QString &path, int milliseconds)
    {
        const int rate = 8000;
        const int channels = 1;
        const int bits = 16;
        const int frames = rate * milliseconds / 1000;
        const int dataBytes = frames * channels * bits / 8;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return {};
        QDataStream out(&file);
        out.setByteOrder(QDataStream::LittleEndian);
        file.write("RIFF");
        out << quint32(36 + dataBytes);
        file.write("WAVEfmt ");
        out << quint32(16) << quint16(1) << quint16(channels) << quint32(rate)
            << quint32(rate * channels * bits / 8)
            << quint16(channels * bits / 8) << quint16(bits);
        file.write("data");
        out << quint32(dataBytes);
        file.write(QByteArray(dataBytes, '\0'));
        file.close();
        return path;
    }

    QTemporaryDir m_dir;
    QString m_path;
};

QTEST_MAIN(VideoPosterThreadingTest)
#include "VideoPosterThreadingTest.moc"
