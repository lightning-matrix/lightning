//! C ABI for the passphrase vault document.
//!
//! Every returned string is a self-describing JSON object (`ok: true` with the
//! allow-listed secrets, or `ok: false` with a stable reason), allocated by
//! `CString::into_raw` and released by `mx_rust_free_cstring`. Errors carry a
//! category only: no path, passphrase, token or key ever reaches the caller's
//! log through this boundary.

use std::collections::BTreeMap;
use std::ffi::c_char;
use std::path::Path;

use age::secrecy::SecretString;
use serde_json::{Map, Value};

use crate::secretenvelope::EnvelopeError;
use crate::secretvault::{
    self, VaultAccount, VaultCredentials, VaultDocument, VaultError, VaultStoreKey,
};
use crate::storecrypt::StoreKind;

const STATE_KEY: &str = "stateStoreKey";
const EVENT_CACHE_KEY: &str = "eventCacheStoreKey";
const CRYPTO_KEY: &str = "cryptoStoreKey";
const MEDIA_KEY: &str = "mediaStoreKey";
const SEARCH_KEY: &str = "searchStoreKey";
const ACCESS_TOKEN: &str = "accessToken";
const REFRESH_TOKEN: &str = "refreshToken";
const OAUTH_CLIENT_ID: &str = "oauthClientId";
const NETWORK_ROUTE_PASSWORD: &str = "networkRoutePassword";

const STORE_NAMES: [(&str, StoreKind); 5] = [
    (STATE_KEY, StoreKind::State),
    (EVENT_CACHE_KEY, StoreKind::EventCache),
    (CRYPTO_KEY, StoreKind::Crypto),
    (MEDIA_KEY, StoreKind::Media),
    (SEARCH_KEY, StoreKind::Search),
];

fn store_name(kind: StoreKind) -> &'static str {
    STORE_NAMES
        .iter()
        .find(|(_, candidate)| *candidate == kind)
        .map(|(name, _)| *name)
        .unwrap_or("")
}

fn store_kind(name: &str) -> Option<StoreKind> {
    STORE_NAMES
        .iter()
        .find(|(candidate, _)| *candidate == name)
        .map(|(_, kind)| *kind)
}

fn error_code(error: VaultError) -> &'static str {
    match error {
        VaultError::Io(_) => "vault-unavailable",
        VaultError::Envelope(EnvelopeError::WrongPassphrase) => "wrong-passphrase",
        VaultError::Envelope(EnvelopeError::Tampered) => "vault-tampered",
        VaultError::Envelope(EnvelopeError::Truncated) => "vault-truncated",
        VaultError::Envelope(EnvelopeError::ExcessiveWork { .. }) => "excessive-work",
        VaultError::Envelope(EnvelopeError::NotAnAgeFile) => "not-a-vault",
        VaultError::Envelope(EnvelopeError::NotPassphraseEncrypted) => "not-passphrase-encrypted",
        VaultError::Envelope(_) => "vault-envelope-invalid",
        VaultError::TooLarge => "vault-too-large",
        VaultError::InvalidDocument => "invalid-document",
        VaultError::UnsupportedVersion(_) => "unsupported-version",
        VaultError::UnsupportedFormat => "unsupported-format",
        VaultError::AccountMismatch => "account-mismatch",
        VaultError::ProviderMismatch => "provider-mismatch",
        VaultError::InvalidKey => "invalid-key",
        VaultError::InjectedFailure => "write-interrupted",
    }
}

