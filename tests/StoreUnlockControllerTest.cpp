#include "app/RoomKeyExportController.h"
#include "app/StoreUnlockController.h"
#include "storage/PassphraseSecretStore.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHash>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <atomic>
#include <memory>

namespace {

const QString kPassphrase = QStringLiteral("correct horse battery staple");
const QString kNewPassphrase = QStringLiteral("purple kettle tolls at dawn");

class FakeBackend final : public StoreUnlockBackend
{
public:
    struct Shared {
        bool available = true;
        bool exists = false;
        std::atomic<bool> unlocked{false};
        QString passphrase;
        std::atomic<int> enrollCalls{0};
        std::atomic<int> unlockCalls{0};
        std::atomic<int> changeCalls{0};
        std::atomic<int> lockCalls{0};
        std::atomic<int> completions{0};
        std::atomic<bool> hold{false};
        QSemaphore gate;
        QThread *workerThread = nullptr;
    };

    std::shared_ptr<Shared> state = std::make_shared<Shared>();

    bool isAvailable() const override { return state->available; }
    bool vaultExists() const override { return state->exists; }
    bool isUnlocked() const override { return state->unlocked; }

    void waitIfHeld()
    {
        state->workerThread = QThread::currentThread();
        if (state->hold.load())
            state->gate.acquire();
    }

    bool enroll(const QString &passphrase, QString *error) override
    {
        ++state->enrollCalls;
        waitIfHeld();
        ++state->completions;
        if (state->exists) {
            if (error)
                *error = QStringLiteral("a passphrase vault already exists for this account");
            return false;
        }
        if (passphrase.isEmpty()) {
            if (error)
                *error = QStringLiteral("the passphrase is empty");
            return false;
        }
        state->passphrase = passphrase;
        state->exists = true;
        state->unlocked = true;
        return true;
    }

    bool unlock(const QString &passphrase, QString *error) override
    {
        ++state->unlockCalls;
        waitIfHeld();
        ++state->completions;
        if (!state->exists) {
            if (error)
                *error = QStringLiteral("no passphrase vault exists for this account");
            return false;
        }
        if (passphrase != state->passphrase) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        state->unlocked = true;
        return true;
    }

    bool changePassphrase(const QString &oldPassphrase,
                          const QString &newPassphrase,
                          QString *error) override
    {
        ++state->changeCalls;
        waitIfHeld();
        ++state->completions;
        if (!state->exists || oldPassphrase != state->passphrase) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        state->passphrase = newPassphrase;
        state->unlocked = true;
        return true;
    }

    void lockAndDiscard() override
    {
        ++state->lockCalls;
        state->unlocked = false;
    }
};

class FakeVaultCodec final : public PassphraseVaultCodec
{
public:
    std::atomic<bool> holdRead{false};
    std::atomic<int> reads{0};
    QSemaphore readGate;

    bool isAvailable() const override { return true; }

    bool read(const QString &path, const QString &passphrase,
              const Account &account, QHash<QString, QString> *out,
              QString *error) override
    {
        ++reads;
        if (holdRead.load())
            readGate.acquire();
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (!document.isObject()) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        const QJsonObject object = document.object();
        if (object.value(QStringLiteral("recordId")).toString() != account.recordId
            || object.value(QStringLiteral("userId")).toString() != account.userId
            || object.value(QStringLiteral("providerIdentity")).toString()
                   != account.providerIdentity
            || object.value(QStringLiteral("passphrase")).toString() != passphrase) {
            if (error)
                *error = QStringLiteral("wrong-passphrase");
            return false;
        }
        if (out) {
            out->clear();
            const QJsonObject secrets = object.value(QStringLiteral("secrets")).toObject();
            for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it)
                out->insert(it.key(), it.value().toString());
        }
        return true;
    }

