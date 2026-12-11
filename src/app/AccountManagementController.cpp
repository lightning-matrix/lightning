#include "app/AccountManagementController.h"

#include "app/UiaController.h"
#include "matrix/MatrixClient.h"

#include <QLoggingCategory>
#include <QUuid>

Q_LOGGING_CATEGORY(lcAccountMgmt, "lightning.account.management")

AccountManagementController::AccountManagementController(QObject *parent)
    : QObject(parent)
{
}

void AccountManagementController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    onLoggedOut();
    if (m_client) {
        connect(m_client, &MatrixClient::accountManagementProbed, this,
                &AccountManagementController::onProbed);
        connect(m_client, &MatrixClient::accountEmailsReceived, this,
                &AccountManagementController::onEmails);
        connect(m_client, &MatrixClient::emailTokenFinished, this,
                &AccountManagementController::onTokenFinished);
        connect(m_client, &MatrixClient::emailAddFinished, this,
                &AccountManagementController::onAddFinished);
        connect(m_client, &MatrixClient::emailDeleteFinished, this,
                &AccountManagementController::onDeleteFinished);
        connect(m_client, &MatrixClient::accountDeactivateFinished, this,
                &AccountManagementController::onDeactivateFinished);
        connect(m_client, &MatrixClient::loggedOut, this,
                &AccountManagementController::onLoggedOut);
        connect(m_client, &MatrixClient::loginSucceeded, this,
                &AccountManagementController::onLoggedIn);
    }
}

void AccountManagementController::setUiaController(UiaController *uia)
{
    if (m_uia == uia)
        return;
    if (m_uia)
        m_uia->disconnect(this);
    m_uia = uia;
    if (m_uia) {
        connect(m_uia, &UiaController::operationCancelled, this,
                &AccountManagementController::onUiaCancelled);
    }
}

void AccountManagementController::setOAuthAccountCheck(std::function<bool()> check)
{
    m_oauthCheck = std::move(check);
    Q_EMIT stateChanged();
}

bool AccountManagementController::available() const
{
    return m_client && m_client->supportsAccountManagement();
}

bool AccountManagementController::oauthAccount() const
{
    return (m_oauthCheck && m_oauthCheck()) || m_probeOAuth;
}

QString AccountManagementController::emailsMode() const
{
    if (oauthAccount())
        return QStringLiteral("external");
    if (m_probeKnown && !m_canChange3pid) {
        return m_managementUrl.isEmpty() ? QStringLiteral("unavailable")
                                          : QStringLiteral("external");
    }
    return QStringLiteral("form");
}

QString AccountManagementController::deactivateMode() const
{
    return oauthAccount() ? QStringLiteral("external") : QStringLiteral("form");
}

void AccountManagementController::refresh()
{
    Q_EMIT stateChanged();
    m_probeWanted = true;
    if (!available())
        return;
    if (m_probeOp == 0) {
        if (const quint64 opId = m_client->probeAccountManagement())
            m_probeOp = opId;
    }
    if (emailsMode() == QLatin1String("form"))
        startList();
}

void AccountManagementController::startList()
{
    if (!available() || m_listOp != 0)
        return;
    if (const quint64 opId = m_client->listAccountEmails()) {
        m_listOp = opId;
        Q_EMIT stateChanged();
    }
}

bool AccountManagementController::requestEmail(const QString &email)
{
    if (!available() || busy() || emailsMode() != QLatin1String("form"))
        return false;
    const QString problem = localEmailProblem(email);
    if (!problem.isEmpty()) {
        setEmailResult(false, describeEmail(problem));
        return false;
    }
    const QString trimmed = email.trimmed();
    m_tokenAttempt = (trimmed == m_lastTokenEmail) ? m_tokenAttempt + 1 : 0;
    m_lastTokenEmail = trimmed;
    m_pendingEmail = trimmed;
    m_pendingClientSecret = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const quint64 opId =
        m_client->requestEmailToken(trimmed, m_pendingClientSecret, m_tokenAttempt);
    qCInfo(lcAccountMgmt) << "email token sent=" << (opId != 0)
                          << "attempt=" << m_tokenAttempt;
    if (opId == 0) {
        clearPendingVerification();
        setEmailResult(false, describeEmail(QStringLiteral("failed")));
        return false;
    }
    m_tokenOp = opId;
    m_emailResultMessage.clear();
    m_emailResultOk = false;
    Q_EMIT stateChanged();
    return true;
}

