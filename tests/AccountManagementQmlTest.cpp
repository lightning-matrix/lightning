
#include "app/AccountManagementController.h"
#include "matrix/MockMatrixClient.h"

#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {

class StubMedia final : public QObject
{
    Q_OBJECT
public:
    QString openedUrl;
    Q_INVOKABLE void openWebUrl(const QString &url) { openedUrl = url; }
};

class StubApp final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *accountManagement READ accountManagement CONSTANT)
    Q_PROPERTY(QObject *accounts READ accounts CONSTANT)
    Q_PROPERTY(QObject *media READ media CONSTANT)
public:
    StubApp(QObject *accountManagement, QObject *media)
        : m_accountManagement(accountManagement)
        , m_media(media)
    {
    }
    QObject *accountManagement() const { return m_accountManagement; }
    QObject *accounts() const { return nullptr; }
    QObject *media() const { return m_media; }

private:
    QObject *m_accountManagement;
    QObject *m_media;
};

QVariantList twoEmails()
{
    QVariantMap first;
    first.insert(QStringLiteral("address"), QStringLiteral("old@example.org"));
    first.insert(QStringLiteral("validated"), true);
    QVariantMap second;
    second.insert(QStringLiteral("address"), QStringLiteral("other@example.org"));
    second.insert(QStringLiteral("validated"), false);
    return { first, second };
}

bool type(QObject *field, const QString &text)
{
    return QMetaObject::invokeMethod(field, "insert", Q_ARG(int, 0),
                                     Q_ARG(QString, text));
}

bool click(QObject *button)
{
    return QMetaObject::invokeMethod(button, "clicked");
}

void collectNamed(QQuickItem *item, const QString &name, QList<QObject *> &out)
{
    if (item->property("objectName").toString() == name)
        out << item;
    for (QQuickItem *child : item->childItems())
        collectNamed(child, name, out);
}

QList<QObject *> named(QObject *root, const QString &name)
{
    QList<QObject *> out;
    collectNamed(qobject_cast<QQuickItem *>(root), name, out);
    return out;
}

struct Loaded {
    QQmlApplicationEngine engine;
    QObject *root = nullptr;
    QStringList warnings;
};

bool load(Loaded &loaded, StubApp &app, const QString &component)
{
    loaded.engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
    QObject::connect(&loaded.engine, &QQmlEngine::warnings, &loaded.engine,
                     [&loaded](const QList<QQmlError> &errors) {
                         for (const QQmlError &e : errors)
                             loaded.warnings << e.toString();
                     });
    QSignalSpy created(&loaded.engine, &QQmlApplicationEngine::objectCreated);
    loaded.engine.loadFromModule(QStringLiteral("MatrixClient"), component);
    if (created.isEmpty())
        created.wait(8000);
    loaded.root = loaded.engine.rootObjects().value(0);
    return loaded.root != nullptr && loaded.warnings.isEmpty();
}

QObject *dialogOf(QObject *section)
{
    const auto loaders = named(section, QStringLiteral("deactivateAccountDialogLoader"));
    return loaders.isEmpty() ? nullptr
                             : loaders.first()->property("item").value<QObject *>();
}

QObject *openDialog(QObject *section, QQuickWindow &window)
{
    auto *item = qobject_cast<QQuickItem *>(section);
    window.resize(700, 700);
    item->setParentItem(window.contentItem());
    item->setWidth(600);
    window.show();
    if (!QTest::qWaitForWindowExposed(&window))
        return nullptr;
    window.requestActivate();
    const auto open = named(section, QStringLiteral("openDeactivateAccountButton"));
    if (open.size() != 1 || !click(open.first()))
        return nullptr;
    QObject *dialog = dialogOf(section);
    if (!dialog || !QTest::qWaitFor([&] {
            return dialog->property("opened").toBool(); }, 5000))
        return nullptr;
    return dialog;
}

QObject *inDialog(QObject *dialog, const QString &name)
{
    for (const char *part : { "contentItem", "footer" }) {
        const auto hits = named(dialog->property(part).value<QObject *>(), name);
        if (!hits.isEmpty())
            return hits.first();
    }
    return nullptr;
}