    bool write(const QString &path, const QString &passphrase,
               const Account &account,
               const QHash<QString, QString> &secrets,
               QString *error) override
    {
        QJsonObject secretObject;
        for (auto it = secrets.constBegin(); it != secrets.constEnd(); ++it)
            secretObject.insert(it.key(), it.value());
        QJsonObject object;
        object.insert(QStringLiteral("passphrase"), passphrase);
        object.insert(QStringLiteral("recordId"), account.recordId);
        object.insert(QStringLiteral("userId"), account.userId);
        object.insert(QStringLiteral("providerIdentity"), account.providerIdentity);
        object.insert(QStringLiteral("secrets"), secretObject);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error)
                *error = QStringLiteral("write-failed");
            return false;
        }
        file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
        file.close();
        return file.error() == QFileDevice::NoError;
    }

    QString kind() const override
    {
        return QString::fromLatin1(kPassphraseVaultBackendKind);
    }
};

class Fixture
{
public:
    StoreUnlockController controller;
    QSignalSpy spy{&controller, &StoreUnlockController::finished};
    FakeBackend *backend = nullptr;

    explicit Fixture(const QString &userId = QStringLiteral("@alice:example.org"))
    {
        auto fake = std::make_unique<FakeBackend>();
        backend = fake.get();
        controller.setBackend(std::move(fake));
        controller.setAccount(userId, 1);
    }

    bool waitFinished()
    {
        const int before = spy.count();
        return QTest::qWaitFor(
                   [this, before] {
                       return spy.count() > before && !controller.busy();
                   },
                   8000);
    }

    bool finishOk()
    {
        return waitFinished() && controller.resultOk() && !controller.busy();
    }
};

} // namespace

class StoreUnlockControllerTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void enrollRunsOffTheGuiThreadAndRefusesDoubleSubmit();
    void wrongPassphraseLeavesTheVaultAloneAndCanRetry();
    void cancelDiscardsTheWorkerResult();
    void cancelThenImmediateRetryWaitsForTheDiscard();
    void cancelledTextIsHonestPerMode();
    void secondCancelLeavesTheEnrollMessageAndBusyStateUntouched();
    void secondCancelLeavesTheChangeMessageUntouched();
    void accountChangeDiscardsTheWorkerResult();
    void sameAccountGenerationBumpDiscardsAndRefreshes();
    void missingProviderNeverStartsAnOperation();
    void localPolicyIsReusedAndWeakInputNeverDispatches();
    void changePassphraseMovesTheVaultToTheNewPassphrase();
    void noSecretAppearsInAQmlProperty();
    void realBackendRewrapsTheSameSecrets();
    void realBackendDiscardLocksTheStore();
};

void StoreUnlockControllerTest::enrollRunsOffTheGuiThreadAndRefusesDoubleSubmit()
{
    Fixture fix;
    fix.backend->state->hold = true;
    QSignalSpy spy(&fix.controller, &StoreUnlockController::finished);

    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.controller.busy());
    QTRY_COMPARE(fix.backend->state->enrollCalls.load(), 1);
    QVERIFY(!fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(!fix.controller.unlock(kPassphrase));
    QCOMPARE(fix.backend->state->enrollCalls.load(), 1);
    QCOMPARE(fix.backend->state->unlockCalls.load(), 0);

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QVERIFY(spy.wait(8000));
    QCOMPARE(spy.count(), 1);
    QVERIFY(spy.first().at(0).toBool());
    QVERIFY(!fix.controller.busy());
    QVERIFY(fix.controller.resultOk());
    QVERIFY(fix.controller.vaultExists());
    QVERIFY(fix.controller.unlocked());
    QVERIFY(fix.backend->state->workerThread != nullptr);
    QVERIFY(fix.backend->state->workerThread != QThread::currentThread());
}

void StoreUnlockControllerTest::wrongPassphraseLeavesTheVaultAloneAndCanRetry()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    fix.backend->state->unlocked = false;

    QVERIFY(fix.controller.unlock(QStringLiteral("wrong passphrase entirely")));
    QVERIFY(fix.waitFinished());
    QVERIFY(!fix.spy.last().at(0).toBool());
    QVERIFY(!fix.controller.resultOk());
    QVERIFY(fix.controller.resultMessage()
                .contains(QStringLiteral("does not open")));
    QVERIFY(!fix.controller.unlocked());
    QVERIFY(fix.controller.vaultExists());
    QVERIFY(fix.backend->state->exists);
    QCOMPARE(fix.backend->state->passphrase, kPassphrase);

    QVERIFY(fix.controller.unlock(kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlocked());
}