bool AccountManagementController::confirmEmailVerified()
{
    if (!available() || busy() || !m_awaitingVerification
        || m_pendingClientSecret.isEmpty() || m_pendingSid.isEmpty()
        || emailsMode() != QLatin1String("form")) {
        return false;
    }
    if (m_uia && m_uia->busy()) {
        setEmailResult(false, describeEmail(QStringLiteral("failed")));
        return false;
    }
    const quint64 opId = m_client->addEmail(m_pendingClientSecret, m_pendingSid);
    qCInfo(lcAccountMgmt) << "email add sent=" << (opId != 0);
    if (opId == 0) {
        setEmailResult(false, describeEmail(QStringLiteral("failed")));
        return false;
    }
    m_addOp = opId;
    if (m_uia && !m_uia->trackOperation(opId)) {
        m_client->uiaCancel(opId);
        m_addOp = 0;
        setEmailResult(false, describeEmail(QStringLiteral("failed")));
        return false;
    }
    Q_EMIT stateChanged();
    return true;
}

void AccountManagementController::cancelAddEmail()
{
    clearPendingVerification();
    m_awaitingVerification = false;
    Q_EMIT stateChanged();
}

bool AccountManagementController::removeEmail(const QString &email)
{
    if (!available() || busy() || emailsMode() != QLatin1String("form")
        || email.trimmed().isEmpty()) {
        return false;
    }
    const quint64 opId = m_client->deleteEmail(email.trimmed());
    qCInfo(lcAccountMgmt) << "email remove sent=" << (opId != 0);
    if (opId == 0) {
        setEmailResult(false, describeEmail(QStringLiteral("failed")));
        return false;
    }
    m_deleteOp = opId;
    Q_EMIT stateChanged();
    return true;
}

bool AccountManagementController::deactivateAccount(const QString &confirmation,
                                                    bool erase)
{
    if (!available() || busy() || deactivateMode() != QLatin1String("form"))
        return false;
    if (!confirmationMatches(confirmation)) {
        setDeactivateResult(false, describeDeactivate(QStringLiteral("confirmation")));
        return false;
    }
    if (m_uia && m_uia->busy()) {
        setDeactivateResult(false, describeDeactivate(QStringLiteral("failed")));
        return false;
    }
    const quint64 opId = m_client->deactivateAccount(erase);
    qCInfo(lcAccountMgmt) << "deactivate sent=" << (opId != 0) << "erase=" << erase;
    if (opId == 0) {
        setDeactivateResult(false, describeDeactivate(QStringLiteral("failed")));
        return false;
    }
    m_deactivateOp = opId;
    if (m_uia && !m_uia->trackOperation(opId)) {
        m_client->uiaCancel(opId);
        m_deactivateOp = 0;
        setDeactivateResult(false, describeDeactivate(QStringLiteral("failed")));
        return false;
    }
    Q_EMIT stateChanged();
    return true;
}

void AccountManagementController::clearResults()
{
    m_emailResultMessage.clear();
    m_emailResultOk = false;
    m_deactivateResultMessage.clear();
    m_deactivateResultOk = false;
    Q_EMIT stateChanged();
}

bool AccountManagementController::confirmationMatches(const QString &confirmation)
{
    return confirmation.trimmed()
               .compare(QLatin1String(kConfirmationWord), Qt::CaseInsensitive)
           == 0;
}

QString AccountManagementController::localEmailProblem(const QString &email)
{
    const QString trimmed = email.trimmed();
    const int at = trimmed.indexOf(QLatin1Char('@'));
    if (at <= 0 || at != trimmed.lastIndexOf(QLatin1Char('@'))
        || at >= trimmed.size() - 1 || trimmed.contains(QLatin1Char(' '))) {
        return QStringLiteral("invalid_email");
    }
    return {};
}

