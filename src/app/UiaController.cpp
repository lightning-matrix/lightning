#include "app/UiaController.h"

#include "matrix/MatrixClient.h"

#include <QCoreApplication>

UiaController::UiaController(QObject *parent)
    : QObject(parent)
{
}

void UiaController::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    onLoggedOut();
    if (m_client) {
        connect(m_client, &MatrixClient::uiaRequired, this,
                &UiaController::onUiaRequired);
        connect(m_client, &MatrixClient::deviceDeleteFinished, this,
                &UiaController::onDeleteFinished);
        connect(m_client, &MatrixClient::oauthManagementUrlReceived, this,
                &UiaController::onManagementUrl);
        connect(m_client, &MatrixClient::loggedOut, this,
                &UiaController::onLoggedOut);
    }
    Q_EMIT stateChanged();
}

bool UiaController::supported() const
{
    return m_client && m_client->supportsDeviceDeletion();
}

void UiaController::signOutDevices(const QStringList &deviceIds,
                                   const QString &currentDeviceId)
{
    if (!supported() || busy() || m_challengeActive)
        return;
    QStringList ids;
    for (const QString &id : deviceIds) {
        if (id.isEmpty() || id == currentDeviceId)
            continue;
        if (!ids.contains(id))
            ids.append(id);
    }
    if (ids.isEmpty())
        return;
    const quint64 opId = m_client->deleteDevices(ids);
    if (opId == 0) {
        Q_EMIT signOutFinished(
            false, describeCategory(QStringLiteral("network")));
        return;
    }
    m_deleteOp = opId;
    Q_EMIT stateChanged();
}

void UiaController::applyChallenge(bool hasPasswordStage, bool wrongPassword,
                                   const QStringList &stages)
{
    ++m_challengeSeq;
    m_challengeActive = true;
    m_passwordStage = hasPasswordStage;
    m_wrongPassword = wrongPassword;
    m_stages = stages;
    Q_EMIT stateChanged();
}

bool UiaController::trackOperation(quint64 opId)
{
    if (opId == 0 || m_deleteOp != 0 || m_op != 0)
        return false;
    m_op = opId;
    if (m_pendingChallengeId == opId) {
        const bool hasPassword = m_pendingHasPassword;
        const bool wrong = m_pendingWrongPassword;
        const QStringList stages = m_pendingStages;
        m_pendingChallengeId = 0;
        applyChallenge(hasPassword, wrong, stages);
        return true;
    }
    Q_EMIT stateChanged();
    return true;
}

void UiaController::clearOperation(quint64 opId)
{
    if (m_pendingChallengeId == opId)
        m_pendingChallengeId = 0;
    if (opId == 0 || opId != m_op)
        return;
    m_op = 0;
    clearChallenge();
    Q_EMIT stateChanged();
}

void UiaController::submitPassword(const QString &password)
{
    const quint64 op = activeOp();
    if (!m_client || !m_challengeActive || op == 0 || password.isEmpty()) {
        return;
    }
    const int challengeSeq = m_challengeSeq;
    const bool accepted = m_client->uiaSubmitPassword(op, password);
    if (!accepted) {
        const bool wasDelete = op == m_deleteOp;
        if (wasDelete)
            m_deleteOp = 0;
        else
            m_op = 0;
        clearChallenge();
        if (wasDelete) {
            Q_EMIT signOutFinished(
                false, describeCategory(QStringLiteral("network")));
        } else {
            Q_EMIT operationCancelled(op);
        }
        Q_EMIT stateChanged();
        return;
    }
    // A synchronous backend may already have re-challenged inside the call.
    if (m_challengeSeq == challengeSeq) {
        m_challengeActive = false;
        m_wrongPassword = false;
    }
    Q_EMIT stateChanged();
}

void UiaController::cancel()
{
    const quint64 op = activeOp();
    if (!m_client || op == 0) {
        clearChallenge();
        Q_EMIT stateChanged();
        return;
    }
    m_client->uiaCancel(op);
    const bool wasDelete = op == m_deleteOp;
    if (wasDelete)
        m_deleteOp = 0;
    else
        m_op = 0;
    clearChallenge();
    if (wasDelete) {
        Q_EMIT signOutFinished(
            false,
            QCoreApplication::translate("UiaController",
                                        "Sign-out was cancelled."));
    } else {
        Q_EMIT operationCancelled(op);
    }
    Q_EMIT stateChanged();
}

void UiaController::requestManagementUrl(const QString &deviceId)
{
    if (!m_client || m_urlOp != 0)
        return;
    const quint64 opId = m_client->requestOAuthManagementUrl(deviceId);
    if (opId == 0)
        return;
    m_urlOp = opId;
    Q_EMIT stateChanged();
}

void UiaController::onUiaRequired(quint64 uiaId, bool hasPasswordStage,
                                  bool wrongPassword,
                                  const QStringList &stages)
{
    if (uiaId == 0)
        return;
    if (uiaId != m_deleteOp && uiaId != m_op) {
        // A backend may answer before its caller tracked the op; hold the
        // challenge until trackOperation claims it.
        m_pendingChallengeId = uiaId;
        m_pendingHasPassword = hasPasswordStage;
        m_pendingWrongPassword = wrongPassword;
        m_pendingStages = stages;
        return;
    }
    applyChallenge(hasPasswordStage, wrongPassword, stages);
}

void UiaController::onDeleteFinished(quint64 opId, bool ok,
                                     const QString &category)
{
    if (opId == 0 || opId != m_deleteOp)
        return;
    m_deleteOp = 0;
    clearChallenge();
    if (ok) {
        Q_EMIT signOutFinished(
            true, QCoreApplication::translate("UiaController",
                                              "The session was signed out."));
    } else {
        Q_EMIT signOutFinished(false, describeCategory(category));
    }
    Q_EMIT stateChanged();
}

void UiaController::onManagementUrl(quint64 opId, bool ok, const QString &url)
{
    if (opId == 0 || opId != m_urlOp)
        return;
    m_urlOp = 0;
    if (ok && !url.isEmpty())
        Q_EMIT managementUrlReady(url);
    else
        Q_EMIT signOutFinished(
            false,
            QCoreApplication::translate(
                "UiaController",
                "The account's session-management page could not be "
                "determined."));
    Q_EMIT stateChanged();
}

void UiaController::onLoggedOut()
{
    // A later account must never be able to answer this one's challenge.
    m_deleteOp = 0;
    m_op = 0;
    m_pendingChallengeId = 0;
    m_urlOp = 0;
    clearChallenge();
    Q_EMIT stateChanged();
}

void UiaController::clearChallenge()
{
    m_challengeActive = false;
    m_passwordStage = false;
    m_wrongPassword = false;
    m_stages.clear();
}

QString UiaController::describeCategory(const QString &category)
{
    if (category == QLatin1String("forbidden")) {
        return QCoreApplication::translate(
            "UiaController",
            "The server refused the sign-out. The password may be wrong, "
            "or the session may not be yours to remove.");
    }
    if (category == QLatin1String("not_found")) {
        return QCoreApplication::translate(
            "UiaController", "That session no longer exists.");
    }
    if (category == QLatin1String("rate_limited")) {
        return QCoreApplication::translate(
            "UiaController",
            "The server is rate limiting this action. Try again shortly.");
    }
    return QCoreApplication::translate(
        "UiaController", "Could not reach the server. Try again.");
}
