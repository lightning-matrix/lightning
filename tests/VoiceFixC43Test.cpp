
#include "media/VoiceRecorder.h"

#include <QFile>
#include <QFileInfo>
#include <QMediaDevices>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QtTest/QtTest>

// A valid finalized recording: 0.1 s of 16 kHz mono 16-bit silence.
QByteArray validWav()
{
    const QByteArray data(1600 * 2, '\0');
    QByteArray wav;
    const auto put16 = [&wav](quint16 v) {
        wav.append(char(v & 0xFF));
        wav.append(char((v >> 8) & 0xFF));
    };
    const auto put32 = [&wav](quint32 v) {
        for (int shift = 0; shift < 32; shift += 8)
            wav.append(char((v >> shift) & 0xFF));
    };
    wav += QByteArrayLiteral("RIFF");
    put32(36 + quint32(data.size()));
    wav += QByteArrayLiteral("WAVE");
    wav += QByteArrayLiteral("fmt ");
    put32(16);
    put16(1);
    put16(1);
    put32(16000);
    put32(32000);
    put16(2);
    put16(16);
    wav += QByteArrayLiteral("data");
    put32(quint32(data.size()));
    wav += data;
    return wav;
}

class VoiceFixC43Test : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aVanishedMicrophoneFailsOnceAndDiscardsTheClip()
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
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        rec.inputDevicesChanged({});
        QVERIFY(rec.endedByDisconnect());
        QVERIFY(!rec.recording());
        QVERIFY(rec.processing());
        rec.finishForTest();
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
        QVERIFY(!rec.processing());
        QVERIFY(!QFile::exists(clip));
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
        f.write(validWav());
        f.close();

        VoiceRecorder rec;
        rec.setRecordingForTest("mic-1", clip,
                                VoiceRecorder::kMaxDurationMs);
        QSignalSpy ready(&rec, &VoiceRecorder::ready);
        QSignalSpy failed(&rec, &VoiceRecorder::failed);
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
        QCOMPARE(ready.count(), 1);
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

    void aNonEmptyCorruptFinalizedRecordingIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString clip = dir.filePath(QStringLiteral("corrupt.ogg"));
        QFile f(clip);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArrayLiteral("this is not audio at all"));
        f.close();
        QVERIFY(QFileInfo(clip).size() > 0);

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
