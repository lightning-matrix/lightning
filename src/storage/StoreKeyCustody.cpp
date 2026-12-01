#include "storage/StoreKeyCustody.h"

#include "storage/SecretStore.h"

#include <QRandomGenerator>

namespace matrix::store_key {

namespace {

void scrub(QByteArray &bytes)
{
    bytes.fill('\0');
    bytes.clear();
}

void scrub(QString &text)
{
    text.fill(QLatin1Char('0'));
    text.clear();
}

QByteArray decode(const QString &value)
{
    if (value.size() != kKeyBytes * 2)
        return {};
    for (const QChar c : value) {
        const bool hex = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
                         || (c >= QLatin1Char('a') && c <= QLatin1Char('f'));
        if (!hex)
            return {};
    }
    QByteArray raw = value.toLatin1();
    QByteArray key = QByteArray::fromHex(raw);
    scrub(raw);
    return key;
}

const char *nameFor(StoreKeyKind kind)
{
    switch (kind) {
    case StoreKeyKind::State: return "stateStoreKey";
    case StoreKeyKind::EventCache: return "eventCacheStoreKey";
    case StoreKeyKind::Crypto: return "cryptoStoreKey";
    case StoreKeyKind::Media: return "mediaStoreKey";
    case StoreKeyKind::Search: return "searchStoreKey";
    }
    return nullptr;
}

bool known(StoreKeyKind kind)
{
    return nameFor(kind) != nullptr;
}

}

const char *secretName(StoreKeyKind kind)
{
    return nameFor(kind);
}

const char *describe(ResolutionState state)
{
    switch (state) {
    case ResolutionState::Present: return "present";
    case ResolutionState::AbsentConfirmed: return "absent";
    case ResolutionState::Locked: return "locked";
    case ResolutionState::Unreadable: return "unreadable";
    case ResolutionState::Corrupt: return "corrupt";
    case ResolutionState::Unsupported: return "unsupported";
    }
    return "unreadable";
}

Resolution read(SecretStore *store, const AccountBinding &account,
                StoreKeyKind kind)
{
    Resolution out;
    if (!known(kind) || !account.isBound()) {
        out.state = ResolutionState::Unsupported;
        return out;
    }
    if (!store || !store->isAvailable())
        return out;

    QString value =
        store->readSecret(account.secretOwner, QLatin1String(nameFor(kind)));
    if (value.isEmpty()) {
        // Probing a miss is what separates a locked keyring from an error;
        // an unlocked store answers without prompting.
        if (!store->unlockedForWriting()) {
            out.state = ResolutionState::Locked;
            return out;
        }
        if (store->lastReadFailed())
            return out;
        const bool vouched = !store->missesAreInconclusive();
        out.state = vouched ? ResolutionState::AbsentConfirmed
                            : ResolutionState::Unreadable;
        return out;
    }

    if (store->lastReadFailed()) {
        scrub(value);
        return out;
    }
    QByteArray key = decode(value);
    scrub(value);
    if (key.size() != kKeyBytes) {
        out.state = ResolutionState::Corrupt;
        return out;
    }
    out.state = ResolutionState::Present;
    out.key = key;
    scrub(key);
    return out;
}

Resolution resolve(SecretStore *store, const AccountBinding &account,
                   StoreKeyKind kind, bool freshOwnership)
{
    Resolution out = read(store, account, kind);
    if (out.state != ResolutionState::AbsentConfirmed || !freshOwnership)
        return out;

    if (!store || !store->isAvailable()) {
        out.state = ResolutionState::Unreadable;
        return out;
    }
    if (!store->unlockedForWriting()) {
        out.state = ResolutionState::Locked;
        return out;
    }
    if (store->missesAreInconclusive()) {
        out.state = ResolutionState::Unreadable;
        return out;
    }
    if (!store->isSecure() && kind != StoreKeyKind::Media) {
        out.state = ResolutionState::Unsupported;
        return out;
    }

    QByteArray key(kKeyBytes, Qt::Uninitialized);
    QRandomGenerator::system()->generate(key.begin(), key.end());
    QByteArray hex = key.toHex();
    QString encoded = QString::fromLatin1(hex);
    scrub(hex);
    const bool stored =
        store->storeSecret(account.secretOwner, QLatin1String(nameFor(kind)),
                           encoded);
    // A key that was not kept would encrypt a store nothing can open at the
    // next start, so it is used only after the exact bytes come back.
    QString back = stored
        ? store->readSecret(account.secretOwner,
                            QLatin1String(nameFor(kind)))
        : QString();
    const bool answered = stored && !store->lastReadFailed();
    const bool confirmed = answered && back == encoded;
    scrub(back);
    scrub(encoded);
    if (confirmed) {
        out.state = ResolutionState::Present;
        out.created = true;
        out.key = key;
    } else if (answered) {
        out.state = ResolutionState::Corrupt;
    } else {
        out.state = ResolutionState::Unreadable;
    }
    scrub(key);
    return out;
}

}
