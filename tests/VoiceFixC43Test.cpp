
#include "media/VoiceRecorder.h"

#include <QFile>
#include <QMediaDevices>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QtTest/QtTest>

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
        f.write("OggS-captured");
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
        f.write("OggS-capped");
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