void StoreUnlockControllerTest::cancelDiscardsTheWorkerResult()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    fix.backend->state->unlocked = false;
    fix.controller.setAccount(QStringLiteral("@alice:example.org"), 2);
    fix.backend->state->completions = 0;

    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.unlock(kPassphrase));
    QTRY_COMPARE(fix.backend->state->unlockCalls.load(), 1);

    fix.controller.cancel();
    QVERIFY(fix.controller.busy());
    QVERIFY(!fix.controller.resultOk());
    QVERIFY(fix.controller.resultMessage().contains(QStringLiteral("Cancelled")));

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_COMPARE(fix.backend->state->completions.load(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QVERIFY(!fix.controller.unlocked());
    QVERIFY(!fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);

    QVERIFY(fix.controller.unlock(kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlocked());
    QVERIFY(fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);
}

void StoreUnlockControllerTest::cancelThenImmediateRetryWaitsForTheDiscard()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    fix.backend->state->unlocked = false;
    fix.controller.setAccount(QStringLiteral("@alice:example.org"), 2);
    fix.backend->state->completions = 0;

    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.unlock(kPassphrase));
    QTRY_COMPARE(fix.backend->state->unlockCalls.load(), 1);

    fix.controller.cancel();
    QVERIFY(fix.controller.busy());
    QVERIFY(!fix.controller.unlock(kPassphrase));
    QCOMPARE(fix.backend->state->unlockCalls.load(), 1);

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_COMPARE(fix.backend->state->completions.load(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QVERIFY(!fix.controller.unlocked());
    QVERIFY(!fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);

    QVERIFY(fix.controller.unlock(kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlocked());
    QVERIFY(fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);
}

void StoreUnlockControllerTest::cancelledTextIsHonestPerMode()
{
    const QString unlockText =
        StoreUnlockController::describe(QStringLiteral("cancelled"),
                                        QStringLiteral("unlock"));
    QVERIFY(unlockText.contains(QStringLiteral("locked again")));

    const QString enrollText =
        StoreUnlockController::describe(QStringLiteral("cancelled"),
                                        QStringLiteral("enroll"));
    QVERIFY(enrollText.contains(QStringLiteral("was created")));
    QVERIFY(!enrollText.contains(QStringLiteral("discarded")));

    const QString changeText =
        StoreUnlockController::describe(QStringLiteral("cancelled"),
                                        QStringLiteral("change"));
    QVERIFY(changeText.contains(QStringLiteral("new passphrase")));
    QVERIFY(!changeText.contains(QStringLiteral("discarded")));
}

void StoreUnlockControllerTest::secondCancelLeavesTheEnrollMessageAndBusyStateUntouched()
{
    Fixture fix;
    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QTRY_COMPARE(fix.backend->state->enrollCalls.load(), 1);

    fix.controller.cancel();
    const QString cancelled = fix.controller.resultMessage();
    QVERIFY(cancelled.contains(QStringLiteral("was created")));
    QVERIFY(!cancelled.contains(QStringLiteral("discarded")));
    QVERIFY(fix.controller.busy());

    fix.controller.cancel();
    QCOMPARE(fix.controller.resultMessage(), cancelled);
    QVERIFY(!fix.controller.resultMessage()
                 .contains(QStringLiteral("discarded")));
    QVERIFY(fix.controller.busy());

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);
    QVERIFY(!fix.backend->state->unlocked);
    QVERIFY(!fix.controller.unlocked());
}

void StoreUnlockControllerTest::secondCancelLeavesTheChangeMessageUntouched()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());

    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.changePassphrase(kPassphrase, kNewPassphrase,
                                            kNewPassphrase));
    QTRY_COMPARE(fix.backend->state->changeCalls.load(), 1);

    fix.controller.cancel();
    const QString cancelled = fix.controller.resultMessage();
    QVERIFY(cancelled.contains(QStringLiteral("new passphrase")));
    QVERIFY(!cancelled.contains(QStringLiteral("discarded")));
    QVERIFY(fix.controller.busy());

    fix.controller.cancel();
    QCOMPARE(fix.controller.resultMessage(), cancelled);
    QVERIFY(fix.controller.busy());

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);
    QVERIFY(!fix.backend->state->unlocked);
}

