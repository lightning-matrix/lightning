#include "app/StoreUnlockController.h"

#include <QQmlApplicationEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QSemaphore>
#include <QSignalSpy>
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
        std::atomic<int> changeCalls{0};
        std::atomic<int> lockCalls{0};
        std::atomic<bool> hold{false};
        QSemaphore gate;
    };
    std::shared_ptr<Shared> state = std::make_shared<Shared>();

    bool isAvailable() const override { return state->available; }
    bool vaultExists() const override { return state->exists; }
    bool isUnlocked() const override { return state->unlocked; }

    void waitIfHeld()
    {
        if (state->hold.load())
            state->gate.acquire();
    }

    bool enroll(const QString &passphrase, QString *error) override
    {
        waitIfHeld();
        if (state->exists) {
            if (error)
                *error = QStringLiteral("a passphrase vault already exists for this account");
            return false;
        }
        state->passphrase = passphrase;
        state->exists = true;
        state->unlocked = true;
        return true;
    }

    bool unlock(const QString &passphrase, QString *error) override
    {
        waitIfHeld();
        if (!state->exists || passphrase != state->passphrase) {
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

QObject *findNamed(QQuickItem *item, const QString &name)
{
    if (!item)
        return nullptr;
    if (item->objectName() == name)
        return item;
    for (QQuickItem *child : item->childItems()) {
        if (QObject *hit = findNamed(child, name))
            return hit;
    }
    return nullptr;
}

QObject *findIn(QObject *root, const QString &name)
{
    if (!root)
        return nullptr;
    if (root->objectName() == name)
        return root;
    if (auto *item = qobject_cast<QQuickItem *>(root)) {
        if (QObject *hit = findNamed(item, name))
            return hit;
    }
    const QVariant content = root->property("contentItem");
    if (content.canConvert<QObject *>()) {
        if (QObject *hit = findIn(content.value<QObject *>(), name))
            return hit;
    }
    return root->findChild<QObject *>(name);
}

const char *kDialogWindow = R"(
import QtQuick
import QtQuick.Window
import MatrixClient
Window {
    width: 560
    height: 640
    visible: true
    StoreUnlockDialog { id: unlockDialog }
}
)";

class LoadedDialog
{
public:
    explicit LoadedDialog(QQmlApplicationEngine *engine)
    {
        QSignalSpy created(engine, &QQmlApplicationEngine::objectCreated);
        engine->loadData(QByteArray(kDialogWindow),
                         QUrl(QStringLiteral("file:///store-unlock-window.qml")));
        if (created.isEmpty())
            created.wait(8000);
        m_window = engine->rootObjects().value(0);
        m_root = findIn(m_window, QStringLiteral("storeUnlockDialog"));
    }
    QObject *root() const { return m_root; }
    QObject *find(const QString &name) const { return findIn(m_root, name); }

    bool openFor(const QString &mode)
    {
        return m_root && QMetaObject::invokeMethod(
                             m_root, "openFor",
                             Q_ARG(QVariant, mode))
               && QTest::qWaitFor([this] {
                      return m_root->property("visible").toBool();
                  }, 8000);
    }

    void setField(const QString &name, const QString &text)
    {
        QObject *field = find(name);
        Q_ASSERT(field);
        field->setProperty("text", text);
    }
    QString fieldText(const QString &name)
    {
        QObject *field = find(name);
        return field ? field->property("text").toString() : QStringLiteral("missing");
    }
    bool fieldVisible(const QString &name)
    {
        QObject *field = find(name);
        auto *item = qobject_cast<QQuickItem *>(field);
        return item && item->isVisible();
    }

private:
    QObject *m_window = nullptr;
    QObject *m_root = nullptr;
};

bool submitDialog(LoadedDialog &dialog)
{
    return QMetaObject::invokeMethod(dialog.root(), "submit");
}

} // namespace

class StoreUnlockQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void enrollClearsTheFieldsAndClosesOnSuccess();
    void wrongPassphraseKeepsTheDialogOpenForRetry();
    void mismatchBlocksTheChangeWithoutCallingTheBackend();
    void busyStateShowsProgressAndCancelRetiresTheOperation();
    void enrollCancelKeepsItsMessageAfterClose();
    void missingProviderDisablesSubmit();
};

void StoreUnlockQmlTest::enrollClearsTheFieldsAndClosesOnSuccess()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("enroll")));
    QVERIFY(dialog.fieldVisible(QStringLiteral("storeUnlockNewField")));
    QVERIFY(!dialog.fieldVisible(QStringLiteral("storeUnlockCurrentField")));
    QObject *newField = dialog.find(QStringLiteral("storeUnlockNewField"));
    QVERIFY(newField);
    QTRY_VERIFY_WITH_TIMEOUT(newField->property("activeFocus").toBool(), 8000);

    dialog.setField(QStringLiteral("storeUnlockNewField"), kPassphrase);
    dialog.setField(QStringLiteral("storeUnlockConfirmField"), kPassphrase);
    QVERIFY(submitDialog(dialog));

    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockNewField")),
             QString());
    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockConfirmField")),
             QString());

    QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(controller.resultOk(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!dialog.root()->property("visible").toBool(),
                             8000);
    QVERIFY(backend->state->exists);
}

void StoreUnlockQmlTest::wrongPassphraseKeepsTheDialogOpenForRetry()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);
    QVERIFY(controller.enroll(kPassphrase, kPassphrase));
    QTRY_VERIFY_WITH_TIMEOUT(controller.resultOk(), 8000);
    backend->state->unlocked = false;

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("unlock")));

    dialog.setField(QStringLiteral("storeUnlockCurrentField"),
                    QStringLiteral("wrong passphrase entirely"));
    QVERIFY(submitDialog(dialog));
    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockCurrentField")),
             QString());
    QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 8000);
    QVERIFY(!controller.resultOk());
    QVERIFY(dialog.root()->property("visible").toBool());
    QObject *result = dialog.find(QStringLiteral("storeUnlockResult"));
    QVERIFY(result);
    QTRY_VERIFY(result->property("text").toString()
                    .contains(QStringLiteral("does not open")));

    dialog.setField(QStringLiteral("storeUnlockCurrentField"), kPassphrase);
    QVERIFY(submitDialog(dialog));
    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockCurrentField")),
             QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.resultOk(), 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!dialog.root()->property("visible").toBool(),
                             8000);
}

void StoreUnlockQmlTest::mismatchBlocksTheChangeWithoutCallingTheBackend()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);
    QVERIFY(controller.enroll(kPassphrase, kPassphrase));
    QTRY_VERIFY_WITH_TIMEOUT(controller.resultOk(), 8000);

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("change")));
    QVERIFY(dialog.fieldVisible(QStringLiteral("storeUnlockCurrentField")));
    QVERIFY(dialog.fieldVisible(QStringLiteral("storeUnlockNewField")));

    dialog.setField(QStringLiteral("storeUnlockCurrentField"), kPassphrase);
    dialog.setField(QStringLiteral("storeUnlockNewField"), kNewPassphrase);
    dialog.setField(QStringLiteral("storeUnlockConfirmField"),
                    QStringLiteral("purple kettle tolls at dusk"));
    QVERIFY(submitDialog(dialog));
    QCOMPARE(backend->state->changeCalls.load(), 0);
    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockConfirmField")),
             QStringLiteral("purple kettle tolls at dusk"));
    QObject *problem = dialog.find(QStringLiteral("storeUnlockProblem"));
    QVERIFY(problem);
    QTRY_VERIFY(problem->property("text").toString()
                    .contains(QStringLiteral("do not match")));
}

