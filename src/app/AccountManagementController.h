#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>

#include <functional>

class MatrixClient;
class UiaController;

// Settings → Account → Email addresses and Deactivate account.
//
// The token request's client secret and sid live only in members: no
// property or signal ever carries them, and nothing here logs an email
// address, a sid or a secret. Adding an email and deactivating park in the
// shared UIA slot (via UiaController), so the existing password dialog
// answers them. A successful deactivation emits deactivated(); AppController
// turns exactly that into the ordinary local account removal.
//
// OAuth (MAS) accounts get no native forms: both sections route to the
// account page instead. A server that turns m.3pid_changes off gates only
// the email section.
class AccountManagementController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString emailsMode READ emailsMode NOTIFY stateChanged)
    Q_PROPERTY(QString deactivateMode READ deactivateMode NOTIFY stateChanged)
    Q_PROPERTY(QString managementUrl READ managementUrl NOTIFY stateChanged)
    Q_PROPERTY(QVariantList emails READ emails NOTIFY stateChanged)
    Q_PROPERTY(bool awaitingVerification READ awaitingVerification NOTIFY stateChanged)
    Q_PROPERTY(QString emailResultMessage READ emailResultMessage NOTIFY stateChanged)
    Q_PROPERTY(bool emailResultOk READ emailResultOk NOTIFY stateChanged)
    Q_PROPERTY(QString deactivateResultMessage READ deactivateResultMessage NOTIFY stateChanged)
    Q_PROPERTY(bool deactivateResultOk READ deactivateResultOk NOTIFY stateChanged)

public:
    static constexpr const char *kConfirmationWord = "deactivate";

    explicit AccountManagementController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setUiaController(UiaController *uia);
    void setOAuthAccountCheck(std::function<bool()> check);

    bool available() const;
    bool busy() const
    {
        return m_tokenOp != 0 || m_addOp != 0 || m_deleteOp != 0
               || m_deactivateOp != 0 || m_listOp != 0;
    }
    QString emailsMode() const;
    QString deactivateMode() const;
    QString managementUrl() const { return m_managementUrl; }
    QVariantList emails() const { return m_emails; }
    bool awaitingVerification() const { return m_awaitingVerification; }
    QString emailResultMessage() const { return m_emailResultMessage; }
    bool emailResultOk() const { return m_emailResultOk; }
    QString deactivateResultMessage() const { return m_deactivateResultMessage; }
    bool deactivateResultOk() const { return m_deactivateResultOk; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE bool requestEmail(const QString &email);
    Q_INVOKABLE bool confirmEmailVerified();
    Q_INVOKABLE void cancelAddEmail();
    Q_INVOKABLE bool removeEmail(const QString &email);
    Q_INVOKABLE bool deactivateAccount(const QString &confirmation, bool erase);
    Q_INVOKABLE void clearResults();

    static bool confirmationMatches(const QString &confirmation);
    static QString localEmailProblem(const QString &email);
    static QString describeEmail(const QString &category);
    static QString describeDeactivate(const QString &category);

Q_SIGNALS:
    void stateChanged();
    void deactivated();

private Q_SLOTS:
    void onProbed(quint64 opId, bool known, bool canChange3pid, bool isOAuth,
                  const QString &managementUrl);
    void onEmails(quint64 opId, bool ok, const QVariantList &emails,
                  const QString &category);
    void onTokenFinished(quint64 opId, bool ok, const QString &sid,
                         const QString &category);
    void onAddFinished(quint64 opId, bool ok, const QString &category);
    void onDeleteFinished(quint64 opId, bool ok, const QString &category);
    void onDeactivateFinished(quint64 opId, bool ok, const QString &category);
    void onUiaCancelled(quint64 opId);
    void onLoggedOut();
    void onLoggedIn();

private:
    void setEmailResult(bool ok, const QString &message);
    void setDeactivateResult(bool ok, const QString &message);
    void startList();
    void clearPendingVerification();
    bool oauthAccount() const;

    MatrixClient *m_client = nullptr;
    UiaController *m_uia = nullptr;
    std::function<bool()> m_oauthCheck;
    quint64 m_probeOp = 0;
    quint64 m_listOp = 0;
    quint64 m_tokenOp = 0;
    quint64 m_addOp = 0;
    quint64 m_deleteOp = 0;
    quint64 m_deactivateOp = 0;
    bool m_probeWanted = false;
    bool m_probeKnown = false;
    bool m_canChange3pid = true;
    bool m_probeOAuth = false;
    QString m_managementUrl;
    QVariantList m_emails;
    bool m_awaitingVerification = false;
    QString m_pendingEmail;
    QString m_pendingClientSecret;
    QString m_pendingSid;
    QString m_lastTokenEmail;
    quint64 m_tokenAttempt = 0;
    QString m_emailResultMessage;
    bool m_emailResultOk = false;
    bool m_freshEmailSuccess = false;
    QString m_deactivateResultMessage;
    bool m_deactivateResultOk = false;
};
