#include "app/GuiStallTracer.h"
#include "app/ResourcePolicy.h"
#include "app/ResourceTrace.h"
#include "app/WorkPermits.h"

#include <QCoreApplication>
#include <QList>
#include <QTest>

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

using lightning::ResourcePolicy;
using lightning::WorkPermits;

namespace {

constexpr int kPreviewCount = 12;
constexpr int kSaveId = 1;
constexpr int kFirstPreviewId = 100;

class FakePool
{
public:
    explicit FakePool(WorkPermits &permits)
        : m_permits(permits)
    {
    }

    quint64 submit(int id, bool interactive = false)
    {
        return m_permits.request(
            interactive, [this, id](WorkPermits::Permit permit) {
                m_started.append(id);
                m_held.append({id, std::make_shared<WorkPermits::Permit>(
                                      std::move(permit))});
            });
    }

    bool started(int id) const
    {
        return m_started.contains(id);
    }

    bool completed(int id) const
    {
        return m_completed.contains(id);
    }

    int completedCount() const { return m_completed.size(); }

    std::shared_ptr<WorkPermits::Permit> take(int id)
    {
        for (int i = 0; i < m_held.size(); ++i) {
            if (m_held.at(i).first == id)
                return m_held.takeAt(i).second;
        }
        return {};
    }

    bool finish(int id)
    {
        auto permit = take(id);
        if (!permit)
            return false;
        permit->release();
        m_completed.append(id);
        return true;
    }

    void finishAll()
    {
        while (!m_held.isEmpty())
            finish(m_held.first().first);
    }

    QList<int> heldIds() const
    {
        QList<int> ids;
        for (const auto &job : m_held)
            ids.append(job.first);
        return ids;
    }

private:
    WorkPermits &m_permits;
    QList<int> m_started;
    QList<int> m_completed;
    QList<QPair<int, std::shared_ptr<WorkPermits::Permit>>> m_held;
};

struct WorkloadOutcome
{
    int optionalStartedBeforeSave = 0;
    int optionalCompleted = 0;
    bool saveStarted = false;
    bool saveFinished = false;
};

WorkloadOutcome runWorkload(bool interacting, bool callActive)
{
    ResourcePolicy policy;
    policy.setCoalesceDelayMs(0);
    policy.setInteracting(interacting);
    policy.setCallActive(callActive);
    auto permits = policy.workPermits();
    FakePool pool(*permits);

    for (int i = 0; i < kPreviewCount; ++i)
        pool.submit(kFirstPreviewId + i);

    WorkloadOutcome outcome;
    outcome.optionalStartedBeforeSave = pool.heldIds().size();
    pool.submit(kSaveId, true);
    outcome.saveStarted = pool.started(kSaveId);
    pool.finish(kSaveId);
    outcome.saveFinished = pool.completed(kSaveId);

    policy.setInteracting(false);
    policy.setCallActive(false);
    pool.finishAll();

    for (int i = 0; i < kPreviewCount; ++i) {
        if (pool.completed(kFirstPreviewId + i))
            ++outcome.optionalCompleted;
    }
    return outcome;
}

}

