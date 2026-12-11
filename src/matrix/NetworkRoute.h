#pragma once

#include <QByteArray>
#include <QString>
#include <QVariantMap>

class SecretStore;
class SettingsManager;

namespace matrix::network_route {

inline constexpr char kSecretName[] = "networkRoutePassword";
// Secret-store owner for the sign-in screen's pending route password: no
// account exists yet, so it cannot sit under a user id.
inline constexpr char kPendingSecretUserId[] = "@pending-network-route:pending.invalid";

enum class Kind { None, Http, Socks5 };

struct Route {
    Kind kind = Kind::None;
    QString host;
    int port = 0;
    QString username;
};

enum class PasswordChange { Keep, Replace, Clear };

Kind kindFromName(const QString &name);
QString kindName(Kind kind);

QString validate(const Route &route);

Route fromRecord(const QVariantMap &record);
QVariantMap toRecord(const Route &route);

Route load(const SettingsManager *settings, const QString &userId);

QString save(SettingsManager *settings, SecretStore *store, const QString &userId,
             const Route &route, PasswordChange change, const QString &password);

QVariantMap summary(const SettingsManager *settings, const SecretStore *store,
                    const QString &userId);

// What mx_rust_set_network_route takes: {"state":"none"} for an account with
// no route (or none saved), {"state":"unavailable"} for a route that cannot
// be used now, else {"state":"configured",...}. SENSITIVE when it carries a
// password: the caller scrubs it.
QByteArray rustJson(const SettingsManager *settings, const SecretStore *store,
                    const QString &userId);

QByteArray rustJsonForSignIn(const SettingsManager *settings, const SecretStore *store,
                             const QString &homeserver, const QString &userId = {});

// The route chosen before sign-in (the login screen's editor). Kept as the
// pending default across failed or cancelled attempts; adoptPending moves
// it, password included, onto the account a successful sign-in created.
Route loadPending(const SettingsManager *settings);
bool pendingConfigured(const SettingsManager *settings);
QString savePending(SettingsManager *settings, SecretStore *store, const Route &route,
                    PasswordChange change, const QString &password);
QVariantMap pendingSummary(const SettingsManager *settings, const SecretStore *store);
QByteArray rustJsonPending(const SettingsManager *settings, const SecretStore *store);
bool adoptPending(SettingsManager *settings, SecretStore *store, const QString &userId);

QString serverKey(const QString &homeserverOrServerName);

QString describeJson(const QByteArray &json);

}
