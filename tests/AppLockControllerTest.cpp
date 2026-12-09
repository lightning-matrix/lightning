#include "app/AppLockController.h"
#include "app/SettingsManager.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QKeyEvent>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

namespace {

QString nfc(const char *utf8) { return QString::fromUtf8(utf8); }

QStringList *g_capturedMessages = nullptr;

void captureMessage(QtMsgType, const QMessageLogContext &, const QString &text)
{
    if (g_capturedMessages)
        g_capturedMessages->append(text);
}

}

class AppLockControllerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;
    QStringList m_removed;

    std::unique_ptr<SettingsManager> settings()
    {
        auto value = std::make_unique<SettingsManager>();
        value->flushPendingWrites();
        return value;
    }

    static bool waitFor(QSignalSpy &spy, const QString &op, int timeout = 8000)
    {
        if (spy.isEmpty() && !spy.wait(timeout))
            return false;
        for (int i = 0; i < spy.size(); ++i) {
            if (spy.at(i).at(0).toString() == op)
                return true;
        }
        return false;
    }

    static QList<QVariant> lastFor(QSignalSpy &spy, const QString &op)
    {
        QList<QVariant> out;
        for (int i = 0; i < spy.size(); ++i) {
            if (spy.at(i).at(0).toString() == op)
                out = spy.at(i);
        }
        return out;
    }

    static void enable(AppLockController &lock, const QString &passcode)
    {
        lock.setScryptLogNForTest(10);
        QSignalSpy spy(&lock, &AppLockController::operationFinished);
        lock.setPasscode(passcode);
        QVERIFY(waitFor(spy, QStringLiteral("enable")));
        const auto result = lastFor(spy, QStringLiteral("enable"));
        QVERIFY2(result.at(1).toBool(), qPrintable(result.at(2).toString()));
        QVERIFY(lock.enabled());
    }

    static bool run(AppLockController &lock, const QString &op,
                    const std::function<void()> &call, int timeout = 8000)
    {
        QSignalSpy spy(&lock, &AppLockController::operationFinished);
        call();
        if (!waitFor(spy, op, timeout))
            return false;
        return lastFor(spy, op).at(1).toBool();
    }

    static void lockWith(AppLockController &lock, const QString &passcode)
    {
        enable(lock, passcode);
        lock.lockNow();
        QVERIFY(lock.locked());
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("app-lock-test"));
    }
    void init()
    {
        QSettings store;
        store.clear();
        store.sync();
        m_removed.clear();
    }

    void aPasscodeEnablesTheLockAndItStartsLockedOnRestart()
    {
        auto first = settings();
        AppLockController lock(first.get());
        enable(lock, QStringLiteral("secret1"));
        QVERIFY2(!lock.locked(), "enabling the lock must not hide the settings page");
        first->flushPendingWrites();

        auto second = settings();
        AppLockController restarted(second.get());
        QVERIFY(restarted.enabled());
        QVERIFY2(restarted.locked(), "a stored verifier must lock on next start");
    }

    void onlyOneScryptVerifierIsStored()
    {
        const QString passcode = QStringLiteral("secret1");
        auto store = settings();
        AppLockController lock(store.get());
        enable(lock, passcode);
        store->flushPendingWrites();

        QSettings raw;
        const QString verifier =
            raw.value(QStringLiteral("security/appLockVerifier")).toString();
        QVERIFY(verifier.startsWith(QStringLiteral("scrypt$1$10$8$1$")));
        QVERIFY(!verifier.contains(passcode));
        QVERIFY(raw.value(QStringLiteral("security/appLockHash")).toString().isEmpty());
        QVERIFY(raw.value(QStringLiteral("security/appLockSalt")).toString().isEmpty());

        QFile file(raw.fileName());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        QVERIFY2(!bytes.contains(passcode.toUtf8()),
                 "the passcode was written to the settings file in plaintext");
    }

    void theSamePasscodeGetsAFreshSalt()
    {
        auto store = settings();
        AppLockController lock(store.get());
        enable(lock, QStringLiteral("secret1"));
        store->flushPendingWrites();
        const QString firstVerifier =
            QSettings().value(QStringLiteral("security/appLockVerifier")).toString();
        QVERIFY(run(lock, QStringLiteral("disable"),
                    [&] { lock.disable(QStringLiteral("secret1")); }));
        QVERIFY(!lock.enabled());
        QVERIFY(run(lock, QStringLiteral("enable"),
                    [&] { lock.setPasscode(QStringLiteral("secret1")); }));
        store->flushPendingWrites();
        const QString secondVerifier =
            QSettings().value(QStringLiteral("security/appLockVerifier")).toString();
        QVERIFY(!firstVerifier.isEmpty());
        QVERIFY(firstVerifier != secondVerifier);
        QCOMPARE(firstVerifier.section(QLatin1Char('$'), 5, 5) !=
                     secondVerifier.section(QLatin1Char('$'), 5, 5), true);
    }

    void aWrongPasscodeNeverUnlocks()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));

        QVERIFY(!run(lock, QStringLiteral("unlock"),
                     [&] { lock.unlock(QStringLiteral("wrong-pass")); }));
        QVERIFY(lock.locked());
        QCOMPARE(lock.failedAttempts(), 1);
        QCOMPARE(lock.lastError(), QStringLiteral("wrong"));

        QVERIFY(run(lock, QStringLiteral("unlock"),
                    [&] { lock.unlock(QStringLiteral("secret1")); }));
        QVERIFY(!lock.locked());
        QCOMPARE(lock.failedAttempts(), 0);
        QCOMPARE(lock.lastError(), QString());
    }

    void passcodeRulesUseSixTo128ArbitraryCharacters()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lock.setScryptLogNForTest(10);
        QVERIFY(!lock.passcodeProblem(QStringLiteral("12345")).isEmpty());
        QVERIFY(lock.passcodeProblem(QStringLiteral("abc de")).isEmpty());
        QVERIFY(!lock.passcodeProblem(QString(129, QLatin1Char('x'))).isEmpty());

        QVERIFY(run(lock, QStringLiteral("enable"),
                    [&] { lock.setPasscode(QStringLiteral("abc de")); }));
        QVERIFY(lock.enabled());
    }

    void nfcAndNfdInputsUnlockTheSamePasscode()
    {
        auto store = settings();
        AppLockController lock(store.get());
        const QString composed = nfc("caf\xC3\xA9-pass");
        const QString decomposed = nfc("cafe\xCC\x81-pass");
        lockWith(lock, composed);
        QVERIFY(run(lock, QStringLiteral("unlock"),
                    [&] { lock.unlock(decomposed); }));
        QVERIFY(!lock.locked());
    }

    void changingAndDisablingRequireTheCurrentPasscode()
    {
        auto store = settings();
        AppLockController lock(store.get());
        enable(lock, QStringLiteral("secret1"));
        QVERIFY(!run(lock, QStringLiteral("change"),
                     [&] { lock.changePasscode(QStringLiteral("wrong-pass"),
                                               QStringLiteral("secret2")); }));
        QVERIFY(run(lock, QStringLiteral("change"),
                    [&] { lock.changePasscode(QStringLiteral("secret1"),
                                              QStringLiteral("secret2")); }));
        lock.lockNow();
        QVERIFY(!run(lock, QStringLiteral("unlock"),
                     [&] { lock.unlock(QStringLiteral("secret1")); }));
        QVERIFY(run(lock, QStringLiteral("unlock"),
                    [&] { lock.unlock(QStringLiteral("secret2")); }));
        QVERIFY(!run(lock, QStringLiteral("disable"),
                     [&] { lock.disable(QStringLiteral("wrong-pass")); }));
        QVERIFY(lock.enabled());
        QVERIFY(run(lock, QStringLiteral("disable"),
                    [&] { lock.disable(QStringLiteral("secret2")); }));
        QVERIFY(!lock.enabled());
    }

    void malformedVerifiersNeverUnlock()
    {
        const QStringList malformed = {
            QStringLiteral(""), QStringLiteral("scrypt"),
            QStringLiteral("scrypt$1$9$8$1$AA$AA"),
            QStringLiteral("scrypt$1$23$8$1$AA$AA"),
            QStringLiteral("scrypt$1$10$0$1$AA$AA"),
            QStringLiteral("scrypt$1$10$8$0$AA$AA"),
            QStringLiteral("scrypt$1$10$8$1$not-base64!$AA"),
        };
        for (const QString &verifier : malformed) {
            QSettings raw;
            raw.clear();
            raw.setValue(QStringLiteral("security/appLockVerifier"), verifier);
            raw.sync();
            auto store = settings();
            AppLockController lock(store.get());
            lock.setScryptLogNForTest(10);
            QVERIFY(lock.enabled() == !verifier.isEmpty());
            if (!lock.enabled())
                continue;
            lock.lockNow();
            QVERIFY(lock.locked());
            QVERIFY(!run(lock, QStringLiteral("unlock"),
                         [&] { lock.unlock(QStringLiteral("secret1")); }));
            QCOMPARE(lock.lastError(), QStringLiteral("invalid_verifier"));
        }
    }

    void aSecondUnlockWhileVerifyingIsIgnored()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));
        lock.setKdfDelayMsForTest(150);
        QSignalSpy spy(&lock, &AppLockController::operationFinished);
        lock.unlock(QStringLiteral("secret1"));
        lock.unlock(QStringLiteral("wrong-pass"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock.verifying(), 4000);
        QCOMPARE(spy.size(), 1);
        QCOMPARE(spy.first().at(1).toBool(), true);
        QCOMPARE(lock.failedAttempts(), 0);
        QVERIFY(!lock.locked());
    }

    void aStaleCompletionAfterInvalidationIsDropped()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));
        lock.setKdfDelayMsForTest(150);
        QSignalSpy spy(&lock, &AppLockController::operationFinished);
        lock.unlock(QStringLiteral("secret1"));
        lock.invalidatePendingOperationForTest();
        QTest::qWait(400);
        QCOMPARE(spy.size(), 0);
        QVERIFY(lock.locked());
    }

    void settingTimeoutToNeverDisarmsTheIdleTimer()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lock.setIdleTimeoutMsForTest(80);
        enable(lock, QStringLiteral("secret1"));
        lock.setTimeoutMinutes(0);
        QTest::qWait(300);
        QVERIFY2(!lock.locked(), "a 0-minute timeout left its old timer armed");
    }

    void hiddenAndClipboardChoicesPersist()
    {
        auto store = settings();
        {
            AppLockController lock(store.get());
            QVERIFY(lock.lockWhenHidden());
            QVERIFY(lock.clearClipboard());
            lock.setLockWhenHidden(false);
            lock.setClearClipboard(false);
        }
        store->flushPendingWrites();
        auto second = settings();
        AppLockController restarted(second.get());
        QVERIFY(!restarted.lockWhenHidden());
        QVERIFY(!restarted.clearClipboard());
    }

    void timeoutIsAnEnumNotAClamp()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QCOMPARE(lock.timeoutMinutes(), 5);
        lock.setTimeoutMinutes(15);
        QCOMPARE(lock.timeoutMinutes(), 15);
        lock.setTimeoutMinutes(2);
        QCOMPARE(lock.timeoutMinutes(), 5);
        lock.setTimeoutMinutes(10000);
        QCOMPARE(lock.timeoutMinutes(), 5);
        store->flushPendingWrites();
        auto second = settings();
        AppLockController restarted(second.get());
        QCOMPARE(restarted.timeoutMinutes(), 5);
        restarted.setTimeoutMinutes(0);
        QCOMPARE(restarted.timeoutMinutes(), 0);
    }

    void failureScheduleBacksOffAndCaps()
    {
        QCOMPARE(AppLockController::retryDelayMsForFailures(4), 0);
        QCOMPARE(AppLockController::retryDelayMsForFailures(5), 30000);
        QCOMPARE(AppLockController::retryDelayMsForFailures(6), 60000);
        QCOMPARE(AppLockController::retryDelayMsForFailures(7), 120000);
        QCOMPARE(AppLockController::retryDelayMsForFailures(20), 900000);
    }

    void failuresAndBackoffPersistAcrossAController()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));
        for (int i = 0; i < 5; ++i) {
            QVERIFY(!run(lock, QStringLiteral("unlock"),
                         [&] { lock.unlock(QStringLiteral("wrong-pass")); }));
        }
        QCOMPARE(lock.failedAttempts(), 5);
        QVERIFY(lock.retryAfterSeconds() > 0);
        QVERIFY(lock.retryAfterSeconds() <= 30);
        store->flushPendingWrites();

        auto second = settings();
        AppLockController restarted(second.get());
        QCOMPARE(restarted.failedAttempts(), 5);
        QVERIFY(restarted.retryAfterSeconds() > 0);
        QVERIFY(!run(restarted, QStringLiteral("unlock"),
                     [&] { restarted.unlock(QStringLiteral("secret1")); }));
        QCOMPARE(restarted.lastError(), QStringLiteral("throttled"));
        QVERIFY(restarted.locked());
    }

    void lockNowDoesNotResetTheFailureCounter()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));
        for (int i = 0; i < 3; ++i)
            QVERIFY(!run(lock, QStringLiteral("unlock"),
                         [&] { lock.unlock(QStringLiteral("wrong-pass")); }));
        QCOMPARE(lock.failedAttempts(), 3);
        lock.lockNow();
        QCOMPARE(lock.failedAttempts(), 3);
    }

    void idlenessLocksTheApplication()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lock.setIdleTimeoutMsForTest(80);
        enable(lock, QStringLiteral("secret1"));
        QTRY_VERIFY_WITH_TIMEOUT(lock.locked(), 2000);
    }

    void userInputPostponesTheIdleLock()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lock.setIdleTimeoutMsForTest(200);
        enable(lock, QStringLiteral("secret1"));
        QTest::qWait(80);
        QKeyEvent key(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
        QCoreApplication::sendEvent(QCoreApplication::instance(), &key);
        QTest::qWait(100);
        QVERIFY2(!lock.locked(), "input did not postpone the idle lock");
        QTRY_VERIFY_WITH_TIMEOUT(lock.locked(), 2000);
    }

    void hidingTheWindowLocksWhenConfigured()
    {
        auto store = settings();
        AppLockController lock(store.get());
        enable(lock, QStringLiteral("secret1"));
        QVERIFY(lock.lockWhenHidden());
        lock.setWindowHidden(true);
        QVERIFY(lock.locked());
        QVERIFY(run(lock, QStringLiteral("unlock"),
                    [&] { lock.unlock(QStringLiteral("secret1")); }));
        lock.setLockWhenHidden(false);
        lock.setWindowHidden(true);
        QVERIFY(!lock.locked());
        lock.setLockWhenHidden(true);
        lock.setWindowHidden(true);
        QVERIFY(lock.locked());
    }

    void typedConfirmationIsRequiredBeforeReset()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([this, &accounts](const QString &id) {
            m_removed << id;
            accounts.removeAll(id);
        });
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QString());
        lock.resetForForgottenPasscode(QStringLiteral("sign out"));
        QVERIFY(m_removed.isEmpty());
        QVERIFY(lock.locked());
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_COMPARE_WITH_TIMEOUT(m_removed.size(), 1, 3000);
        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"), true);
        QTRY_VERIFY_WITH_TIMEOUT(!lock.locked(), 3000);
        QVERIFY(!lock.enabled());
    }

    void resetReportsAPartialRemoval()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([&accounts](const QString &id) {
            if (id != QStringLiteral("@alice:example.org"))
                return;
            accounts.removeAll(id);
            accounts << QStringLiteral("@hangs:example.org");
        });
        lock.setResetTimeoutMsForTest(3000);
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(
            accounts.contains(QStringLiteral("@hangs:example.org")), 1000);
        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"), true);
        lock.accountRemovalFinished(QStringLiteral("@hangs:example.org"),
                                    false);
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());
        QVERIFY2(lock.resetError().contains(QStringLiteral("1 account")),
                 qPrintable(lock.resetError()));
        QVERIFY2(!lock.resetError().contains(QStringLiteral("Nothing was deleted")),
                 qPrintable(lock.resetError()));
    }

    void aSignedOutAccountWithIncompleteCleanupSaysSo()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([&accounts](const QString &id) {
            accounts.removeAll(id);
        });
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(accounts.isEmpty(), 1000);
        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"),
                                    false, true);
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());
        QVERIFY2(lock.resetError().contains(
                     QStringLiteral("local data could not be cleaned up")),
                 qPrintable(lock.resetError()));
        QVERIFY2(!lock.resetError().contains(
                     QStringLiteral("Nothing was deleted")),
                 qPrintable(lock.resetError()));
    }

    void aRecordDisappearingWithFailedCleanupKeepsTheVerifier()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([&accounts](const QString &id) {
            accounts.removeAll(id);
        });
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(accounts.isEmpty(), 1000);
        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"),
                                    false, true);
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());
        QVERIFY(!lock.resetError().isEmpty());

        // The record is gone, but the cleanup is not: an empty account list
        // must not clear the verifier on another confirmation.
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());
    }

    void anIncompleteCleanupSurvivesRestartAndACompletedRemovalUnlocks()
    {
        {
            auto store = settings();
            AppLockController lock(store.get());
            QStringList accounts{ QStringLiteral("@alice:example.org") };
            lock.setAccountSource([&accounts] { return accounts; });
            lock.setAccountRemover([&accounts](const QString &id) {
                accounts.removeAll(id);
            });
            lockWith(lock, QStringLiteral("secret1"));
            lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
            QTRY_VERIFY_WITH_TIMEOUT(accounts.isEmpty(), 1000);
            lock.accountRemovalFinished(
                QStringLiteral("@alice:example.org"), false, true);
            QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
            QVERIFY(lock.locked());
            store->flushPendingWrites();
        }

        auto store = settings();
        AppLockController restarted(store.get());
        QVERIFY(restarted.enabled());
        QVERIFY(restarted.locked());

        // The record survived (the app keeps it until its files are gone),
        // but the first confirmation still refuses to guess from a list.
        restarted.setAccountSource([] { return QStringList{}; });
        restarted.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.resetInProgress(), 3000);
        QVERIFY2(restarted.locked(),
                 "a pending cleanup must survive a restart");
        QVERIFY2(restarted.resetError().contains(
                     QStringLiteral("local data could not be cleaned up")),
                 qPrintable(restarted.resetError()));

        QStringList accounts{ QStringLiteral("@alice:example.org") };
        restarted.setAccountSource([&accounts] { return accounts; });
        restarted.setAccountRemover([&accounts](const QString &id) {
            accounts.removeAll(id);
        });
        restarted.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(accounts.isEmpty(), 1000);
        restarted.accountRemovalFinished(
            QStringLiteral("@alice:example.org"), true);
        QTRY_VERIFY_WITH_TIMEOUT(!restarted.locked(), 3000);
        QVERIFY(!restarted.enabled());
    }

    void aLateCleanupCompletionFinishesTheConfirmedReset()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([&accounts](const QString &) {
            // The removal is still running when the UI wait expires.
        });
        lock.setResetTimeoutMsForTest(200);
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());

        accounts.clear();
        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"),
                                    true);
        QTRY_VERIFY_WITH_TIMEOUT(!lock.locked(), 3000);
        QVERIFY(!lock.enabled());
    }

    void aLateCleanupFailureKeepsTheVerifier()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@alice:example.org") };
        lock.setAccountSource([&accounts] { return accounts; });
        lock.setAccountRemover([&accounts](const QString &) {});
        lock.setResetTimeoutMsForTest(200);
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!lock.resetInProgress(), 3000);

        lock.accountRemovalFinished(QStringLiteral("@alice:example.org"),
                                    false, true);
        QVERIFY(lock.locked());
        QVERIFY(lock.enabled());
    }

    void resetWithNoAccountsOnlyClearsTheLock()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lock.setAccountSource([] { return QStringList{}; });
        lockWith(lock, QStringLiteral("secret1"));
        lock.resetForForgottenPasscode(QStringLiteral("SIGN OUT"));
        QVERIFY(!lock.locked());
        QVERIFY(!lock.enabled());
    }

    void accountCountFollowsTheSource()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QStringList accounts{ QStringLiteral("@a:example.org") };
        QSignalSpy spy(&lock, &AppLockController::accountCountChanged);
        lock.setAccountSource([&accounts] { return accounts; });
        QCOMPARE(lock.accountCount(), 1);
        accounts << QStringLiteral("@b:example.org");
        lock.refreshAccountCount();
        QCOMPARE(lock.accountCount(), 2);
        QCOMPARE(spy.count(), 2);
    }

    void clipHashesOnlyMatchAfterLightningCopies()
    {
        auto store = settings();
        AppLockController lock(store.get());
        QVERIFY(lock.clearClipboard());
        const QByteArray copied = QByteArrayLiteral("hash-one");
        lock.rememberClipboardHash(copied);
        QVERIFY(lock.shouldClearClipboard(copied));
        QVERIFY(!lock.shouldClearClipboard(QByteArrayLiteral("someone-else")));
        lock.setClearClipboard(false);
        QVERIFY(!lock.shouldClearClipboard(copied));
    }

    void pendingActivationWaitsForAnUnlock()
    {
        auto store = settings();
        AppLockController lock(store.get());
        lockWith(lock, QStringLiteral("secret1"));
        lock.setPendingActivation(QStringLiteral("@alice:example.org"),
                                  QStringLiteral("!room:example.org"),
                                  QStringLiteral("$event"));
        QVERIFY(!lock.takePendingActivation().valid());
        QVERIFY(!run(lock, QStringLiteral("unlock"),
                     [&] { lock.unlock(QStringLiteral("wrong-pass")); }));
        QVERIFY(!lock.takePendingActivation().valid());
        QVERIFY(run(lock, QStringLiteral("unlock"),
                    [&] { lock.unlock(QStringLiteral("secret1")); }));
        const auto pending = lock.takePendingActivation();
        QVERIFY(pending.valid());
        QCOMPARE(pending.roomId, QStringLiteral("!room:example.org"));
    }

    void lockingLogsTheReasonAndNeverThePasscode()
    {
        auto store = settings();
        AppLockController lock(store.get());
        enable(lock, QStringLiteral("secret1"));
        QStringList messages;
        g_capturedMessages = &messages;
        const QtMessageHandler previous = qInstallMessageHandler(
            captureMessage);
        lock.lockNow();
        QVERIFY(!run(lock, QStringLiteral("unlock"),
                     [&] { lock.unlock(QStringLiteral("wrong-pass")); }));
        g_capturedMessages = nullptr;
        QVERIFY2(messages.contains(QStringLiteral(
                     "app lock: locked reason=manual")),
                 qPrintable(messages.join(QLatin1Char('\n'))));
        QVERIFY2(messages.contains(QStringLiteral("app lock: unlock wrong")),
                 qPrintable(messages.join(QLatin1Char('\n'))));
        for (const QString &message : messages) {
            QVERIFY(!message.contains(QStringLiteral("secret1")));
            QVERIFY(!message.contains(QStringLiteral("scrypt$")));
        }
        qInstallMessageHandler(previous);
    }

    void theVerifierIsNotInThePortableSettingsSchema()
    {
        QFile schema(QStringLiteral(LIGHTNING_SOURCE_DIR)
                     + QStringLiteral("/src/settings/SettingsSchemaTable.inc"));
        QVERIFY(schema.open(QIODevice::ReadOnly));
        const QByteArray table = schema.readAll();
        QVERIFY2(!table.contains("appLock"),
                 "the local lock verifier must not be exported by settings sync");
        QVERIFY2(!table.contains("passcode"),
                 "the local lock verifier must not be exported by settings sync");
        QVERIFY2(!table.contains("appLockWhenHidden")
                 && !table.contains("appLockClearClipboard"),
                 "a device-local lock choice must not be exported by settings sync");
    }

    void theLockScreenAndWindowWiringUseTheFinalBehaviour()
    {
        QFile main(QStringLiteral(LIGHTNING_SOURCE_DIR)
                   + QStringLiteral("/qml/Main.qml"));
        QVERIFY(main.open(QIODevice::ReadOnly));
        const QByteArray window = main.readAll();
        QVERIFY(window.contains("LockScreen {"));
        QVERIFY(window.contains("closeTransientPopupsForLock"));
        QVERIFY(window.contains("setWindowHidden"));
        QVERIFY(window.contains("appLockShortcut"));

        QFile app(QStringLiteral(LIGHTNING_SOURCE_DIR)
                  + QStringLiteral("/src/app/AppController.cpp"));
        QVERIFY(app.open(QIODevice::ReadOnly));
        const QByteArray controller = app.readAll();
        QVERIFY(controller.contains("m_voicePlayback->pause()"));
        QVERIFY(controller.contains("m_playback->stopAll()"));
        QVERIFY(controller.contains("m_mpris->refreshMetadata()"));
        QVERIFY(controller.contains("takePendingActivation()"));
        QVERIFY(controller.contains("m_tray.setLocked(locked)"));
        QVERIFY(controller.contains("noteClipboardCopy()"));

        QFile screen(QStringLiteral(LIGHTNING_SOURCE_DIR)
                     + QStringLiteral("/qml/LockScreen.qml"));
        QVERIFY(screen.open(QIODevice::ReadOnly));
        const QByteArray lock = screen.readAll();
        QVERIFY(lock.contains("qsTr(\"SIGN OUT\")"));
        QVERIFY(lock.contains("lockResetConfirmField"));
        QVERIFY(lock.contains("app.appLock.accountCount"));
        QVERIFY(!lock.contains("app.appLock.accountCount()"));
        QVERIFY(lock.contains("lockCallMuteButton"));
        QVERIFY(lock.contains("lockCallLeaveButton"));
    }
};

QTEST_GUILESS_MAIN(AppLockControllerTest)
#include "AppLockControllerTest.moc"