MockMatrixClient *scriptedClient(AccountManagementController &ctl)
{
    auto *client = new MockMatrixClient(&ctl);
    client->mockAccountEmails = twoEmails();
    ctl.setClient(client);
    return client;
}

}

class AccountManagementQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void emailAddVerifyAndRemoveFlow()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("EmailAddressesSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QObject *root = loaded.root;
        QCOMPARE(root->property("mode").toString(), QStringLiteral("form"));

        QTRY_COMPARE_WITH_TIMEOUT(
            named(root, QStringLiteral("removeEmailButton")).size(), 2, 5000);

        QObject *field = root->findChild<QObject *>(QStringLiteral("emailAddressField"));
        QObject *addButton = root->findChild<QObject *>(QStringLiteral("addEmailButton"));
        QVERIFY(field && addButton);
        QVERIFY(!addButton->property("enabled").toBool());
        QVERIFY(type(field, QStringLiteral("new-person@example.org")));
        QTRY_VERIFY(addButton->property("enabled").toBool());

        QVERIFY(click(addButton));
        QCOMPARE(client->emailTokenCalls, 1);
        QCOMPARE(client->lastRequestedEmail,
                 QStringLiteral("new-person@example.org"));

        QTRY_VERIFY_WITH_TIMEOUT(root->property("awaiting").toBool(), 5000);
        QObject *step = root->findChild<QObject *>(
            QStringLiteral("emailVerificationStep"));
        QVERIFY(step);
        QVERIFY(step->property("visible").toBool());

        QObject *verified = root->findChild<QObject *>(
            QStringLiteral("emailVerifiedButton"));
        QVERIFY(verified);
        QVERIFY(click(verified));
        QCOMPARE(client->addEmailCalls, 1);
        QCOMPARE(client->lastAddedSid, client->mockEmailSid);
        QTRY_VERIFY_WITH_TIMEOUT(!root->property("awaiting").toBool(), 5000);
        QVERIFY(field->property("text").toString().isEmpty());

        QTRY_VERIFY_WITH_TIMEOUT(!ctl.busy(), 5000);
        QObject *remove = named(root, QStringLiteral("removeEmailButton")).first();
        QVERIFY(click(remove));
        QCOMPARE(client->lastDeletedEmail, QStringLiteral("old@example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(
            named(root, QStringLiteral("removeEmailButton")).size(), 1, 5000);
    }

    void deactivateNeedsTheTypedWordAndCarriesErase()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("DeactivateAccountSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QObject *root = loaded.root;
        QCOMPARE(root->property("mode").toString(), QStringLiteral("form"));

        QQuickWindow window;
        QVERIFY2(!dialogOf(root), "the dialog is built before it is asked for");
        QObject *dialog = openDialog(root, window);
        QVERIFY(dialog);
        QCOMPARE(client->deactivateCalls, 0);

        QObject *field = inDialog(dialog, QStringLiteral("deactivateConfirmationField"));
        QObject *button = inDialog(dialog, QStringLiteral("deactivateAccountButton"));
        QObject *cancel = inDialog(dialog, QStringLiteral("deactivateCancelButton"));
        QObject *erase = inDialog(dialog, QStringLiteral("eraseMessagesCheck"));
        QVERIFY(field && button && cancel && erase);
        QTRY_VERIFY2(cancel->property("activeFocus").toBool(),
                     "the dialog does not start on Cancel");
        QVERIFY(!button->property("enabled").toBool());

        QVERIFY(type(field, QStringLiteral("deactivat")));
        QCoreApplication::processEvents();
        QVERIFY(!button->property("enabled").toBool());

        QVERIFY(field->setProperty("text", QStringLiteral("deactivate")));
        QCoreApplication::processEvents();
        QVERIFY(button->property("enabled").toBool());
        QVERIFY(erase->setProperty("checked", true));

        QVERIFY(click(button));
        QCOMPARE(client->deactivateCalls, 1);
        QVERIFY(client->lastDeactivateErase);
        QTRY_VERIFY(field->property("text").toString().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(root, "wipe"));
    }

    void closingTheDeactivateDialogForgetsWhatWasTyped()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("DeactivateAccountSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QQuickWindow window;
        QObject *dialog = openDialog(loaded.root, window);
        QVERIFY(dialog);
        QObject *field = inDialog(dialog, QStringLiteral("deactivateConfirmationField"));
        QVERIFY(field);
        QVERIFY(field->setProperty("text", QStringLiteral("deactivate")));
        QVERIFY(click(inDialog(dialog, QStringLiteral("deactivateCancelButton"))));
        QTRY_VERIFY2(!dialogOf(loaded.root), "the closed dialog is kept");
        QCOMPARE(client->deactivateCalls, 0);

        dialog = openDialog(loaded.root, window);
        QVERIFY(dialog);
        field = inDialog(dialog, QStringLiteral("deactivateConfirmationField"));
        QVERIFY(field);
        QCOMPARE(field->property("text").toString(), QString());
        QVERIFY(QMetaObject::invokeMethod(loaded.root, "wipe"));
    }

    void deactivateIsDisabledWhileBusyAndWipesOnHide()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        client->mockUiaRequired = true;
        client->mockUiaPassword = QStringLiteral("unused-here");
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("DeactivateAccountSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QObject *root = loaded.root;
        QQuickWindow window;
        QObject *dialog = openDialog(root, window);
        QVERIFY(dialog);
        QObject *field = inDialog(dialog, QStringLiteral("deactivateConfirmationField"));
        QObject *button = inDialog(dialog, QStringLiteral("deactivateAccountButton"));
        QVERIFY(field && button);
        QVERIFY(type(field, QStringLiteral("deactivate")));
        QTRY_VERIFY(button->property("enabled").toBool());

        QVERIFY(click(button));
        QCOMPARE(client->deactivateCalls, 1);
        QTRY_VERIFY_WITH_TIMEOUT(ctl.busy(), 5000);
        QVERIFY(!button->property("enabled").toBool());
        QVERIFY(field->property("text").toString().isEmpty());
        QVERIFY2(dialog->property("visible").toBool(),
                 "the dialog closed before the server answered");

        QVERIFY(field->setProperty("text", QStringLiteral("deactivate")));
        QVERIFY(root->setProperty("visible", false));
        QVERIFY2(!dialogOf(root), "a hidden section keeps the typed word");
    }

    void oauthRoutesToTheManageAccountButton()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        client->mockAccountProbeOAuth = true;
        client->mockAccountManagementUrl =
            QStringLiteral("https://auth.example.org/account/");
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("EmailAddressesSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QObject *root = loaded.root;
        QTRY_COMPARE_WITH_TIMEOUT(root->property("mode").toString(),
                                  QStringLiteral("external"), 5000);
        QCOMPARE(ctl.deactivateMode(), QStringLiteral("external"));

        QObject *manage = root->findChild<QObject *>(
            QStringLiteral("emailManageAccountButton"));
        QVERIFY(manage);
        QVERIFY(manage->property("visible").toBool());
        QVERIFY(click(manage));
        QCOMPARE(media.openedUrl, QStringLiteral("https://auth.example.org/account/"));
        QCOMPARE(client->emailTokenCalls, 0);
    }

    void capabilityOffExplainsInsteadOfOfferingTheForm()
    {
        AccountManagementController ctl;
        auto *client = scriptedClient(ctl);
        client->mockCanChange3pid = false;
        StubMedia media;
        StubApp app(&ctl, &media);

        Loaded loaded;
        QVERIFY2(load(loaded, app, QStringLiteral("EmailAddressesSection")),
                 qPrintable(loaded.warnings.join(QLatin1Char('\n'))));
        QObject *root = loaded.root;
        QTRY_COMPARE_WITH_TIMEOUT(root->property("mode").toString(),
                                  QStringLiteral("unavailable"), 5000);
        QObject *text = root->findChild<QObject *>(
            QStringLiteral("emailAddressesExternalText"));
        QVERIFY(text);
        QVERIFY(text->property("visible").toBool());
        QVERIFY(text->property("text").toString().contains(
            QStringLiteral("does not allow changing email")));
        QCOMPARE(ctl.deactivateMode(), QStringLiteral("form"));
    }
};

QTEST_MAIN(AccountManagementQmlTest)
#include "AccountManagementQmlTest.moc"
