
#include "media/VoiceRecorder.h"

#include <QFile>
#include <QFileInfo>
#include <QMediaDevices>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QtTest/QtTest>

// A structurally valid Ogg/Opus recording: BOS OpusHead, OpusTags, one
// complete audio page with a correct Ogg CRC. Magic alone is not enough.
quint32 oggCrc(const QByteArray &page)
{
    quint32 crc = 0;
    for (const char c : page) {
        crc ^= quint32(static_cast<unsigned char>(c)) << 24;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
    }
    return crc;
}

QByteArray oggPage(quint8 flags, quint64 granule, quint32 serial,
                   quint32 sequence, const QByteArray &packet)
{
    QByteArray page("OggS", 4);
    page.append(char(0));
    page.append(char(flags));
    for (int i = 0; i < 8; ++i)
        page.append(char((granule >> (8 * i)) & 0xFF));
    for (int i = 0; i < 4; ++i)
        page.append(char((serial >> (8 * i)) & 0xFF));
    for (int i = 0; i < 4; ++i)
        page.append(char((sequence >> (8 * i)) & 0xFF));
    page.append(QByteArray(4, '\0'));
    page.append(char(1));
    page.append(char(packet.size()));
    page += packet;
    const quint32 crc = oggCrc(page);
    for (int i = 0; i < 4; ++i)
        page[22 + i] = char((crc >> (8 * i)) & 0xFF);
    return page;
}

QByteArray validOggOpus()
{
    QByteArray head("OpusHead", 8);
    head.append(char(1));
    head.append(char(1));
    const quint16 preSkip = 312;
    head.append(char(preSkip & 0xFF));
    head.append(char(preSkip >> 8));
    const quint32 rate = 16000;
    for (int i = 0; i < 4; ++i)
        head.append(char((rate >> (8 * i)) & 0xFF));
    head.append(char(0));
    head.append(char(0));
    head.append(char(0));
    QByteArray tags("OpusTags", 8);
    tags.append(QByteArray(8, '\0'));
    const QByteArray audio = QByteArray::fromHex("f8fffe");
    QByteArray out;
    out += oggPage(0x02, 0, 1234, 0, head);
    out += oggPage(0x00, 0, 1234, 1, tags);
    out += oggPage(0x04, 960, 1234, 2, audio);
    return out;
}

// Enough audio pages that a page straddles the old 1 MiB probe boundary.
QByteArray capSizedOgg()
{
    QByteArray out = validOggOpus();
    quint32 sequence = 3;
    while (out.size() < 1024 * 1024 + 200) {
        const QByteArray payload(72, '\0');
        out += oggPage(0x00, quint64(960) * (sequence + 1), 1234, sequence++,
                       payload);
    }
    return out;
}

QByteArray mp4Box(const char *type, const QByteArray &payload)
{
    QByteArray out;
    const quint32 size = 8 + quint32(payload.size());
    for (int shift = 24; shift >= 0; shift -= 8)
        out.append(char((size >> shift) & 0xFF));
    out += QByteArray(type, 4);
    out += payload;
    return out;
}

QByteArray mp4Track(const char *handler)
{
    QByteArray hdlr(4, '\0');
    hdlr += QByteArray(4, '\0');
    hdlr += QByteArray(handler, 4);
    hdlr += QByteArray(13, '\0');
    QByteArray stsz(4, '\0');
    stsz += QByteArray(4, '\0');
    const quint32 count = 1;
    for (int shift = 24; shift >= 0; shift -= 8)
        stsz.append(char((count >> shift) & 0xFF));
    stsz += QByteArray(4, '\0');
    const QByteArray minf = mp4Box("minf", mp4Box("stbl", mp4Box("stsz", stsz)));
    const QByteArray mdia =
        mp4Box("mdia", mp4Box("hdlr", hdlr) + minf);
    return mp4Box("trak", mdia);
}

QByteArray mp4WithAudio()
{
    const QByteArray ftyp =
        mp4Box("ftyp", QByteArrayLiteral("M4A \0\0\0\0isomM4A "));
    return ftyp + mp4Box("moov", mp4Track("soun"))
           + mp4Box("mdat", QByteArrayLiteral("\x21\x10\x04\x60"));
}