QString AccountManagementController::describeEmail(const QString &category)
{
    if (category.isEmpty())
        return tr("That email address is on your account now.");
    if (category == QLatin1String("removed"))
        return tr("Email address removed.");
    if (category == QLatin1String("token_sent"))
        return tr("Check your inbox for a verification link, then choose "
                  "I've verified.");
    if (category == QLatin1String("cancelled"))
        return tr("Adding the email address was cancelled.");
    if (category == QLatin1String("invalid_email"))
        return tr("Enter a valid email address.");
    if (category == QLatin1String("threepid_in_use"))
        return tr("That email address is already in use on this server.");
    if (category == QLatin1String("threepid_denied"))
        return tr("The server refused that email address.");
    if (category == QLatin1String("validation_failed"))
        return tr("The server could not validate that email address. "
                  "Check the address and try again.");
    if (category == QLatin1String("threepid_not_found"))
        return tr("That email address is not on this account.");
    if (category == QLatin1String("unsupported"))
        return tr("Your server does not allow changing email addresses here.");
    if (category == QLatin1String("rate_limited"))
        return tr("Too many attempts. Wait a moment and try again.");
    if (category == QLatin1String("network"))
        return tr("Could not reach the server. Try again.");
    return tr("The email address could not be changed. Try again later.");
}

QString AccountManagementController::describeDeactivate(const QString &category)
{
    if (category.isEmpty())
        return tr("Account deactivated.");
    if (category == QLatin1String("confirmation"))
        return tr("Type deactivate to confirm.");
    if (category == QLatin1String("cancelled"))
        return tr("Deactivation was cancelled. Your account was not deactivated.");
    if (category == QLatin1String("wrong_password"))
        return tr("The server did not accept your password. "
                  "Your account was not deactivated.");
    if (category == QLatin1String("unsupported"))
        return tr("Your server does not allow deactivating the account here. "
                  "Your account was not deactivated.");
    if (category == QLatin1String("rate_limited"))
        return tr("Too many attempts. Wait a moment and try again. "
                  "Your account was not deactivated.");
    if (category == QLatin1String("network"))
        return tr("Could not reach the server. Your account was not deactivated.");
    return tr("The account could not be deactivated. Try again later.");
}

void AccountManagementController::onProbed(quint64 opId, bool known,
                                           bool canChange3pid, bool isOAuth,
                                           const QString &managementUrl)
{
    if (opId == 0 || opId != m_probeOp)
        return;
    m_probeOp = 0;
    m_probeKnown = known;
    m_canChange3pid = canChange3pid;
    m_probeOAuth = isOAuth;
    m_managementUrl = managementUrl;
    qCInfo(lcAccountMgmt) << "account probe known=" << known
                          << "can_change_3pid=" << canChange3pid
                          << "oauth=" << isOAuth
                          << "account_page=" << !managementUrl.isEmpty();
    if (m_probeWanted && emailsMode() == QLatin1String("form"))
        startList();
    Q_EMIT stateChanged();
}

void AccountManagementController::onEmails(quint64 opId, bool ok,
                                           const QVariantList &emails,
                                           const QString &category)
{
    if (opId == 0 || opId != m_listOp)
        return;
    m_listOp = 0;
    const bool freshSuccess = m_freshEmailSuccess;
    m_freshEmailSuccess = false;
    if (ok) {
        m_emails = emails;
        qCInfo(lcAccountMgmt) << "email list count=" << emails.size();
    } else if (freshSuccess) {
        // The add/remove already succeeded; a failed refresh must not
        // overwrite that result.
        Q_EMIT stateChanged();
        return;
    } else {
        setEmailResult(false,
                       describeEmail(category.isEmpty()
                                         ? QStringLiteral("failed")
                                         : category));
        return;
    }
    Q_EMIT stateChanged();
}

void AccountManagementController::onTokenFinished(quint64 opId, bool ok,
                                                  const QString &sid,
                                                  const QString &category)
{
    if (opId == 0 || opId != m_tokenOp)
        return;
    m_tokenOp = 0;
    if (ok && !sid.isEmpty()) {
        m_pendingSid = sid;
        m_awaitingVerification = true;
        setEmailResult(true, describeEmail(QStringLiteral("token_sent")));
    } else {
        clearPendingVerification();
        setEmailResult(false,
                       describeEmail(category.isEmpty()
                                         ? QStringLiteral("failed")
                                         : category));
    }
}

