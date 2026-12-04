#include <QtTest/QtTest>

#include <QLoggingCategory>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <barrier>
#include <thread>
#include <vector>

#include "calls/captions/CallCaptionController.h"
#include "calls/captions/CallCaptionModel.h"
#include "calls/captions/CaptionAudioMixer.h"
#include "support/FakeCaptionRecognizer.h"

namespace {

QStringList g_capturedLog;

void captureLogMessages(QtMsgType, const QMessageLogContext &,
                        const QString &message)
{
    g_capturedLog.append(message);
}

QVector<qint16> constantSamples(int count, qint16 value)
{
    return QVector<qint16>(count, value);
}

CaptionSegment segmentFor(const CaptionStreamId &id, quint64 sequence,
                          const QString &text, bool final,
                          qint64 startMs = -1)
{
    CaptionSegment segment;
    segment.id = id;
    segment.sequence = sequence;
    segment.text = text;
    segment.final = final;
    segment.startMs = startMs;
    return segment;
}

void pushFrameRun(CaptionAudioMixer &mixer, const QString &key,
                  quint64 generation, qint64 startFrame, int frames,
                  qint16 value)
{
    const QVector<qint16> samples(frames * CaptionAudioMixer::kFrameSamples,
                                  value);
    mixer.push(key, generation, samples.constData(), samples.size(),
               startFrame * 20000);
}

void pushRamp(CaptionAudioMixer &mixer, const QString &key, quint64 generation,
              qint64 startFrame, int frames, qint16 firstValue)
{
    QVector<qint16> samples(frames * CaptionAudioMixer::kFrameSamples);
    for (int frame = 0; frame < frames; ++frame) {
        const qint16 value = qint16(firstValue + frame);
        for (int index = 0; index < CaptionAudioMixer::kFrameSamples; ++index) {
            samples[frame * CaptionAudioMixer::kFrameSamples + index] = value;
        }
    }
    mixer.push(key, generation, samples.constData(), samples.size(),
               startFrame * 20000);
}

struct CaptionFixture
{
    FakeCaptionRecognizer recognizer;
    CallCaptionController controller;

    void startReady(quint64 accountEpoch = 1, quint64 callGeneration = 1)
    {
        controller.setRecognizer(&recognizer);
        controller.setCallContext(accountEpoch, callGeneration, true);
        controller.setEnabledForCall(true);
    }

    void run()
    {
        recognizer.emitRunning(recognizer.startedId());
    }
};

}

class CallCaptionControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void noRecognizerIsUnavailable()
    {
        CallCaptionController controller;
        QCOMPARE(controller.state(), QStringLiteral("unavailable"));
        QVERIFY(!controller.active());
        QVERIFY(!controller.wantsAudio());
    }

    void modelMissingStaysModelMissingAndNeverFeeds()
    {
        FakeCaptionRecognizer recognizer;
        recognizer.setAvailability(QStringLiteral("model_missing"));
        CallCaptionController controller;
        controller.setRecognizer(&recognizer);
        controller.setCallContext(4, 2, true);
        controller.setEnabledForCall(true);

        QCOMPARE(controller.state(), QStringLiteral("model_missing"));
        QCOMPARE(recognizer.startCount, 0);
        QTest::qWait(350);
        QCOMPARE(recognizer.feedCount, 0);
        QVERIFY(!controller.active());
    }

    void userActionLoadsThenRunsAndDisablingStopsOnce()
    {
        CaptionFixture fixture;
        fixture.startReady();
        QCOMPARE(fixture.controller.state(), QStringLiteral("loading"));
        QCOMPARE(fixture.recognizer.startCount, 1);
        QCOMPARE(fixture.recognizer.startedLanguage(), QStringLiteral("auto"));
        QVERIFY(fixture.controller.active());
        QVERIFY(fixture.controller.wantsAudio());

        fixture.run();
        QCOMPARE(fixture.controller.state(), QStringLiteral("running"));

        fixture.recognizer.emitSegment(
            segmentFor(fixture.recognizer.startedId(), 1,
                       QStringLiteral("hello"), true));
        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);
        QCOMPARE(model->rowCount(), 1);

        fixture.controller.setEnabledForCall(false);
        QCOMPARE(fixture.controller.state(), QStringLiteral("stopped"));
        QCOMPARE(fixture.recognizer.stopCount, 1);
        QCOMPARE(model->rowCount(), 0);
        QVERIFY(!fixture.controller.active());
        QVERIFY(!fixture.controller.wantsAudio());

        fixture.controller.setEnabledForCall(false);
        QCOMPARE(fixture.recognizer.stopCount, 1);
    }

    void theDrainTimerRunsOnlyForAnOptedInStream()
    {
        CallCaptionController controller;
        QVERIFY(!controller.drainActive());

        FakeCaptionRecognizer recognizer;
        controller.setRecognizer(&recognizer);
        controller.setCallContext(1, 1, true);
        QVERIFY(!controller.drainActive());

        controller.setEnabledForCall(true);
        QVERIFY(controller.drainActive());
        recognizer.emitRunning(recognizer.startedId());

        const QVector<qint16> frame = constantSamples(320, 1000);
        controller.mixer()->push(QStringLiteral("peer"), 1, frame.constData(),
                                 frame.size(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(recognizer.feedCount > 0, 1500);

        recognizer.emitFailed(recognizer.startedId(),
                              QStringLiteral("engine_failed"));
        QCOMPARE(controller.state(), QStringLiteral("failed"));
        QVERIFY(!controller.drainActive());

        controller.retry();
        QCOMPARE(controller.state(), QStringLiteral("loading"));
        QVERIFY(controller.drainActive());

        controller.setEnabledForCall(false);
        QCOMPARE(controller.state(), QStringLiteral("stopped"));
        QVERIFY(!controller.drainActive());
    }

    void unsupportedLanguageIsABoundedTerminalOutcome()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        fixture.recognizer.emitFailed(fixture.recognizer.startedId(),
                                      QStringLiteral("unsupported_language"));
        QCOMPARE(fixture.controller.state(),
                 QStringLiteral("unsupported_language"));
        QVERIFY(!fixture.controller.active());
        QVERIFY(!fixture.controller.drainActive());
        QVERIFY(fixture.controller.stateText().contains(
            QStringLiteral("doesn't support this language")));

        fixture.controller.retry();
        QCOMPARE(fixture.controller.state(), QStringLiteral("loading"));
        QVERIFY(fixture.controller.drainActive());

        fixture.controller.setCallContext(1, 1, false);
        QVERIFY(!fixture.controller.drainActive());
    }

    void anUnknownFailureCategoryStaysAFailedStream()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        fixture.recognizer.emitFailed(fixture.recognizer.startedId(),
                                      QStringLiteral("renderer spilled text"));
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
        QVERIFY(!fixture.controller.drainActive());
    }

    void staleStreamsFromEveryGenerationAreDropped()
    {
        CaptionFixture fixture;
        fixture.startReady(9, 5);
        fixture.run();
        const CaptionStreamId current = fixture.recognizer.startedId();

        CaptionStreamId oldAccount = current;
        oldAccount.accountEpoch -= 1;
        CaptionStreamId oldCall = current;
        oldCall.callGeneration -= 1;
        CaptionStreamId oldSerial = current;
        oldSerial.requestSerial -= 1;

        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);
        fixture.recognizer.emitSegment(
            segmentFor(oldAccount, 1, QStringLiteral("old account"), true));
        fixture.recognizer.emitSegment(
            segmentFor(oldCall, 2, QStringLiteral("old call"), true));
        fixture.recognizer.emitSegment(
            segmentFor(oldSerial, 3, QStringLiteral("old request"), true));
        QCOMPARE(model->rowCount(), 0);

        fixture.recognizer.emitSegment(
            segmentFor(current, 4, QStringLiteral("current"), true));
        QCOMPARE(model->rowCount(), 1);

        fixture.controller.setCallContext(10, 5, true);
        QCOMPARE(model->rowCount(), 0);
        fixture.recognizer.emitSegment(
            segmentFor(current, 5, QStringLiteral("late"), true));
        QCOMPARE(model->rowCount(), 0);
    }

    void callEndClearsAudioAndARejoinDoesNotResume()
    {
        CaptionFixture fixture;
        fixture.startReady(3, 7);
        fixture.run();
        const CaptionStreamId current = fixture.recognizer.startedId();

        const QVector<qint16> frame = constantSamples(320, 1000);
        fixture.controller.mixer()->push(QStringLiteral("peer"), 1,
                                         frame.constData(), frame.size(), 0);
        QVERIFY(fixture.controller.mixer()->pendingUs() > 0);
        fixture.recognizer.emitSegment(
            segmentFor(current, 1, QStringLiteral("before"), true));
        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);
        QCOMPARE(model->rowCount(), 1);

        fixture.controller.setCallContext(3, 7, false);
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(fixture.controller.mixer()->pendingUs(), quint64(0));
        QCOMPARE(fixture.recognizer.stopCount, 1);
        QVERIFY(!fixture.controller.active());
        QCOMPARE(fixture.controller.state(), QStringLiteral("ready"));

        fixture.controller.setCallContext(3, 8, true);
        QCOMPARE(fixture.controller.state(), QStringLiteral("ready"));
        QVERIFY(!fixture.controller.active());
        QCOMPARE(fixture.recognizer.startCount, 1);
        QCOMPARE(model->rowCount(), 0);
    }

    void failedCanBeRetriedWithANewSerial()
    {
        CaptionFixture fixture;
        fixture.startReady(2, 6);
        fixture.run();
        const CaptionStreamId first = fixture.recognizer.startedId();
        fixture.recognizer.emitFailed(first, QStringLiteral("engine_failed"));
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
        QCOMPARE(fixture.recognizer.stopCount, 1);
        QVERIFY(!fixture.controller.wantsAudio());

        fixture.controller.retry();
        QCOMPARE(fixture.controller.state(), QStringLiteral("loading"));
        QCOMPARE(fixture.recognizer.startCount, 2);
        const CaptionStreamId second = fixture.recognizer.startedId();
        QCOMPARE(second.accountEpoch, first.accountEpoch);
        QCOMPARE(second.callGeneration, first.callGeneration);
        QCOMPARE(second.requestSerial, first.requestSerial + 1);

        fixture.recognizer.emitRunning(second);
        QCOMPARE(fixture.controller.state(), QStringLiteral("running"));
    }

    void failureStaysVisibleAndQueuedOutputIsIgnoredUntilRetry()
    {
        CaptionFixture fixture;
        fixture.startReady(2, 7);
        fixture.run();
        const CaptionStreamId failed = fixture.recognizer.startedId();
        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);

        fixture.recognizer.emitFailed(failed, QStringLiteral("engine_failed"));
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
        QCOMPARE(fixture.recognizer.stopCount, 1);

        fixture.recognizer.queueSegmentAndLagging(
            segmentFor(failed, 20, QStringLiteral("after failure"), true),
            true);
        QTest::qWait(50);
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
        QVERIFY(!fixture.controller.wantsAudio());

        fixture.controller.retry();
        QCOMPARE(fixture.controller.state(), QStringLiteral("loading"));
        const CaptionStreamId replacement = fixture.recognizer.startedId();
        QVERIFY(replacement.requestSerial > failed.requestSerial);

        fixture.recognizer.emitSegment(
            segmentFor(failed, 21, QStringLiteral("old stream"), true));
        QCOMPARE(model->rowCount(), 0);

        fixture.recognizer.emitRunning(replacement);
        fixture.recognizer.emitSegment(
            segmentFor(replacement, 22, QStringLiteral("fresh"), true));
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(model->segments().first().text, QStringLiteral("fresh"));
    }

    void recognizerFailureStopsAsyncFeedsAndLateAudio()
    {
        CaptionFixture fixture;
        fixture.startReady(2, 8);
        fixture.run();
        const CaptionStreamId failed = fixture.recognizer.startedId();
        CaptionAudioMixer *mixer = fixture.controller.mixer();
        constexpr int kFrame = CaptionAudioMixer::kFrameSamples;

        pushFrameRun(*mixer, QStringLiteral("peer"), 1, 0, 6, 100);
        const QVector<qint16> half = constantSamples(kFrame / 2, 50);
        mixer->push(QStringLiteral("peer"), 1, half.constData(), half.size(),
                    6 * 20000);
        pushFrameRun(*mixer, QStringLiteral("peer"), 1, 7, 6, 200);

        fixture.recognizer.failOnNextFeed(QStringLiteral("engine_failed"));
        QTRY_COMPARE_WITH_TIMEOUT(fixture.recognizer.feedCount, 1, 2000);
        QTest::qWait(100);
        QCOMPARE(fixture.recognizer.feedCount, 1);
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
        QCOMPARE(mixer->pendingSamples(), quint64(0));

        const QVector<qint16> late = constantSamples(kFrame, 300);
        mixer->push(failed, QStringLiteral("peer"), 1, late.constData(),
                    late.size(), 0);
        QCOMPARE(mixer->pendingSamples(), quint64(0));
        QTest::qWait(350);
        QCOMPARE(fixture.recognizer.feedCount, 1);

        fixture.controller.retry();
        QCOMPARE(fixture.controller.state(), QStringLiteral("loading"));
        const CaptionStreamId fresh = fixture.recognizer.startedId();
        QVERIFY(fresh.requestSerial > failed.requestSerial);
        QCOMPARE(fixture.recognizer.startCount, 2);

        mixer->push(fresh, QStringLiteral("peer"), 1, late.constData(),
                    late.size(), 20 * 20000);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.recognizer.feedCount >= 2, 2000);
        QCOMPARE(fixture.recognizer.feedCount, 2);
        QVERIFY(fixture.recognizer.lastChunk.id == fresh);
    }

    void recognizerDestructionRetiresTheStream()
    {
        auto *recognizer = new FakeCaptionRecognizer;
        CallCaptionController controller;
        controller.setRecognizer(recognizer);
        controller.setCallContext(1, 1, true);
        controller.setEnabledForCall(true);
        recognizer->emitRunning(recognizer->startedId());
        QCOMPARE(controller.state(), QStringLiteral("running"));

        auto *model = qobject_cast<CallCaptionModel *>(controller.segments());
        QVERIFY(model);
        const QVector<qint16> frame = constantSamples(320, 500);
        controller.mixer()->push(QStringLiteral("peer"), 1,
                                 frame.constData(), frame.size(), 0);
        recognizer->emitSegment(
            segmentFor(recognizer->startedId(), 1,
                       QStringLiteral("before"), true));
        QCOMPARE(model->rowCount(), 1);

        delete recognizer;

        QCOMPARE(controller.state(), QStringLiteral("unavailable"));
        QVERIFY(!controller.active());
        QVERIFY(!controller.wantsAudio());
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(controller.mixer()->pendingSamples(), quint64(0));

        const QVector<qint16> after = constantSamples(320, 700);
        controller.mixer()->push(QStringLiteral("peer"), 1,
                                 after.constData(), after.size(), 20000);
        QTest::qWait(350);
        controller.setEnabledForCall(false);
        controller.retry();
        QCOMPARE(controller.state(), QStringLiteral("unavailable"));
        QVERIFY(!controller.active());
    }

    void failureLogHidesUnexpectedText()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId id = fixture.recognizer.startedId();

        QLoggingCategory::setFilterRules(
            QStringLiteral("lightning.calls.captions.debug=true\n"
                           "lightning.calls.captions.info=true"));
        g_capturedLog.clear();
        const QtMessageHandler previous =
            qInstallMessageHandler(captureLogMessages);
        fixture.recognizer.emitFailed(
            id, QStringLiteral("unexpected diagnostic token=do-not-log"));
        qInstallMessageHandler(previous);
        QLoggingCategory::setFilterRules(QString());

        const QString log = g_capturedLog.join(QLatin1Char('\n'));
        QVERIFY(!log.contains(QStringLiteral("do-not-log")));
        QVERIFY(log.contains(QStringLiteral("recognition failed")));
        QVERIFY(log.contains(QStringLiteral("unknown")));
        QCOMPARE(fixture.controller.state(), QStringLiteral("failed"));
    }

    void inactiveEnableDoesNotStartOnSameIdActivation()
    {
        FakeCaptionRecognizer recognizer;
        CallCaptionController controller;
        controller.setRecognizer(&recognizer);
        controller.setCallContext(1, 1, false);
        QCOMPARE(controller.state(), QStringLiteral("ready"));

        controller.setEnabledForCall(true);
        QCOMPARE(recognizer.startCount, 0);
        QCOMPARE(controller.state(), QStringLiteral("ready"));
        QVERIFY(!controller.active());

        controller.setCallContext(1, 1, true);
        QCOMPARE(controller.state(), QStringLiteral("ready"));
        QCOMPARE(recognizer.startCount, 0);

        recognizer.setAvailability(QStringLiteral("model_missing"));
        QCOMPARE(controller.state(), QStringLiteral("model_missing"));
        recognizer.setAvailability(QStringLiteral("ready"));
        QCOMPARE(controller.state(), QStringLiteral("ready"));
        QCOMPARE(recognizer.startCount, 0);

        controller.setEnabledForCall(true);
        QCOMPARE(controller.state(), QStringLiteral("loading"));
        QCOMPARE(recognizer.startCount, 1);
    }

    void activeEnableStartsWhenAvailabilityBecomesReady()
    {
        FakeCaptionRecognizer recognizer;
        recognizer.setAvailability(QStringLiteral("model_missing"));
        CallCaptionController controller;
        controller.setRecognizer(&recognizer);
        controller.setCallContext(2, 3, true);
        controller.setEnabledForCall(true);
        QCOMPARE(controller.state(), QStringLiteral("model_missing"));
        QCOMPARE(recognizer.startCount, 0);

        recognizer.setAvailability(QStringLiteral("ready"));
        QCOMPARE(controller.state(), QStringLiteral("loading"));
        QCOMPARE(recognizer.startCount, 1);
    }

    void laggingIsShownAndRecovers()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId current = fixture.recognizer.startedId();

        fixture.recognizer.emitLagging(current, true);
        QCOMPARE(fixture.controller.state(), QStringLiteral("lagging"));
        QVERIFY(fixture.controller.gap());
        QVERIFY(fixture.controller.wantsAudio());

        fixture.recognizer.emitLagging(current, false);
        QCOMPARE(fixture.controller.state(), QStringLiteral("running"));
    }

    void mixerGapDiscoveredDuringTakeReachesTheController()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId current = fixture.recognizer.startedId();
        CaptionAudioMixer *mixer = fixture.controller.mixer();

        const QVector<qint16> half =
            constantSamples(CaptionAudioMixer::kFrameSamples / 2, 111);
        mixer->push(QStringLiteral("peer"), 1, half.constData(), half.size(),
                    0);
        pushFrameRun(*mixer, QStringLiteral("peer"), 1, 1, 6, 222);

        QTRY_VERIFY_WITH_TIMEOUT(fixture.recognizer.feedCount > 0, 2000);
        QVERIFY(fixture.recognizer.lastChunk.gapBefore);
        QVERIFY(fixture.controller.gap());
        QCOMPARE(fixture.controller.state(), QStringLiteral("lagging"));
        QVERIFY(fixture.recognizer.lastChunk.id == current);
        QCOMPARE(int(fixture.recognizer.lastChunk.pcm16.size()),
                 6 * CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
    }

    void aTaintedStreamIsFencedUntilTheReplacementStarts()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId old = fixture.recognizer.startedId();
        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);

        const QVector<qint16> frame = constantSamples(320, 400);
        fixture.controller.mixer()->push(QStringLiteral("peer"), 1,
                                         frame.constData(), frame.size(), 0);
        fixture.controller.mixer()->removeTrack(QStringLiteral("peer"));
        QVERIFY(fixture.controller.mixer()->tainted());
        fixture.recognizer.setSegmentOnStop(
            segmentFor(old, 8, QStringLiteral("stop final"), true));

        fixture.recognizer.emitSegment(
            segmentFor(old, 9, QStringLiteral("stale final"), true));
        QCOMPARE(model->rowCount(), 0);

        QTRY_VERIFY_WITH_TIMEOUT(fixture.recognizer.startCount == 2, 2000);
        const CaptionStreamId replacement = fixture.recognizer.startedId();
        QCOMPARE(replacement.accountEpoch, old.accountEpoch);
        QCOMPARE(replacement.callGeneration, old.callGeneration);
        QCOMPARE(replacement.requestSerial, old.requestSerial + 1);

        fixture.recognizer.emitSegment(
            segmentFor(old, 10, QStringLiteral("late old"), true));
        QCOMPARE(model->rowCount(), 0);

        fixture.recognizer.emitSegment(
            segmentFor(replacement, 11, QStringLiteral("fresh"), true));
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(model->segments().first().text, QStringLiteral("fresh"));
    }

    void replacementStreamRejectsTheOldProducersAudio()
    {
        CaptionFixture fixture;
        fixture.startReady(1, 1);
        fixture.run();
        const CaptionStreamId old = fixture.recognizer.startedId();

        fixture.controller.setEnabledForCall(false);
        fixture.controller.setEnabledForCall(true);
        const CaptionStreamId fresh = fixture.recognizer.startedId();
        QVERIFY(fresh.requestSerial > old.requestSerial);

        const QVector<qint16> frame = constantSamples(320, 1000);
        fixture.controller.mixer()->push(
            old, QStringLiteral("peer"), 1, frame.constData(), frame.size(), 0);
        fixture.controller.mixer()->push(
            fresh, QStringLiteral("peer"), 1, frame.constData(), frame.size(),
            0);

        QTRY_COMPARE_WITH_TIMEOUT(fixture.recognizer.fedSamples, qint64(320),
                                  2000);
        QVERIFY(fixture.recognizer.lastChunk.id == fresh);
        const auto *samples = reinterpret_cast<const qint16 *>(
            fixture.recognizer.lastChunk.pcm16.constData());
        QCOMPARE(samples[0], qint16(1000));
    }

    void removedTrackFirstCallbackIsNotFed()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId stale = fixture.recognizer.startedId();
        CaptionAudioMixer *mixer = fixture.controller.mixer();
        mixer->removeTrack(QStringLiteral("peer"), 7);

        const QVector<qint16> frame = constantSamples(320, 800);
        mixer->push(stale, QStringLiteral("peer"), 7, frame.constData(),
                    frame.size(), 0);
        QTest::qWait(350);
        QCOMPARE(fixture.recognizer.feedCount, 0);

        const CaptionStreamId fresh = fixture.recognizer.startedId();
        QVERIFY(fresh.requestSerial > stale.requestSerial);
        mixer->push(fresh, QStringLiteral("peer"), 7, frame.constData(),
                    frame.size(), 0);
        QTest::qWait(350);
        QCOMPARE(fixture.recognizer.feedCount, 0);

        mixer->push(fresh, QStringLiteral("peer"), 8, frame.constData(),
                    frame.size(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.recognizer.feedCount > 0, 2000);
    }

    void textIsPlainAndBounded()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId current = fixture.recognizer.startedId();

        QString text = QStringLiteral("he") + QChar(ushort(0x01))
            + QStringLiteral("llo\nwor") + QChar(ushort(0x7f))
            + QStringLiteral("ld") + QString(600, QLatin1Char('x'));
        fixture.recognizer.emitSegment(
            segmentFor(current, 1, text, true));

        auto *model = qobject_cast<CallCaptionModel *>(
            fixture.controller.segments());
        QVERIFY(model);
        QCOMPARE(model->rowCount(), 1);
        const QString shown = model->segments().first().text;
        QVERIFY(!shown.contains(QChar(ushort(0x01))));
        QVERIFY(!shown.contains(QChar(ushort(0x7f))));
        QVERIFY(!shown.contains(QLatin1Char('\n')));
        QVERIFY(shown.startsWith(QStringLiteral("hello world")));
        QCOMPARE(shown.size(), 500);
    }

    void mixerOnlyFeedsWhileTheStreamIsWanted()
    {
        CaptionFixture fixture;
        fixture.controller.setRecognizer(&fixture.recognizer);
        fixture.controller.setCallContext(1, 1, true);

        const QVector<qint16> frame = constantSamples(320, 200);
        fixture.controller.mixer()->push(QStringLiteral("peer"), 1,
                                         frame.constData(), frame.size(), 0);
        QTest::qWait(350);
        QCOMPARE(fixture.recognizer.feedCount, 0);

        fixture.controller.setEnabledForCall(true);
        fixture.run();
        fixture.controller.mixer()->push(QStringLiteral("peer"), 1,
                                         frame.constData(), frame.size(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.recognizer.feedCount > 0, 2000);
        QVERIFY(fixture.recognizer.lastChunk.id
                == fixture.recognizer.startedId());
        QCOMPARE(int(fixture.recognizer.lastChunk.pcm16.size()), 640);
    }

    void mixerSumsTracksWithSaturation()
    {
        CaptionAudioMixer mixer;
        const QVector<qint16> loud = constantSamples(320, 30000);
        mixer.push(QStringLiteral("a"), 1, loud.constData(), loud.size(), 0);
        mixer.push(QStringLiteral("b"), 1, loud.constData(), loud.size(), 0);

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 2, 3 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(int(chunks.first().pcm16.size()), 640);
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(32767));
        QCOMPARE(samples[319], qint16(32767));
    }

    void mixerKeepsFifteenSecondsAndFlagsTheGap()
    {
        CaptionAudioMixer mixer;
        pushRamp(mixer, QStringLiteral("a"), 1, 0, 1000, 1);

        QCOMPARE(mixer.framesAllocated(), quint64(750));
        QCOMPARE(mixer.pendingSamples(), quint64(750 * 320));
        QCOMPARE(mixer.droppedUs(), quint64(5 * 1000 * 1000));
        QVERIFY(mixer.gap());

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 20 * 1000 * 1000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(250 * 20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 15 * 16000 * int(sizeof(qint16)));
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(251));
        QCOMPARE(samples[750 * 320 - 1], qint16(1000));
        QCOMPARE(mixer.pendingUs(), quint64(0));
    }

    void mixerWaitsForTheSecondHalfOfAFrame()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };

        QVector<qint16> first(160);
        for (int index = 0; index < first.size(); ++index)
            first[index] = qint16(100 + index);
        mixer.push(QStringLiteral("a"), 1, first.constData(), first.size(), 0);
        QVERIFY(mixer.take(id, 250000).isEmpty());
        QCOMPARE(mixer.pendingSamples(), quint64(160));
        QCOMPARE(mixer.consumedSamples(), quint64(0));
        QCOMPARE(mixer.droppedUs(), quint64(0));
        QCOMPARE(mixer.framesAllocated(), quint64(1));

        QVector<qint16> second(160);
        for (int index = 0; index < second.size(); ++index)
            second[index] = qint16(1000 + index);
        mixer.push(QStringLiteral("a"), 1, second.constData(), second.size(),
                   10000);
        QCOMPARE(mixer.pendingSamples(), quint64(320));
        QCOMPARE(mixer.framesAllocated(), quint64(1));

        QList<CaptionPcmChunk> chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        QCOMPARE(int(chunks.first().pcm16.size()), 640);
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        for (int index = 0; index < 160; ++index) {
            QCOMPARE(samples[index], qint16(100 + index));
            QCOMPARE(samples[160 + index], qint16(1000 + index));
        }
        QCOMPARE(mixer.pendingSamples(), quint64(0));
        QCOMPARE(mixer.consumedSamples(), quint64(320));

        QVector<qint16> late = constantSamples(160, 777);
        mixer.push(QStringLiteral("a"), 1, late.constData(), late.size(), 0);
        QCOMPARE(mixer.pendingSamples(), quint64(0));
        QCOMPARE(mixer.droppedUs(), quint64(10 * 1000));
        QVERIFY(mixer.gap());

        QVector<qint16> next = constantSamples(320, 222);
        mixer.push(QStringLiteral("a"), 1, next.constData(), next.size(),
                   20000);
        chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QVERIFY(chunks.first().gapBefore);
        QCOMPARE(chunks.first().startUs, qint64(20000));
        const auto *after =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(after[0], qint16(222));
    }

    void mixerCompletesAFrameWhenTheTrailingHalfArrivesFirst()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };

        QVector<qint16> trailing(160);
        for (int index = 0; index < trailing.size(); ++index)
            trailing[index] = qint16(1000 + index);
        mixer.push(QStringLiteral("a"), 1, trailing.constData(),
                   trailing.size(), 10000);
        QCOMPARE(mixer.pendingSamples(), quint64(160));
        QVERIFY(mixer.take(id, 250000).isEmpty());

        QVector<qint16> leading(160);
        for (int index = 0; index < leading.size(); ++index)
            leading[index] = qint16(100 + index);
        mixer.push(QStringLiteral("a"), 1, leading.constData(), leading.size(),
                   0);

        const QList<CaptionPcmChunk> chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        QCOMPARE(int(chunks.first().pcm16.size()), 640);
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        for (int index = 0; index < 160; ++index) {
            QCOMPARE(samples[index], qint16(100 + index));
            QCOMPARE(samples[160 + index], qint16(1000 + index));
        }
        QCOMPARE(mixer.droppedUs(), quint64(0));
    }

    void mixerAbandonsAMissingFrameHalfAtTheDeadline()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };

        const QVector<qint16> half = constantSamples(160, 111);
        mixer.push(QStringLiteral("a"), 1, half.constData(), half.size(), 0);
        pushFrameRun(mixer, QStringLiteral("a"), 1, 1, 8, 222);

        const QList<CaptionPcmChunk> chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QVERIFY(chunks.first().gapBefore);
        QCOMPARE(chunks.first().startUs, qint64(20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 8 * CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(222));
        QCOMPARE(mixer.droppedUs(), quint64(10 * 1000));
        QCOMPARE(mixer.pendingSamples(), quint64(0));
    }

    void mixerDropsTheOldestFrameByMediaTimeOnOverflow()
    {
        CaptionAudioMixer mixer;
        pushRamp(mixer, QStringLiteral("a"), 1, 1, 750, 1);
        QCOMPARE(mixer.pendingSamples(), quint64(750 * 320));
        QCOMPARE(mixer.droppedUs(), quint64(0));

        const QVector<qint16> delayed = constantSamples(320, 9999);
        mixer.push(QStringLiteral("a"), 1, delayed.constData(),
                   delayed.size(), 0);

        QCOMPARE(mixer.pendingSamples(), quint64(750 * 320));
        QCOMPARE(mixer.framesAllocated(), quint64(750));
        QCOMPARE(mixer.droppedUs(), quint64(20 * 1000));
        QVERIFY(mixer.gap());

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 20 * 1000 * 1000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 750 * CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(1));
        QCOMPARE(samples[750 * 320 - 1], qint16(750));
        QCOMPARE(mixer.pendingSamples(), quint64(0));
    }

    void mixerRemoveTrackDropsItsAudioAndTaints()
    {
        CaptionAudioMixer mixer;
        const QVector<qint16> a = constantSamples(640, 1000);
        const QVector<qint16> b = constantSamples(640, 500);
        mixer.push(QStringLiteral("a"), 1, a.constData(), a.size(), 0);
        mixer.push(QStringLiteral("b"), 1, b.constData(), b.size(), 0);

        mixer.removeTrack(QStringLiteral("a"));
        QVERIFY(mixer.takeTainted());
        QVERIFY(!mixer.takeTainted());
        QCOMPARE(mixer.trackCount(), 1);

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QVERIFY(chunks.first().gapBefore);
        QCOMPARE(int(chunks.first().pcm16.size()), 1280);
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(500));
        QCOMPARE(samples[639], qint16(500));
    }

    void mixerAlignsStaggeredTracksByTime()
    {
        CaptionAudioMixer mixer;
        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 3, 1000);
        pushFrameRun(mixer, QStringLiteral("b"), 1, 2, 3, 2000);

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 5 * CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));

        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        constexpr int kFrame = CaptionAudioMixer::kFrameSamples;
        QCOMPARE(samples[0 * kFrame], qint16(1000));
        QCOMPARE(samples[1 * kFrame], qint16(1000));
        QCOMPARE(samples[2 * kFrame], qint16(3000));
        QCOMPARE(samples[3 * kFrame], qint16(2000));
        QCOMPARE(samples[4 * kFrame], qint16(2000));
        QCOMPARE(mixer.pendingSamples(), quint64(0));
    }

    void mixerKeepsRealHeadTimingAfterDrainAndOverflow()
    {
        CaptionAudioMixer mixer;
        pushRamp(mixer, QStringLiteral("a"), 1, 0, 2, 11);
        QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        const auto *first =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(first[0], qint16(11));
        QCOMPARE(mixer.pendingSamples(), quint64(0));

        pushRamp(mixer, QStringLiteral("a"), 1, 10, 1000, 11);
        QCOMPARE(mixer.pendingSamples(), quint64(750 * 320));
        QCOMPARE(mixer.droppedUs(), quint64(5 * 1000 * 1000));
        QVERIFY(mixer.gap());

        chunks = mixer.take(CaptionStreamId{ 1, 1, 1 }, 20 * 1000 * 1000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(260 * 20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 750 * CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
        const auto *second =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(second[0], qint16(261));
        QCOMPARE(mixer.pendingSamples(), quint64(0));
    }

    void mixerRejectsARemovedTracksOldGeneration()
    {
        CaptionAudioMixer mixer;
        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 1, 1000);
        pushFrameRun(mixer, QStringLiteral("b"), 1, 0, 1, 500);
        mixer.removeTrack(QStringLiteral("a"));
        QVERIFY(mixer.takeTainted());

        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 1, 2000);
        QCOMPARE(mixer.trackCount(), 1);

        pushFrameRun(mixer, QStringLiteral("a"), 2, 0, 1, 2000);
        QCOMPARE(mixer.trackCount(), 2);

        const QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(2500));
    }

    void mixerRetiresATrackBeforeItsFirstCallback()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };
        mixer.beginStream(id);
        mixer.removeTrack(QStringLiteral("peer"), 3);

        const QVector<qint16> frame = constantSamples(320, 1000);
        mixer.push(id, QStringLiteral("peer"), 3, frame.constData(),
                   frame.size(), 0);
        QCOMPARE(mixer.pendingSamples(), quint64(0));
        QCOMPARE(mixer.trackCount(), 0);

        mixer.push(id, QStringLiteral("peer"), 4, frame.constData(),
                   frame.size(), 0);
        QCOMPARE(mixer.pendingSamples(), quint64(320));
        QCOMPARE(mixer.trackCount(), 1);
    }

    void mixerRejectsSamplesBehindTheDrainedPosition()
    {
        CaptionAudioMixer mixer;
        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 1, 100);
        QList<CaptionPcmChunk> chunks =
            mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        const auto *first =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(first[0], qint16(100));

        pushFrameRun(mixer, QStringLiteral("b"), 1, 0, 1, 9000);
        pushFrameRun(mixer, QStringLiteral("a"), 1, 1, 1, 200);
        pushFrameRun(mixer, QStringLiteral("b"), 1, 1, 1, 300);

        chunks = mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
        const auto *next =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(next[0], qint16(500));

        mixer.clear();
        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 1, 700);
        chunks = mixer.take(CaptionStreamId{ 1, 1, 1 }, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));
        const auto *reset =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(reset[0], qint16(700));
    }

    void mixerClipsAPrefixThatCrossesTheDrainBoundary()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };
        pushFrameRun(mixer, QStringLiteral("a"), 1, 0, 1, 100);
        QList<CaptionPcmChunk> chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(0));

        QVector<qint16> delayed(CaptionAudioMixer::kFrameSamples * 2, 700);
        for (int index = 0; index < CaptionAudioMixer::kFrameSamples; ++index)
            delayed[index] = 900;
        mixer.push(QStringLiteral("a"), 1, delayed.constData(),
                   delayed.size(), 0);

        QCOMPARE(mixer.droppedUs(), quint64(20 * 1000));
        QVERIFY(mixer.gap());
        QCOMPARE(mixer.pendingSamples(),
                 quint64(CaptionAudioMixer::kFrameSamples));

        chunks = mixer.take(id, 250000);
        QCOMPARE(chunks.size(), 1);
        QCOMPARE(chunks.first().startUs, qint64(20000));
        QCOMPARE(int(chunks.first().pcm16.size()),
                 CaptionAudioMixer::kFrameSamples * int(sizeof(qint16)));
        const auto *samples =
            reinterpret_cast<const qint16 *>(chunks.first().pcm16.constData());
        QCOMPARE(samples[0], qint16(700));
        QCOMPARE(samples[CaptionAudioMixer::kFrameSamples - 1], qint16(700));
    }

    void mixerBoundsSparseFragmentsWhileKeepingNewestAudio()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 1, 1, 1 };
        for (int index = 0; index < 1000; ++index) {
            const qint16 sample = qint16(index);
            mixer.push(QStringLiteral("a"), 1, &sample, 1,
                       qint64(index) * 2 * 20000);
        }
        QCOMPARE(mixer.retainedFrames(), quint64(750));
        QCOMPARE(mixer.pendingSamples(), quint64(750));

        const QVector<qint16> newest =
            constantSamples(CaptionAudioMixer::kFrameSamples, 4321);
        mixer.push(QStringLiteral("a"), 1, newest.constData(), newest.size(),
                   4000 * 20000);
        QCOMPARE(mixer.retainedFrames(), quint64(750));

        bool sawNewest = false;
        for (int drain = 0; drain < 10 && mixer.pendingSamples() > 0; ++drain) {
            const QList<CaptionPcmChunk> chunks =
                mixer.take(id, 20 * 1000 * 1000);
            if (chunks.isEmpty())
                break;
            for (const CaptionPcmChunk &chunk : chunks) {
                const auto *samples = reinterpret_cast<const qint16 *>(
                    chunk.pcm16.constData());
                for (int index = 0; index < chunk.pcm16.size() / 2; ++index) {
                    if (samples[index] == qint16(4321))
                        sawNewest = true;
                }
            }
        }
        QVERIFY(sawNewest);
        QVERIFY(mixer.droppedUs() > 0);
    }

    void mixerIsSafeUnderConcurrentPushAndDrain()
    {
        CaptionAudioMixer mixer;
        const CaptionStreamId id{ 5, 5, 5 };
        constexpr int kThreads = 4;
        constexpr int kFrames = 100;

        std::atomic<int> pushedFrames{ 0 };
        std::atomic<bool> done{ false };
        std::thread drainer([&mixer, &pushedFrames, &done, id] {
            int drained = 0;
            while (!done.load()) {
                if (pushedFrames.load() < (drained + 1) * kThreads) {
                    std::this_thread::yield();
                    continue;
                }
                if (mixer.take(id, 20000).isEmpty()) {
                    std::this_thread::yield();
                    continue;
                }
                ++drained;
            }
        });

        std::barrier sync(kThreads);
        std::vector<std::thread> pushers;
        for (int thread = 0; thread < kThreads; ++thread) {
            pushers.emplace_back([&mixer, &sync, &pushedFrames, thread] {
                const QString key = QStringLiteral("track%1").arg(thread);
                const QVector<qint16> frame =
                    constantSamples(320, qint16(100 + thread));
                for (int frameIndex = 0; frameIndex < kFrames; ++frameIndex) {
                    mixer.push(key, 1, frame.constData(), frame.size(),
                               frameIndex * 20000);
                    sync.arrive_and_wait();
                    pushedFrames.fetch_add(1);
                }
            });
        }
        for (std::thread &pusher : pushers)
            pusher.join();
        done = true;
        drainer.join();

        while (mixer.pendingUs() > 0) {
            if (mixer.take(id, 250000).isEmpty())
                break;
        }
        QCOMPARE(mixer.pendingSamples(), quint64(0));
        QCOMPARE(mixer.droppedUs(), quint64(0));
        QCOMPARE(mixer.consumedSamples(),
                 quint64(kThreads * kFrames * 320));
    }

    void sustainedFeedKeepsUpWithTheDrainTimer()
    {
        CaptionFixture fixture;
        fixture.startReady();
        fixture.run();
        const CaptionStreamId id = fixture.recognizer.startedId();
        CaptionAudioMixer *mixer = fixture.controller.mixer();
        constexpr qint64 kDrainUs = 250 * 1000;

        qint64 frameIndex = 0;
        for (int tick = 0; tick < 40; ++tick) {
            const int frames = (tick % 2 == 0) ? 12 : 13;
            for (int frame = 0; frame < frames; ++frame) {
                pushFrameRun(*mixer, QStringLiteral("peer"), 1,
                             frameIndex + frame, 1, qint16(500));
            }
            frameIndex += frames;
            const QList<CaptionPcmChunk> chunks = mixer->take(id, kDrainUs);
            for (const CaptionPcmChunk &chunk : chunks)
                fixture.recognizer.feed(chunk);
            QCOMPARE(mixer->pendingSamples(), quint64(0));
            QCOMPARE(mixer->droppedUs(), quint64(0));
        }
        QCOMPARE(fixture.recognizer.fedSamples,
                 frameIndex * CaptionAudioMixer::kFrameSamples);
    }

    void modelKeepsTwoHundredSegments()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        for (int index = 0; index < 250; ++index) {
            model.append(segmentFor(id, quint64(index),
                                    QString::number(index), true,
                                    qint64(index) * 100));
        }
        QCOMPARE(model.rowCount(), 200);
        QCOMPARE(model.segments().first().sequence, quint64(50));
        QCOMPARE(model.segments().last().sequence, quint64(249));
    }

    void modelEvictsBeyondTwoMinutes()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        for (int index = 0; index < 14; ++index) {
            model.append(segmentFor(id, quint64(index),
                                    QString::number(index), true,
                                    qint64(index) * 10000));
        }
        QCOMPARE(model.rowCount(), 13);
        QCOMPARE(model.segments().first().startMs, qint64(10000));
        QCOMPARE(model.segments().last().startMs, qint64(130000));
    }

    void modelEvictsAnUntimedFirstRowAndTheOlderTimedRow()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("untimed"), true));
        model.append(
            segmentFor(id, 2, QStringLiteral("older timed"), true, 0));
        model.append(
            segmentFor(id, 3, QStringLiteral("newer timed"), true, 130000));

        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.segments().first().sequence, quint64(3));
    }

    void modelNewestUntimedRowDoesNotRewindTheHistoryBound()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("untimed"), true));
        model.append(segmentFor(id, 2, QStringLiteral("timed"), true, 0));
        model.append(
            segmentFor(id, 3, QStringLiteral("newer timed"), true, 130000));
        model.append(
            segmentFor(id, 4, QStringLiteral("untimed newest"), true));

        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.segments().first().sequence, quint64(3));
        QCOMPARE(model.segments().last().sequence, quint64(4));
    }

    void modelKeepsTheHistoryClockAcrossARecognizerRestart()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("untimed"), true));
        model.append(segmentFor(id, 2, QStringLiteral("before"), true, 0));
        model.append(
            segmentFor(id, 3, QStringLiteral("late"), true, 130000));
        model.append(
            segmentFor(id, 4, QStringLiteral("restarted"), true, 0));

        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.segments().first().sequence, quint64(3));
        QCOMPARE(model.segments().last().sequence, quint64(4));
    }

    void modelExpiresTheFinalRowDuringIdle()
    {
        CallCaptionModel model;
        qint64 now = 0;
        model.setRetentionClock([&now] { return now; });
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("only"), true, 0));
        QCOMPARE(model.rowCount(), 1);

        now = CallCaptionModel::kMaxHistoryMs + 1;
        model.expire();
        QCOMPARE(model.rowCount(), 0);
    }

    void modelClockResetDoesNotRewindHistory()
    {
        CallCaptionModel model;
        qint64 now = 100000;
        model.setRetentionClock([&now] { return now; });
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("first"), true, 0));
        now = 0;
        model.append(segmentFor(id, 2, QStringLiteral("second"), true, 0));
        QCOMPARE(model.rowCount(), 2);

        now = 100000 + CallCaptionModel::kMaxHistoryMs + 1;
        model.expire();
        QCOMPARE(model.rowCount(), 0);
    }

    void modelExpiresAheadMediaOnTheLocalClock()
    {
        CallCaptionModel model;
        qint64 now = 0;
        model.setRetentionClock([&now] { return now; });
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(
            segmentFor(id, 1, QStringLiteral("ahead"), true, 1000000));
        model.append(
            segmentFor(id, 2, QStringLiteral("restart"), true, 0));
        QCOMPARE(model.rowCount(), 2);

        now = 119999;
        model.expire();
        QCOMPARE(model.rowCount(), 2);
        now = 120001;
        model.expire();
        QCOMPARE(model.rowCount(), 0);
    }

    void modelRevisesAProvisionalRowInPlace()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("first"), true, 0));

        model.append(segmentFor(id, 2, QStringLiteral("hel"), false, 1000));
        QCOMPARE(model.rowCount(), 2);

        model.append(segmentFor(id, 2, QStringLiteral("hello"), false, 1000));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.segments().at(1).text, QStringLiteral("hello"));

        model.append(
            segmentFor(id, 2, QStringLiteral("hello world"), true, 1000));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.segments().at(1).text, QStringLiteral("hello world"));
        QVERIFY(model.segments().at(1).final);
    }

    void modelRevisionRefreshesTheSpanAndEvictsExpiredRows()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("older final"), true, 0));
        model.append(
            segmentFor(id, 2, QStringLiteral("partial"), false, 1000));
        QCOMPARE(model.rowCount(), 2);

        model.append(segmentFor(id, 2, QStringLiteral("revised beyond window"),
                                false, 129000));

        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.segments().first().sequence, quint64(2));
        QCOMPARE(model.segments().first().text,
                 QStringLiteral("revised beyond window"));
        QCOMPARE(model.segments().first().startMs, qint64(129000));
    }

    void modelClearRemovesEveryRow()
    {
        CallCaptionModel model;
        const CaptionStreamId id{ 1, 1, 1 };
        model.append(segmentFor(id, 1, QStringLiteral("one"), true, 0));
        model.clear();
        QCOMPARE(model.rowCount(), 0);
    }
};

QTEST_GUILESS_MAIN(CallCaptionControllerTest)
#include "CallCaptionControllerTest.moc"