class ResourceWorkloadTest : public QObject
{
    Q_OBJECT

private slots:
    void saveAsStartsAheadOfQueuedPreviewsDuringInteraction()
    {
        resourcetrace::resetForTest();
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(0);
        policy.setInteracting(true);

        const auto permits = policy.workPermits();
        QCOMPARE(permits->optionalLimit(), 0);
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldScroll));

        FakePool pool(*permits);
        for (int i = 0; i < kPreviewCount; ++i)
            pool.submit(kFirstPreviewId + i);
        QCOMPARE(pool.heldIds().size(), 0);

        pool.submit(kSaveId, true);
        QCOMPARE(pool.heldIds(), QList<int>{kSaveId});
        QVERIFY(pool.finish(kSaveId));
        QCOMPARE(pool.heldIds().size(), 0);

        policy.setInteracting(false);
        QCOMPARE(permits->optionalLimit(), 1);
        pool.finishAll();
        QCOMPARE(pool.completedCount(), kPreviewCount + 1);
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
        QCOMPARE(resourcetrace::optionalQueued(), kPreviewCount);
        QCOMPARE(resourcetrace::optionalCompleted(), kPreviewCount);
    }

    void callHoldKeepsTheSameSavePriorityWithoutStarvingPreviews()
    {
        resourcetrace::resetForTest();
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(0);
        policy.setCallActive(true);

        const auto permits = policy.workPermits();
        QCOMPARE(permits->optionalLimit(), 0);
        QCOMPARE(policy.indexHoldBits(),
                 quint32(ResourcePolicy::kIndexHoldCall));

        FakePool pool(*permits);
        for (int i = 0; i < kPreviewCount; ++i)
            pool.submit(kFirstPreviewId + i);
        QCOMPARE(pool.heldIds().size(), 0);

        pool.submit(kSaveId, true);
        QCOMPARE(pool.heldIds(), QList<int>{kSaveId});
        QVERIFY(pool.finish(kSaveId));

        policy.setCallActive(false);
        QCOMPARE(permits->optionalLimit(), 1);
        pool.finishAll();

        for (int i = 0; i < kPreviewCount; ++i)
            QVERIFY2(pool.completed(kFirstPreviewId + i),
                     "a queued preview was lost after the call hold ended");
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
    }

    void heldAndIdleRunsCompleteTheSameWork()
    {
        resourcetrace::resetForTest();
        const WorkloadOutcome idle = runWorkload(false, false);
        const WorkloadOutcome interaction = runWorkload(true, false);
        const WorkloadOutcome call = runWorkload(false, true);

        // Counts, not wall-clock: the held runs admit no optional work before
        // the save, and both still finish every preview afterwards.
        QCOMPARE(interaction.optionalStartedBeforeSave, 0);
        QCOMPARE(call.optionalStartedBeforeSave, 0);
        QVERIFY(idle.optionalStartedBeforeSave <= 1);
        for (const WorkloadOutcome &outcome : {idle, interaction, call}) {
            QVERIFY(outcome.saveStarted);
            QVERIFY(outcome.saveFinished);
            QCOMPARE(outcome.optionalCompleted, kPreviewCount);
        }
    }

    void aCallInterruptingTheWorkloadResumesEveryQueuedPreview()
    {
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(0);
        const auto permits = policy.workPermits();
        FakePool pool(*permits);

        for (int i = 0; i < 6; ++i)
            pool.submit(kFirstPreviewId + i);
        QCOMPARE(pool.heldIds(), QList<int>{kFirstPreviewId});

        policy.setCallActive(true);
        QCOMPARE(permits->optionalLimit(), 0);
        QVERIFY(pool.finish(kFirstPreviewId));
        QCOMPARE(pool.heldIds().size(), 0);

        pool.submit(kSaveId, true);
        QVERIFY(pool.finish(kSaveId));

        policy.setCallActive(false);
        QCOMPARE(permits->optionalLimit(), 1);
        pool.finishAll();

        for (int i = 1; i < 6; ++i)
            QVERIFY(pool.completed(kFirstPreviewId + i));
        QCOMPARE(pool.completedCount(), 7);
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
    }

    void rapidFocusChangesKeepAdmissionConsistentAndDrainTheQueue()
    {
        ResourcePolicy policy;
        policy.setCoalesceDelayMs(0);
        const auto permits = policy.workPermits();

        for (int i = 0; i < 64; ++i) {
            policy.setWindowActive(i % 2 == 0);
            policy.setWindowHidden(i % 3 == 0);
            policy.setInteracting(i % 5 == 0);
            QCOMPARE(permits->optionalLimit(),
                     policy.optionalPrepPermits());
        }

        policy.setWindowActive(true);
        policy.setWindowHidden(false);
        policy.setInteracting(false);
        QCOMPARE(policy.holds(), 0u);
        QCOMPARE(permits->optionalLimit(), 1);

        FakePool pool(*permits);
        for (int i = 0; i < 7; ++i)
            pool.submit(kFirstPreviewId + i);
        pool.finishAll();
        QCOMPARE(pool.completedCount(), 7);
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
    }

    void shutdownDropsQueuedWorkAndInvalidatesOutstandingPermits()
    {
        auto permits = std::make_shared<WorkPermits>();
        permits->setOptionalLimit(1);
        FakePool pool(*permits);
        pool.submit(kFirstPreviewId);
        pool.submit(kFirstPreviewId + 1);
        pool.submit(kFirstPreviewId + 2);
        QCOMPARE(permits->optionalActive(), 1);
        QCOMPARE(permits->optionalQueued(), 2);

        auto held = pool.take(kFirstPreviewId);
        QVERIFY(held);
        QVERIFY(held->valid());

        permits->shutdown();
        QVERIFY(permits->stopped());
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);
        QVERIFY(!held->valid());

        permits->setOptionalLimit(4);
        QCoreApplication::processEvents();
        QCOMPARE(pool.heldIds().size(), 0);
        QCOMPARE(pool.completedCount(), 0);

        bool lateRun = false;
        QCOMPARE(permits->request(false,
                                  [&](WorkPermits::Permit) { lateRun = true; }),
                 quint64(0));
        QCoreApplication::processEvents();
        QVERIFY(!lateRun);

        held->release();
        QVERIFY(!held->valid());
        permits.reset();
    }

    void destroyingThePolicyStopsItsOutstandingPermits()
    {
        std::shared_ptr<WorkPermits> permits;
        std::shared_ptr<WorkPermits::Permit> active;
        bool queuedRan = false;
        {
            auto policy = std::make_unique<ResourcePolicy>();
            permits = policy->workPermits();
            permits->setOptionalLimit(1);
            permits->request(false, [&](WorkPermits::Permit permit) {
                active = std::make_shared<WorkPermits::Permit>(
                    std::move(permit));
            });
            permits->request(false,
                             [&](WorkPermits::Permit) { queuedRan = true; });
            QCOMPARE(permits->optionalQueued(), 1);
            QVERIFY(active);
            QVERIFY(active->valid());
        }

        QVERIFY(permits->stopped());
        QVERIFY(!active->valid());
        QCOMPARE(permits->optionalActive(), 0);
        QCOMPARE(permits->optionalQueued(), 0);

        permits->setOptionalLimit(5);
        QCoreApplication::processEvents();
        QVERIFY2(!queuedRan, "queued work ran after its policy was destroyed");
        active->release();
    }

    void destroyingPermitsInvalidatesAPermitStillHeldElsewhere()
    {
        std::shared_ptr<WorkPermits::Permit> held;
        {
            WorkPermits permits;
            permits.setOptionalLimit(1);
            permits.request(false, [&](WorkPermits::Permit permit) {
                held = std::make_shared<WorkPermits::Permit>(
                    std::move(permit));
            });
            QVERIFY(held);
            QVERIFY(held->valid());
        }
        QVERIFY(!held->valid());
        held->release();
    }

    void shutdownReleasesCapturedPermitsOutsideTheStateLock()
    {
        WorkPermits permits;
        std::shared_ptr<WorkPermits::Permit> active;
        permits.request(false, [&](WorkPermits::Permit permit) {
            active = std::make_shared<WorkPermits::Permit>(std::move(permit));
        });
        bool queuedRan = false;
        permits.request(false, [active, &queuedRan](WorkPermits::Permit) {
            queuedRan = true;
        });
        active.reset();
        permits.shutdown();
        QVERIFY(!queuedRan);
        QCOMPARE(permits.optionalActive(), 0);
        QCOMPARE(permits.optionalQueued(), 0);
    }

    void cancellingQueuedWorkReleasesItsCapturesOutsideTheStateLock()
    {
        WorkPermits permits;
        std::shared_ptr<WorkPermits::Permit> active;
        permits.request(false, [&](WorkPermits::Permit permit) {
            active = std::make_shared<WorkPermits::Permit>(std::move(permit));
        });
        const quint64 queued = permits.request(false, [active](WorkPermits::Permit) {});
        active.reset();
        permits.cancel(queued);
        QCOMPARE(permits.optionalActive(), 0);
        QCOMPARE(permits.optionalQueued(), 0);
    }

    void queueLatencyIncludesTheOwnerThreadDispatchWait()
    {
        resourcetrace::resetForTest();
        std::atomic<qint64> now{10000000};
        WorkPermits permits([&now] { return now.load(); });
        std::shared_ptr<WorkPermits::Permit> active;
        permits.request(false, [&](WorkPermits::Permit permit) {
            active = std::make_shared<WorkPermits::Permit>(std::move(permit));
        });
        bool queuedRan = false;
        permits.request(false, [&](WorkPermits::Permit) { queuedRan = true; });
        now.store(20000000);
        std::thread worker([&active] { active.reset(); });
        worker.join();
        QVERIFY(!queuedRan);
        QCOMPARE(resourcetrace::lastQueueMs(), qint64(0));
        now.store(70000000);
        QCoreApplication::processEvents();
        QVERIFY(queuedRan);
        QCOMPARE(resourcetrace::lastQueueMs(), qint64(60));
        QCOMPARE(resourcetrace::maxQueueMs(), qint64(60));
    }

    void shutdownDropsAGrantAlreadyPostedByAWorker()
    {
        WorkPermits permits;
        std::shared_ptr<WorkPermits::Permit> active;
        permits.request(false, [&](WorkPermits::Permit permit) {
            active = std::make_shared<WorkPermits::Permit>(std::move(permit));
        });
        bool queuedRan = false;
        permits.request(false, [&](WorkPermits::Permit) { queuedRan = true; });
        std::thread worker([&active] { active.reset(); });
        worker.join();
        permits.shutdown();
        QCoreApplication::processEvents();
        QVERIFY(!queuedRan);
        QCOMPARE(permits.optionalActive(), 0);
        QCOMPARE(permits.optionalQueued(), 0);
    }

    void resourceTraceAloneEnablesTheStallCollector()
    {
        QVERIFY(resourcetrace::enabled());
        QCOMPARE(qgetenv("LIGHTNING_GUI_STALL_TRACE"), QByteArray("0"));
        QVERIFY(stalltrace::enabled());
    }

    void theTraceReportsCountsAndDurationsOnly()
    {
        resourcetrace::resetForTest();
        {
            WorkPermits permits;
            permits.setOptionalLimit(0);
            QList<std::shared_ptr<WorkPermits::Permit>> held;
            for (int i = 0; i < 3; ++i) {
                permits.request(false, [&](WorkPermits::Permit permit) {
                    held.append(std::make_shared<WorkPermits::Permit>(
                        std::move(permit)));
                });
            }
            QCOMPARE(resourcetrace::optionalRequests(), 3);
            QCOMPARE(resourcetrace::optionalQueued(), 3);
            QCOMPARE(resourcetrace::optionalCompleted(), 0);

            permits.setOptionalLimit(1);
            while (!held.isEmpty())
                held.takeFirst()->release();

            QCOMPARE(resourcetrace::optionalCompleted(), 3);
            QVERIFY(resourcetrace::lastQueueMs() >= 0);
            QVERIFY(resourcetrace::maxQueueMs()
                    >= resourcetrace::lastQueueMs());
        }

        resourcetrace::noteGuiStall(37);
        QCOMPARE(resourcetrace::guiStalls(), 1);
        QCOMPARE(resourcetrace::lastGuiStallMs(), qint64(37));

        const QString line = resourcetrace::summaryLine(0, 0);
        QVERIFY(line.contains(QStringLiteral("optional_completed=3")));
        QVERIFY(line.contains(QStringLiteral("gui_stalls=1")));
        QVERIFY(line.contains(QStringLiteral("gui_last_stall_ms=37")));
        QVERIFY(!line.contains(QLatin1Char('/')));
        QVERIFY(!line.contains(QLatin1Char('$')));
    }
};

QTEST_GUILESS_MAIN(ResourceWorkloadTest)
#include "ResourceWorkloadTest.moc"