void AccountManagementController::onAddFinished(quint64 opId, bool ok,
                                                const QString &category)
{
    if (opId == 0 || opId != m_addOp)
        return;
    m_addOp = 0;
    if (m_uia)
        m_uia->clearOperation(opId);
    const QString keptSecret = m_pendingClientSecret;
    const QString keptSid = m_pendingSid;
    clearPendingVerification();
    m_awaitingVerification = false;
    if (ok) {
        setEmailResult(true, describeEmail(QString()));
        m_freshEmailSuccess = true;
        startList();
    } else {
        // The verification may not have landed yet: keep the step so the
        // user can press I've verified again without a new token.
        m_pendingClientSecret = keptSecret;
        m_pendingSid = keptSid;
        m_awaitingVerification = true;
        setEmailResult(false,
                       describeEmail(category.isEmpty()
                                         ? QStringLiteral("failed")
                                         : category));
    }
}

void AccountManagementController::onDeleteFinished(quint64 opId, bool ok,
                                                   const QString &category)
{
    if (opId == 0 || opId != m_deleteOp)
        return;
    m_deleteOp = 0;
    if (ok) {
        setEmailResult(true, describeEmail(QStringLiteral("removed")));
        m_freshEmailSuccess = true;
        startList();
    } else {
        setEmailResult(false,
                       describeEmail(category.isEmpty()
                                         ? QStringLiteral("failed")
                                         : category));
    }
}

void AccountManagementController::onDeactivateFinished(quint64 opId, bool ok,
                                                       const QString &category)
{
    if (opId == 0 || opId != m_deactivateOp)
        return;
    m_deactivateOp = 0;
    if (m_uia)
        m_uia->clearOperation(opId);
    if (ok) {
        setDeactivateResult(true, describeDeactivate(QString()));
        Q_EMIT deactivated();
    } else {
        setDeactivateResult(false,
                            describeDeactivate(category.isEmpty()
                                                   ? QStringLiteral("failed")
                                                   : category));
    }
}

void AccountManagementController::onUiaCancelled(quint64 opId)
{
    if (opId == 0)
        return;
    if (opId == m_addOp) {
        m_addOp = 0;
        m_awaitingVerification = true;
        setEmailResult(false, describeEmail(QStringLiteral("cancelled")));
    } else if (opId == m_deactivateOp) {
        m_deactivateOp = 0;
        setDeactivateResult(false,
                            describeDeactivate(QStringLiteral("cancelled")));
    }
}

void AccountManagementController::onLoggedOut()
{
    // A later account must never receive this one's answer, list or page.
    m_probeOp = 0;
    m_listOp = 0;
    m_tokenOp = 0;
    m_addOp = 0;
    m_deleteOp = 0;
    m_deactivateOp = 0;
    m_probeKnown = false;
    m_canChange3pid = true;
    m_probeOAuth = false;
    m_managementUrl.clear();
    m_emails.clear();
    clearPendingVerification();
    m_awaitingVerification = false;
    m_freshEmailSuccess = false;
    m_emailResultMessage.clear();
    m_emailResultOk = false;
    m_deactivateResultMessage.clear();
    m_deactivateResultOk = false;
    Q_EMIT stateChanged();
}

void AccountManagementController::onLoggedIn()
{
    if (busy() || m_probeOp != 0) {
        m_tokenOp = 0;
        m_addOp = 0;
        m_deleteOp = 0;
        m_deactivateOp = 0;
        m_listOp = 0;
        m_probeOp = 0;
        clearPendingVerification();
        m_awaitingVerification = false;
        Q_EMIT stateChanged();
    }
    if (m_probeWanted)
        refresh();
}

void AccountManagementController::setEmailResult(bool ok, const QString &message)
{
    m_emailResultOk = ok;
    m_emailResultMessage = message;
    Q_EMIT stateChanged();
}

void AccountManagementController::setDeactivateResult(bool ok, const QString &message)
{
    m_deactivateResultOk = ok;
    m_deactivateResultMessage = message;
    Q_EMIT stateChanged();
}

void AccountManagementController::clearPendingVerification()
{
    m_pendingEmail.clear();
    m_pendingClientSecret.clear();
    m_pendingSid.clear();
}