void StoreUnlockQmlTest::busyStateShowsProgressAndCancelRetiresTheOperation()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);
    QVERIFY(controller.enroll(kPassphrase, kPassphrase));
    QTRY_VERIFY_WITH_TIMEOUT(controller.resultOk(), 8000);
    backend->state->unlocked = false;
    controller.setAccount(QStringLiteral("@alice:example.org"), 2);
    backend->state->hold = true;

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("unlock")));
    dialog.setField(QStringLiteral("storeUnlockCurrentField"), kPassphrase);
    QVERIFY(submitDialog(dialog));
    QCOMPARE(dialog.fieldText(QStringLiteral("storeUnlockCurrentField")),
             QString());
    QTRY_VERIFY_WITH_TIMEOUT(controller.busy(), 8000);
    QTRY_VERIFY(dialog.fieldVisible(QStringLiteral("storeUnlockProgress")));

    QObject *cancel = dialog.find(QStringLiteral("storeUnlockCancelButton"));
    QVERIFY(cancel);
    QVERIFY(QMetaObject::invokeMethod(cancel, "clicked"));
    QVERIFY(controller.busy());

    backend->state->hold = false;
    backend->state->gate.release();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 8000);
    QVERIFY(!controller.unlocked());
    QVERIFY(!backend->state->unlocked);
    QCOMPARE(backend->state->lockCalls.load(), 1);
    QVERIFY(!controller.resultOk());
}

void StoreUnlockQmlTest::enrollCancelKeepsItsMessageAfterClose()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    FakeBackend *backend = fake.get();
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);
    backend->state->hold = true;

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("enroll")));
    dialog.setField(QStringLiteral("storeUnlockNewField"), kPassphrase);
    dialog.setField(QStringLiteral("storeUnlockConfirmField"), kPassphrase);
    QVERIFY(submitDialog(dialog));
    QTRY_VERIFY_WITH_TIMEOUT(controller.busy(), 8000);

    QObject *cancel = dialog.find(QStringLiteral("storeUnlockCancelButton"));
    QVERIFY(cancel);
    QVERIFY(QMetaObject::invokeMethod(cancel, "clicked"));
    QVERIFY(controller.busy());
    QVERIFY(controller.resultMessage().contains(QStringLiteral("was created")));
    QVERIFY(!controller.resultMessage()
                 .contains(QStringLiteral("discarded")));

    backend->state->hold = false;
    backend->state->gate.release();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 8000);
    QVERIFY(controller.resultMessage().contains(QStringLiteral("was created")));
    QVERIFY(!controller.resultMessage()
                 .contains(QStringLiteral("discarded")));
    QCOMPARE(backend->state->lockCalls.load(), 1);
    QVERIFY(!backend->state->unlocked);
    QVERIFY(!controller.unlocked());
}

void StoreUnlockQmlTest::missingProviderDisablesSubmit()
{
    StoreUnlockController controller;
    auto fake = std::make_unique<FakeBackend>();
    fake->state->available = false;
    controller.setBackend(std::move(fake));
    controller.setAccount(QStringLiteral("@alice:example.org"), 1);

    QQmlApplicationEngine engine;
    LoadedDialog dialog(&engine);
    QVERIFY(dialog.root());
    QVERIFY(dialog.root()->setProperty("storeUnlock",
                                       QVariant::fromValue(&controller)));
    QVERIFY(dialog.openFor(QStringLiteral("unlock")));

    QObject *unavailable = dialog.find(QStringLiteral("storeUnlockUnavailable"));
    QVERIFY(unavailable);
    QTRY_VERIFY(qobject_cast<QQuickItem *>(unavailable)->isVisible());
    QObject *submit = dialog.find(QStringLiteral("storeUnlockSubmitButton"));
    QVERIFY(submit);
    QTRY_VERIFY(!submit->property("enabled").toBool());
    QVERIFY(!controller.busy());
}

QTEST_MAIN(StoreUnlockQmlTest)
#include "StoreUnlockQmlTest.moc"