fn encode_key_hex(key: &[u8; 32]) -> String {
    key.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn hex_nibble(byte: u8) -> Option<u8> {
    match byte {
        b'0'..=b'9' => Some(byte - b'0'),
        b'a'..=b'f' => Some(byte - b'a' + 10),
        _ => None,
    }
}

fn decode_key_hex(value: &str) -> Option<[u8; 32]> {
    if value.len() != 64 {
        return None;
    }
    let mut key = [0u8; 32];
    for (index, chunk) in value.as_bytes().chunks_exact(2).enumerate() {
        key[index] = (hex_nibble(chunk[0])? << 4) | hex_nibble(chunk[1])?;
    }
    Some(key)
}

fn secrets_json(document: &VaultDocument) -> String {
    let mut secrets = Map::new();
    for (kind, stored) in &document.stores {
        secrets.insert(store_name(*kind).to_owned(), Value::String(encode_key_hex(&stored.key)));
    }
    if let Some(value) = &document.credentials.access_token {
        secrets.insert(ACCESS_TOKEN.to_owned(), Value::String(value.clone()));
    }
    if let Some(value) = &document.credentials.refresh_token {
        secrets.insert(REFRESH_TOKEN.to_owned(), Value::String(value.clone()));
    }
    if let Some(value) = &document.credentials.oauth_client_id {
        secrets.insert(OAUTH_CLIENT_ID.to_owned(), Value::String(value.clone()));
    }
    if let Some(value) = &document.credentials.network_route_password {
        secrets.insert(
            NETWORK_ROUTE_PASSWORD.to_owned(),
            Value::String(value.clone()),
        );
    }
    serde_json::json!({ "ok": true, "secrets": secrets }).to_string()
}

fn document_from_json(
    account: VaultAccount,
    provider_identity: String,
    secrets: &str,
) -> Result<VaultDocument, String> {
    let parsed: Value =
        serde_json::from_str(secrets).map_err(|_| "invalid-secrets-json".to_owned())?;
    let entries = parsed
        .as_object()
        .ok_or_else(|| "invalid-secrets-json".to_owned())?;
    let mut stores: BTreeMap<StoreKind, VaultStoreKey> = BTreeMap::new();
    let mut credentials = VaultCredentials::default();
    for (name, value) in entries {
        let text = value
            .as_str()
            .ok_or_else(|| "invalid-secret-value".to_owned())?;
        if let Some(kind) = store_kind(name) {
            let key = decode_key_hex(text).ok_or_else(|| "invalid-key".to_owned())?;
            stores.insert(kind, VaultStoreKey::from_key(kind, key));
            continue;
        }
        match name.as_str() {
            ACCESS_TOKEN => {
                credentials.access_token =
                    (!text.is_empty()).then(|| text.to_owned())
            }
            REFRESH_TOKEN => {
                credentials.refresh_token =
                    (!text.is_empty()).then(|| text.to_owned())
            }
            OAUTH_CLIENT_ID => {
                credentials.oauth_client_id =
                    (!text.is_empty()).then(|| text.to_owned())
            }
            NETWORK_ROUTE_PASSWORD => {
                credentials.network_route_password =
                    (!text.is_empty()).then(|| text.to_owned())
            }
            _ => return Err("unsupported-secret-name".to_owned()),
        }
    }
    Ok(VaultDocument {
        account,
        provider_identity,
        stores,
        credentials,
    })
}

#[allow(clippy::too_many_arguments)]
fn account(
    record_id: String,
    homeserver: String,
    user_id: String,
    device_id: String,
) -> VaultAccount {
    VaultAccount {
        record_id,
        homeserver,
        user_id,
        device_id,
    }
}

/// Reads and authenticates a vault. Returns `{"ok":true,"secrets":{…}}` or an
/// `error: <category>` string; a wrong passphrase, tampering, or another
/// account/provider never yields a partial document.
#[no_mangle]
pub unsafe extern "C" fn mx_rust_passphrase_vault_open(
    path: *const c_char,
    passphrase: *const c_char,
    record_id: *const c_char,
    homeserver: *const c_char,
    user_id: *const c_char,
    device_id: *const c_char,
    provider_identity: *const c_char,
) -> *mut c_char {
    crate::ffi_string(|| {
        let path = unsafe { crate::cstr_arg(path) }?;
        let passphrase = unsafe { crate::cstr_arg(passphrase) }?;
        let account = account(
            unsafe { crate::cstr_arg(record_id) }?,
            unsafe { crate::cstr_arg(homeserver) }?,
            unsafe { crate::cstr_arg(user_id) }?,
            unsafe { crate::cstr_arg(device_id) }?,
        );
        let provider = unsafe { crate::cstr_arg(provider_identity) }?;
        let document = secretvault::read(
            Path::new(&path),
            SecretString::from(passphrase),
            &account,
            &provider,
        )
        .map_err(error_code)?;
        Ok(secrets_json(&document))
    })
}

/// Writes the allow-listed secrets as one authenticated vault file, replacing
/// the previous file only after the new one is durable. Returns
/// `{"ok":true}` or `error: <category>`.
#[no_mangle]
pub unsafe extern "C" fn mx_rust_passphrase_vault_write(
    path: *const c_char,
    passphrase: *const c_char,
    record_id: *const c_char,
    homeserver: *const c_char,
    user_id: *const c_char,
    device_id: *const c_char,
    provider_identity: *const c_char,
    secrets: *const c_char,
) -> *mut c_char {
    crate::ffi_string(|| {
        let path = unsafe { crate::cstr_arg(path) }?;
        let passphrase = unsafe { crate::cstr_arg(passphrase) }?;
        let account = account(
            unsafe { crate::cstr_arg(record_id) }?,
            unsafe { crate::cstr_arg(homeserver) }?,
            unsafe { crate::cstr_arg(user_id) }?,
            unsafe { crate::cstr_arg(device_id) }?,
        );
        let provider = unsafe { crate::cstr_arg(provider_identity) }?;
        let secrets = unsafe { crate::cstr_arg(secrets) }?;
        let document = document_from_json(account, provider, &secrets)?;
        secretvault::write_atomic(Path::new(&path), SecretString::from(passphrase), &document)
            .map_err(error_code)?;
        Ok(serde_json::json!({ "ok": true }).to_string())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    use std::ffi::{CStr, CString};
    use std::fs;
    use std::path::PathBuf;

    const PASSPHRASE: &str = "vaultffi-test-passphrase";
    const OTHER_PASSPHRASE: &str = "vaultffi-other-passphrase";
    const PROVIDER: &str = "@alice:example.org";

    fn temp_path(tag: &str) -> PathBuf {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("clock after the epoch")
            .as_nanos();
        std::env::temp_dir().join(format!("lightning-vaultffi-{tag}-{nanos}.vault"))
    }

    fn take(pointer: *mut c_char) -> String {
        if pointer.is_null() {
            return String::new();
        }
        let value = unsafe { CStr::from_ptr(pointer) }
            .to_string_lossy()
            .into_owned();
        unsafe { crate::mx_rust_free_cstring(pointer) };
        value
    }

    fn c(value: &str) -> CString {
        CString::new(value).expect("no interior nul")
    }

    #[allow(clippy::too_many_arguments)]
    fn write(
        path: &Path,
        passphrase: &str,
        homeserver: &str,
        user_id: &str,
        device_id: &str,
        provider: &str,
        secrets: &str,
    ) -> String {
        let path = c(path.to_str().expect("utf8 temp path"));
        let passphrase = c(passphrase);
        let record = c("acct-ffi");
        let homeserver = c(homeserver);
        let user_id = c(user_id);
        let device_id = c(device_id);
        let provider = c(provider);
        let secrets = c(secrets);
        take(unsafe {
            mx_rust_passphrase_vault_write(
                path.as_ptr(),
                passphrase.as_ptr(),
                record.as_ptr(),
                homeserver.as_ptr(),
                user_id.as_ptr(),
                device_id.as_ptr(),
                provider.as_ptr(),
                secrets.as_ptr(),
            )
        })
    }

    fn open(
        path: &Path,
        passphrase: &str,
        homeserver: &str,
        user_id: &str,
        device_id: &str,
        provider: &str,
    ) -> String {
        let path = c(path.to_str().expect("utf8 temp path"));
        let passphrase = c(passphrase);
        let record = c("acct-ffi");
        let homeserver = c(homeserver);
        let user_id = c(user_id);
        let device_id = c(device_id);
        let provider = c(provider);
        take(unsafe {
            mx_rust_passphrase_vault_open(
                path.as_ptr(),
                passphrase.as_ptr(),
                record.as_ptr(),
                homeserver.as_ptr(),
                user_id.as_ptr(),
                device_id.as_ptr(),
                provider.as_ptr(),
            )
        })
    }

    fn secrets_json() -> String {
        format!(
            "{{\"{STATE_KEY}\":\"{}\",\"{ACCESS_TOKEN}\":\"access-token-fixture\",\
             \"{REFRESH_TOKEN}\":\"refresh-token-fixture\"}}",
            "11".repeat(32)
        )
    }

    fn parse(value: &str) -> Value {
        serde_json::from_str(value).expect("json reply")
    }

    #[test]
    fn the_c_abi_round_trips_the_allow_listed_secrets() {
        let path = temp_path("round-trip");
        let reply = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            &secrets_json(),
        );
        assert!(parse(&reply)["ok"].as_bool().unwrap_or(false), "{reply}");
        let reply = open(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
        );
        let value = parse(&reply);
        assert!(value["ok"].as_bool().unwrap_or(false), "{reply}");
        let secrets = value["secrets"].as_object().expect("secrets object");
        assert_eq!(secrets[STATE_KEY], Value::String("11".repeat(32)));
        assert_eq!(
            secrets[ACCESS_TOKEN],
            Value::String("access-token-fixture".to_owned())
        );
        assert_eq!(
            secrets[REFRESH_TOKEN],
            Value::String("refresh-token-fixture".to_owned())
        );
        let plaintext = fs::read_to_string(&path).unwrap_or_default();
        assert!(!plaintext.contains("access-token-fixture"));
        let _ = fs::remove_file(&path);
    }

    #[test]
    fn a_wrong_passphrase_returns_no_secrets() {
        let path = temp_path("wrong-passphrase");
        let reply = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            &secrets_json(),
        );
        assert!(parse(&reply)["ok"].as_bool().unwrap_or(false), "{reply}");
        let reply = open(
            &path,
            OTHER_PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
        );
        assert!(reply.contains("wrong-passphrase"), "{reply}");
        assert!(!reply.contains("access-token-fixture"));
        let _ = fs::remove_file(&path);
    }

    #[test]
    fn account_and_provider_substitution_are_refused() {
        let path = temp_path("substitution");
        let reply = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            &secrets_json(),
        );
        assert!(parse(&reply)["ok"].as_bool().unwrap_or(false), "{reply}");

        let other_account = open(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            "@bob:example.org",
            "LIGHTNINGDEVICE1",
            PROVIDER,
        );
        assert!(other_account.contains("account-mismatch"), "{other_account}");

        let other_provider = open(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            "@mallory:example.org",
        );
        assert!(other_provider.contains("provider-mismatch"), "{other_provider}");
        let _ = fs::remove_file(&path);
    }

    #[test]
    fn unknown_names_and_bad_keys_are_refused_before_writing() {
        let path = temp_path("invalid");
        let bad_name = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            "{\"proxyPassword\":\"fixture\"}",
        );
        assert!(bad_name.contains("unsupported-secret-name"), "{bad_name}");
        let bad_key = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            "{\"mediaStoreKey\":\"not-hex\"}",
        );
        assert!(bad_key.contains("invalid-key"), "{bad_key}");
        assert!(!path.exists());
    }

    #[test]
    fn empty_credential_values_are_absent_from_the_vault() {
        let path = temp_path("empty-credentials");
        let reply = write(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
            "{\"accessToken\":\"access-token-fixture\",\"refreshToken\":\"\"}",
        );
        assert!(parse(&reply)["ok"].as_bool().unwrap_or(false), "{reply}");

        let reply = open(
            &path,
            PASSPHRASE,
            "https://matrix.example.org",
            PROVIDER,
            "LIGHTNINGDEVICE1",
            PROVIDER,
        );
        let value = parse(&reply);
        assert!(value["ok"].as_bool().unwrap_or(false), "{reply}");
        let secrets = value["secrets"].as_object().expect("secrets object");
        assert_eq!(
            secrets[ACCESS_TOKEN],
            Value::String("access-token-fixture".to_owned())
        );
        assert!(!secrets.contains_key(REFRESH_TOKEN));
        let _ = fs::remove_file(&path);
    }
}