QByteArray mp4WithoutAudio()
{
    const QByteArray ftyp =
        mp4Box("ftyp", QByteArrayLiteral("M4A \0\0\0\0isomM4A "));
    return ftyp + mp4Box("moov", mp4Track("vide"))
           + mp4Box("mdat", QByteArrayLiteral("\x21\x10\x04\x60"));
}

class VoiceFixC43Test : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aVanishedMicrophoneKeepsTheClipForReview()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("clip.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(validOggOpus());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        // String-based so this file builds against the old header too; a
        // signal the old code lacks simply never fires.
        QSignalSpy recovered(&rec,
            SIGNAL(recovered(QString,QString,qint64,QList<int>,QString)));
        rec.inputDevicesChanged({});
        QVERIFY(rec.endedByDisconnect());
        QVERIFY(!rec.recording());
        QVERIFY(rec.processing());
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(recovered.count(), 1);
        QCOMPARE(recovered.at(0).at(0).toString(), clip);
        QCOMPARE(recovered.at(0).at(4).toString(),
                 QStringLiteral("disconnect"));
        QVERIFY(!rec.processing());
        QVERIFY2(QFile::exists(clip), "the interrupted take must survive");
    }

    void theDurationCapKeepsTheTake()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("clip.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(validOggOpus());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip,
                                VoiceRecorder::kMaxDurationMs);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        // String-based so this file builds against the old header too; a
        // signal the old code lacks simply never fires.
        QSignalSpy recovered(&rec,
            SIGNAL(recovered(QString,QString,qint64,QList<int>,QString)));
        QVERIFY(QMetaObject::invokeMethod(&rec, "triggerDurationCapForTest"));
        QVERIFY(!rec.recording());
        QVERIFY(rec.processing());
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(recovered.count(), 1);
        QCOMPARE(recovered.at(0).at(4).toString(), QStringLiteral("cap"));
        QVERIFY2(QFile::exists(clip), "the capped take must survive");
    }

    void theCapWarningFollowsTheRealLeadOncePerTake()
    {
        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1");
        QSignalSpy warning(&rec, SIGNAL(capApproaching()));
        // Outside the 60 s lead: nothing yet.
        QVERIFY(QMetaObject::invokeMethod(
            &rec, "armCapWarningForTest",
            Q_ARG(qint64,
                  VoiceRecorder::kMaxDurationMs
                      - VoiceRecorder::kCapWarningLeadMs - 1000)));
        QCOMPARE(warning.count(), 0);
        // Resuming inside the lead warns immediately, and only once.
        QVERIFY(QMetaObject::invokeMethod(
            &rec, "armCapWarningForTest",
            Q_ARG(qint64,
                  VoiceRecorder::kMaxDurationMs
                      - VoiceRecorder::kCapWarningLeadMs + 1000)));
        QCOMPARE(warning.count(), 1);
        QVERIFY(QMetaObject::invokeMethod(
            &rec, "armCapWarningForTest",
            Q_ARG(qint64, VoiceRecorder::kMaxDurationMs - 1000)));
        QCOMPARE(warning.count(), 1);
    }

    void anOrdinaryStopStillEmitsReady()
    {
        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", QString(), 1000);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        rec.stop();
        rec.finishForTest();
        QCOMPARE(ready.count(), 1);
        QCOMPARE(failed.count(), 0);
        QVERIFY(!rec.endedByDisconnect());
    }

    void aListedDeviceOrAnUnrelatedChangeLeavesTheRecordingAlone()
    {
        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1");
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        rec.inputDevicesChanged({{"mic-2", false}, {"mic-1", false}});
        QCOMPARE(failed.count(), 0);
        QVERIFY(rec.recording());
        QVERIFY(!rec.endedByDisconnect());
        VoiceRecorder anon;
        anon.setRecordingForTest(QByteArray());
        anon.inputDevicesChanged({});
        QVERIFY(anon.recording());
    }

    void aTakeOnTheDefaultDoesNotFollowAReplacementDefault()
    {
        VoiceRecorder rec;
        rec.setRecordingForTest("old-default", QString(), 0, true);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        rec.inputDevicesChanged({{"usb", false}, {"new-default", true}});
        QVERIFY(rec.endedByDisconnect());
        rec.finishForTest();
        QCOMPARE(failed.size(), 1);
        QVERIFY(ready.isEmpty());
    }

    void theDurationCapFinalizesTheClipForReviewInsteadOfDiscarding()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("clip.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(validOggOpus());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip,
                                VoiceRecorder::kMaxDurationMs);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QSignalSpy recovered(&rec,
            SIGNAL(recovered(QString,QString,qint64,QList<int>,QString)));
        // Looked up by name so the case fails (not fails to compile) on a
        // tree without the hook.
        QMetaObject::invokeMethod(&rec, "maxDurationReachedForTest");
        QVERIFY2(!rec.recording(),
                 "the cap must stop the capture immediately");
        QVERIFY(rec.processing());
        QVERIFY2(rec.property("endedByCap").toBool(),
                 "the UI must be able to see the clip hit the cap");
        QVERIFY(failed.isEmpty());
        rec.finishForTest();
        QCOMPARE(failed.count(), 0);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(recovered.count(), 1);
        QCOMPARE(recovered.at(0).at(4).toString(), QStringLiteral("cap"));
        QVERIFY2(QFile::exists(clip),
                 "the usable part of the recording must survive the cap");
        QCOMPARE(rec.durationMs(), VoiceRecorder::kMaxDurationMs);
    }

    void anInvalidFinalizedRecordingIsDeletedInsteadOfReady()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("empty.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QVERIFY(QFileInfo(clip).size() == 0);

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QMetaObject::invokeMethod(&rec, "maxDurationReachedForTest");
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY2(!QFile::exists(clip),
                 "an unusable finalized file must be deleted");
    }

    void aTruncatedFinalizedRecordingWithValidMagicIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("corrupt.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        const QByteArray full = validOggOpus();
        f.write(full.left(40));
        f.close();
        QVERIFY(QFileInfo(clip).size() > 0);
        QVERIFY(full.startsWith(QByteArrayLiteral("OggS")));

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QMetaObject::invokeMethod(&rec, "maxDurationReachedForTest");
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY2(!QFile::exists(clip),
                 "an unusable finalized file must be deleted");
    }

    void aCapSizedOggCrossingTheProbeBoundaryIsReady()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("long.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(capSizedOgg());
        f.close();
        QVERIFY(QFileInfo(clip).size() > 1024 * 1024);

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, VoiceRecorder::kMaxDurationMs);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QSignalSpy recovered(&rec,
            SIGNAL(recovered(QString,QString,qint64,QList<int>,QString)));
        QMetaObject::invokeMethod(&rec, "maxDurationReachedForTest");
        rec.finishForTest();
        QCOMPARE(failed.count(), 0);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(recovered.count(), 1);
        QCOMPARE(rec.durationMs(), VoiceRecorder::kMaxDurationMs);
        QVERIFY(QFile::exists(clip));
    }

    void aTruncatedCapSizedOggIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("long.ogg"));
        QByteArray bytes = capSizedOgg();
        bytes.chop(10);
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(bytes);
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, VoiceRecorder::kMaxDurationMs);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QMetaObject::invokeMethod(&rec, "maxDurationReachedForTest");
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY2(!QFile::exists(clip),
                 "a truncated finalized file must be deleted");
    }

    void aMp4WithAudioSamplesIsReady()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("voice.m4a"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(mp4WithAudio());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        rec.finishForTest();
        QCOMPARE(ready.count(), 1);
        QCOMPARE(failed.count(), 0);
    }

    void aMp4WithoutAnAudioTrackIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("video.m4a"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(mp4WithoutAudio());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY2(!QFile::exists(clip),
                 "a container with no audio samples must be deleted");
    }

    void anExplicitCancelStillDiscardsTheClip()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("clip.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("OggS-captured");
        f.close();
        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip, 4200);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        rec.cancel();
        QVERIFY(!rec.recording());
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QVERIFY(!QFile::exists(clip));
    }

    void theDeviceWatchIsConnected()
    {
        VoiceRecorder rec;
        rec.setRecordingForTest("mic-that-is-not-real");
        QMediaDevices *devices = rec.watchInputDevicesForTest();
        QVERIFY(devices != nullptr);
        QVERIFY(rec.recording());
        Q_EMIT devices->audioInputsChanged();
        QVERIFY(!rec.recording());
        QVERIFY(rec.endedByDisconnect());
    }
};

QTEST_GUILESS_MAIN(VoiceFixC43Test)
#include "VoiceFixC43Test.moc"
