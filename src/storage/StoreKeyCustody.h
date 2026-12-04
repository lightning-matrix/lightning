#pragma once

#include <QByteArray>
#include <QString>

class SecretStore;

namespace matrix::store_key {

enum class StoreKeyKind { State, EventCache, Crypto, Media, Search };

// Exactly one outcome for one key, so a locked or damaged provider is never
// mistaken for a fresh store.
enum class ResolutionState {
    Present,
    AbsentConfirmed,
    Locked,
    Unreadable,
    Corrupt,
    Unsupported,
};

inline constexpr int kKeyBytes = 32;

// The recorded account, not a typed login: accountRecordId is the stored store
// slug and secretOwner the recorded canonical id the provider indexes by.
struct AccountBinding {
    QString accountRecordId;
    QString secretOwner;

    bool isBound() const
    {
        return !accountRecordId.trimmed().isEmpty()
               && !secretOwner.trimmed().isEmpty();
    }
};

struct Resolution {
    ResolutionState state = ResolutionState::Unreadable;
    bool created = false;
    QByteArray key;
};

const char *secretName(StoreKeyKind kind);

const char *describe(ResolutionState state);

Resolution read(SecretStore *store, const AccountBinding &account,
                StoreKeyKind kind);

// freshOwnership is the caller's proof that no store of this kind exists yet.
// It is necessary, never sufficient: only a confirmed miss can create.
Resolution resolve(SecretStore *store, const AccountBinding &account,
                   StoreKeyKind kind, bool freshOwnership);

}