void StoreUnlockControllerTest::accountChangeDiscardsTheWorkerResult()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    fix.backend->state->unlocked = false;
    fix.backend->state->completions = 0;

    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.unlock(kPassphrase));
    QTRY_COMPARE(fix.backend->state->unlockCalls.load(), 1);

    fix.controller.setAccount(QStringLiteral("@bob:example.org"), 2);
    QVERIFY(fix.controller.busy());
    QCOMPARE(fix.controller.accountId(), QStringLiteral("@bob:example.org"));
    QVERIFY(fix.controller.resultMessage().isEmpty());

    QSignalSpy stateSpy(&fix.controller,
                        &StoreUnlockController::stateChanged);
    const int statesBefore = stateSpy.count();
    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_COMPARE(fix.backend->state->completions.load(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QTRY_COMPARE(stateSpy.count(), statesBefore + 1);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QVERIFY(!fix.controller.unlocked());
    QVERIFY(!fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);
}

void StoreUnlockControllerTest::sameAccountGenerationBumpDiscardsAndRefreshes()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlocked());

    fix.backend->state->unlocked = false;
    fix.controller.setAccount(QStringLiteral("@alice:example.org"), 2);
    QVERIFY(!fix.controller.unlocked());
    fix.backend->state->completions = 0;

    const int finishedBefore = fix.spy.count();
    fix.backend->state->hold = true;
    QVERIFY(fix.controller.unlock(kPassphrase));
    QTRY_COMPARE(fix.backend->state->unlockCalls.load(), 1);

    fix.controller.setAccount(QStringLiteral("@alice:example.org"), 3);
    QVERIFY(fix.controller.busy());
    QVERIFY(!fix.controller.unlocked());

    fix.backend->state->hold = false;
    fix.backend->state->gate.release();
    QTRY_COMPARE(fix.backend->state->completions.load(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!fix.controller.busy(), 8000);
    QCOMPARE(fix.spy.count(), finishedBefore);
    QVERIFY(!fix.controller.unlocked());
    QVERIFY(!fix.backend->state->unlocked);
    QCOMPARE(fix.backend->state->lockCalls.load(), 1);

    QVERIFY(fix.controller.unlock(kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlocked());
}

void StoreUnlockControllerTest::missingProviderNeverStartsAnOperation()
{
    Fixture fix;
    fix.backend->state->available = false;
    fix.controller.setAccount(QStringLiteral("@alice:example.org"), 2);
    QVERIFY(!fix.controller.available());
    QVERIFY(!fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(!fix.controller.busy());
    QCOMPARE(fix.backend->state->enrollCalls.load(), 0);
    QVERIFY(fix.controller.resultMessage()
                .contains(QStringLiteral("not available")));

    StoreUnlockController bare;
    bare.setAccount(QStringLiteral("@alice:example.org"), 1);
    QVERIFY(!bare.available());
    QVERIFY(!bare.unlock(kPassphrase));
    QVERIFY(!bare.busy());
}

void StoreUnlockControllerTest::localPolicyIsReusedAndWeakInputNeverDispatches()
{
    Fixture fix;
    const QStringList candidates = {
        QString(),
        QStringLiteral("short"),
        QStringLiteral("password123password123"),
        QStringLiteral("correct horse battery staple"),
    };
    for (const QString &candidate : candidates) {
        QCOMPARE(fix.controller.localProblem(candidate, candidate),
                 RoomKeyExportController::localProblem(candidate, candidate));
    }
    QCOMPARE(fix.controller.localProblem(kPassphrase,
                                         QStringLiteral("a different passphrase")),
             QStringLiteral("mismatch"));

    QVERIFY(!fix.controller.enroll(QStringLiteral("short"),
                                   QStringLiteral("short")));
    QCOMPARE(fix.backend->state->enrollCalls.load(), 0);
    QVERIFY(fix.controller.resultMessage()
                .contains(QStringLiteral("at least")));
    QVERIFY(!fix.controller.enroll(kPassphrase,
                                   QStringLiteral("a different passphrase")));
    QCOMPARE(fix.backend->state->enrollCalls.load(), 0);
    QVERIFY(fix.controller.resultMessage().contains(QStringLiteral("do not match")));
}

void StoreUnlockControllerTest::changePassphraseMovesTheVaultToTheNewPassphrase()
{
    Fixture fix;
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());

    QVERIFY(fix.controller.changePassphrase(QStringLiteral("not the passphrase"),
                                            kNewPassphrase, kNewPassphrase));
    QVERIFY(fix.waitFinished());
    QVERIFY(!fix.controller.resultOk());
    QCOMPARE(fix.backend->state->passphrase, kPassphrase);

    QVERIFY(fix.controller.changePassphrase(kPassphrase, kNewPassphrase,
                                            kNewPassphrase));
    QVERIFY(fix.finishOk());
    QCOMPARE(fix.backend->state->passphrase, kNewPassphrase);

    fix.backend->state->unlocked = false;
    QVERIFY(fix.controller.unlock(kPassphrase));
    QVERIFY(fix.waitFinished());
    QVERIFY(!fix.controller.resultOk());
    QVERIFY(fix.controller.unlock(kNewPassphrase));
    QVERIFY(fix.finishOk());
}

void StoreUnlockControllerTest::noSecretAppearsInAQmlProperty()
{
    const QMetaObject *meta = &StoreUnlockController::staticMetaObject;
    for (int i = 0; i < meta->propertyCount(); ++i) {
        const QString name = QString::fromLatin1(meta->property(i).name()).toLower();
        QVERIFY2(!name.contains(QStringLiteral("passphrase")),
                 qPrintable(name));
        QVERIFY2(!name.contains(QStringLiteral("secret")), qPrintable(name));
        QVERIFY2(!name.contains(QStringLiteral("token")), qPrintable(name));
    }

    Fixture fix;
    const QString distinctiveWrong =
        QStringLiteral("distinctive-wrong-passphrase-9f3b");
    QVERIFY(fix.controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(fix.finishOk());
    QVERIFY(fix.controller.unlock(distinctiveWrong));
    QVERIFY(fix.waitFinished());
    QVERIFY(!fix.controller.resultOk());

    for (int i = 0; i < meta->propertyCount(); ++i) {
        const QMetaProperty property = meta->property(i);
        const QString value = fix.controller.property(property.name()).toString();
        QVERIFY2(!value.contains(distinctiveWrong),
                 qPrintable(QString::fromLatin1(property.name())));
        QVERIFY2(!value.contains(kPassphrase),
                 qPrintable(QString::fromLatin1(property.name())));
    }
}

void StoreUnlockControllerTest::realBackendRewrapsTheSameSecrets()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = QDir(root.path()).filePath(QStringLiteral("alice.vault"));
    const auto makeCodec = []() { return std::make_unique<FakeVaultCodec>(); };
    PassphraseVaultCodec::Account account{
        QStringLiteral("acct-alice"), QStringLiteral("https://matrix.example.org"),
        user, QStringLiteral("LIGHTNINGDEVICE1"), user};
    auto store = std::make_unique<PassphraseSecretStore>(
        path, account, [makeCodec]() { return makeCodec(); });
    PassphraseSecretStore *storePtr = store.get();
    auto codecForRewrap = makeCodec();

    StoreUnlockController controller;
    controller.setBackend(std::make_unique<PassphraseStoreUnlockBackend>(
        std::move(store), std::move(codecForRewrap)));
    controller.setAccount(user, 1);
    QVERIFY(controller.available());
    QVERIFY(!controller.vaultExists());

    QSignalSpy spy(&controller, &StoreUnlockController::finished);
    const auto waitFinished = [&spy, &controller]() {
        const int before = spy.count();
        return QTest::qWaitFor(
                   [&spy, &controller, before] {
                       return spy.count() > before && !controller.busy();
                   },
                   8000);
    };

    QVERIFY(controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(waitFinished());
    QVERIFY(controller.resultOk());
    QVERIFY(controller.vaultExists());

    QVERIFY(storePtr->storeSecret(user, QStringLiteral("accessToken"),
                                  QStringLiteral("access-token-fixture")));
    QVERIFY(storePtr->lock());

    QVERIFY(controller.changePassphrase(
        QStringLiteral("not the passphrase"), kNewPassphrase, kNewPassphrase));
    QVERIFY(waitFinished());
    QVERIFY(!controller.resultOk());

    QVERIFY(controller.changePassphrase(kPassphrase, kNewPassphrase,
                                        kNewPassphrase));
    QVERIFY(waitFinished());
    QVERIFY2(controller.resultOk(), qPrintable(controller.resultMessage()));

    QVERIFY(!storePtr->unlock(kPassphrase));
    QVERIFY2(storePtr->unlock(kNewPassphrase), qPrintable(storePtr->lastError()));
    QCOMPARE(storePtr->readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("access-token-fixture"));
}

void StoreUnlockControllerTest::realBackendDiscardLocksTheStore()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString user = QStringLiteral("@alice:example.org");
    const QString path = QDir(root.path()).filePath(QStringLiteral("alice.vault"));
    FakeVaultCodec *storeCodec = nullptr;
    PassphraseVaultCodec::Account account{
        QStringLiteral("acct-alice"), QStringLiteral("https://matrix.example.org"),
        user, QStringLiteral("LIGHTNINGDEVICE1"), user};
    auto store = std::make_unique<PassphraseSecretStore>(
        path, account, [&storeCodec]() {
            auto codec = std::make_unique<FakeVaultCodec>();
            storeCodec = codec.get();
            return codec;
        });
    PassphraseSecretStore *storePtr = store.get();
    QVERIFY(storeCodec);

    StoreUnlockController controller;
    controller.setBackend(std::make_unique<PassphraseStoreUnlockBackend>(
        std::move(store), std::make_unique<FakeVaultCodec>()));
    controller.setAccount(user, 1);
    QSignalSpy spy(&controller, &StoreUnlockController::finished);
    const auto waitFinished = [&spy, &controller]() {
        const int before = spy.count();
        return QTest::qWaitFor(
                   [&spy, &controller, before] {
                       return spy.count() > before && !controller.busy();
                   },
                   8000);
    };

    QVERIFY(controller.enroll(kPassphrase, kPassphrase));
    QVERIFY(waitFinished());
    QVERIFY(controller.resultOk());
    QVERIFY(storePtr->storeSecret(user, QStringLiteral("accessToken"),
                                  QStringLiteral("access-token-fixture")));
    QVERIFY(storePtr->lock());

    QSignalSpy stateSpy(&controller, &StoreUnlockController::stateChanged);
    const int readsBefore = storeCodec->reads.load();
    storeCodec->holdRead = true;
    QVERIFY(controller.unlock(kPassphrase));
    QTRY_COMPARE(storeCodec->reads.load(), readsBefore + 1);
    controller.cancel();
    QVERIFY(controller.busy());

    const int statesBefore = stateSpy.count();
    storeCodec->holdRead = false;
    storeCodec->readGate.release();
    QTRY_VERIFY_WITH_TIMEOUT(stateSpy.count() > statesBefore
                                 && storePtr->isLocked()
                                 && !controller.busy(),
                             8000);
    QVERIFY(storePtr->isLocked());
    QVERIFY(!controller.unlocked());

    QVERIFY(controller.unlock(QStringLiteral("wrong passphrase entirely")));
    QVERIFY(waitFinished());
    QVERIFY(!controller.resultOk());
    QVERIFY(storePtr->isLocked());

    QVERIFY(controller.unlock(kPassphrase));
    QVERIFY(waitFinished());
    QVERIFY2(controller.resultOk(), qPrintable(controller.resultMessage()));
    QVERIFY(!storePtr->isLocked());
    QCOMPARE(storePtr->readSecret(user, QStringLiteral("accessToken")),
             QStringLiteral("access-token-fixture"));
}

QTEST_GUILESS_MAIN(StoreUnlockControllerTest)
#include "StoreUnlockControllerTest.moc"
