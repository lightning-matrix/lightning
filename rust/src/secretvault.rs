//! The bounded account-secret vault document and its atomic private-file store.
//!
//! The ciphertext is the PJ-EHM-12 age envelope; this module only owns the
//! versioned allow-list document inside it. The document is parsed only after
//! the envelope has authenticated its final chunk, and it is bound to the
//! recorded account and provider identity before any key is returned.
#![allow(dead_code)]

use std::{
    collections::BTreeMap,
    fmt,
    fs::{self, File, OpenOptions},
    io::{self, Read, Write},
    path::Path,
    sync::atomic::{AtomicU64, Ordering},
};

use age::secrecy::SecretString;
use serde::de::{self, MapAccess, Visitor};
use serde::{Deserialize, Deserializer};

use crate::secretenvelope::{self, EnvelopeBinding, EnvelopeError, EnvelopePurpose};
use crate::storecrypt::StoreKind;

/// Maximum decrypted vault document and on-disk vault file.
pub(crate) const MAX_VAULT_BYTES: usize = 4 * 1024 * 1024;
const MAX_VAULT_FILE_BYTES: usize = 4 * 1024 * 1024;

const VAULT_FORMAT: &str = "lightning-secret-vault";
const VAULT_VERSION: u32 = 1;
const MAX_IDENTIFIER_BYTES: usize = 128;
const MAX_HOMESERVER_BYTES: usize = 512;
const MAX_USER_ID_BYTES: usize = 255;
const MAX_DEVICE_ID_BYTES: usize = 255;
const KEY_HEX_LEN: usize = 64;
const KEY_ID_HEX_LEN: usize = 32;

const DOCUMENT_FIELDS: &[&str] = &[
    "format",
    "version",
    "provider_identity",
    "account",
    "stores",
    "credentials",
];
const ACCOUNT_FIELDS: &[&str] = &["record_id", "homeserver", "user_id", "device_id"];
const STORE_KEY_FIELDS: &[&str] = &["key_id", "key"];
const CREDENTIAL_FIELDS: &[&str] = &[
    "accessToken",
    "refreshToken",
    "oauthClientId",
    "networkRoutePassword",
];

const ACCESS_TOKEN: &str = "accessToken";
const REFRESH_TOKEN: &str = "refreshToken";
const OAUTH_CLIENT_ID: &str = "oauthClientId";
const NETWORK_ROUTE_PASSWORD: &str = "networkRoutePassword";

static TEMP_COUNTER: AtomicU64 = AtomicU64::new(1);

#[derive(Clone, PartialEq, Eq)]
pub(crate) struct VaultAccount {
    pub(crate) record_id: String,
    pub(crate) homeserver: String,
    pub(crate) user_id: String,
    pub(crate) device_id: String,
}

#[derive(Clone, PartialEq, Eq)]
pub(crate) struct VaultStoreKey {
    pub(crate) key: [u8; 32],
    pub(crate) key_id: String,
}

impl VaultStoreKey {
    pub(crate) fn from_key(kind: StoreKind, key: [u8; 32]) -> Self {
        Self {
            key_id: typed_key_id(kind, &key),
            key,
        }
    }
}

#[derive(Clone, Default, PartialEq, Eq)]
pub(crate) struct VaultCredentials {
    pub(crate) access_token: Option<String>,
    pub(crate) refresh_token: Option<String>,
    pub(crate) oauth_client_id: Option<String>,
    pub(crate) network_route_password: Option<String>,
}

#[derive(Clone, PartialEq, Eq)]
pub(crate) struct VaultDocument {
    pub(crate) account: VaultAccount,
    pub(crate) provider_identity: String,
    pub(crate) stores: BTreeMap<StoreKind, VaultStoreKey>,
    pub(crate) credentials: VaultCredentials,
}

#[derive(Debug)]
pub(crate) enum VaultError {
    Io(io::Error),
    Envelope(EnvelopeError),
    TooLarge,
    InvalidDocument,
    UnsupportedVersion(u32),
    UnsupportedFormat,
    AccountMismatch,
    ProviderMismatch,
    InvalidKey,
    InjectedFailure,
}

impl fmt::Display for VaultError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Io(error) => write!(f, "vault I/O error: {error}"),
            Self::Envelope(error) => write!(f, "vault envelope error: {error}"),
            Self::TooLarge => write!(f, "vault document exceeds its bound"),
            Self::InvalidDocument => write!(f, "vault document is malformed"),
            Self::UnsupportedVersion(version) => {
                write!(f, "unsupported vault version {version}")
            }
            Self::UnsupportedFormat => write!(f, "unsupported vault format"),
            Self::AccountMismatch => write!(f, "vault account does not match"),
            Self::ProviderMismatch => write!(f, "vault provider identity does not match"),
            Self::InvalidKey => write!(f, "vault store key is invalid"),
            Self::InjectedFailure => write!(f, "vault replacement was interrupted"),
        }
    }
}

impl std::error::Error for VaultError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Io(error) => Some(error),
            Self::Envelope(error) => Some(error),
            _ => None,
        }
    }
}

impl From<io::Error> for VaultError {
    fn from(error: io::Error) -> Self {
        Self::Io(error)
    }
}

fn secret_name(kind: StoreKind) -> &'static str {
    match kind {
        StoreKind::State => "stateStoreKey",
        StoreKind::EventCache => "eventCacheStoreKey",
        StoreKind::Crypto => "cryptoStoreKey",
        StoreKind::Media => "mediaStoreKey",
        StoreKind::Search => "searchStoreKey",
    }
}

fn store_kind_for_name(name: &str) -> Option<StoreKind> {
    StoreKind::ALL
        .into_iter()
        .find(|kind| secret_name(*kind) == name)
}

/// Serializes an already validated document as canonical JSON.
fn serialize_document(document: &VaultDocument) -> Result<Vec<u8>, VaultError> {
    validate_document(document)?;

    let account = serde_json::json!({
        "record_id": document.account.record_id,
        "homeserver": document.account.homeserver,
        "user_id": document.account.user_id,
        "device_id": document.account.device_id,
    });

    let mut stores = serde_json::Map::new();
    for (kind, stored) in &document.stores {
        stores.insert(
            secret_name(*kind).to_owned(),
            serde_json::json!({
                "key_id": stored.key_id,
                "key": encode_key_hex(&stored.key),
            }),
        );
    }

    let mut credentials = serde_json::Map::new();
    if let Some(token) = &document.credentials.access_token {
        credentials.insert(ACCESS_TOKEN.to_owned(), token.clone().into());
    }
    if let Some(token) = &document.credentials.refresh_token {
        credentials.insert(REFRESH_TOKEN.to_owned(), token.clone().into());
    }
    if let Some(client) = &document.credentials.oauth_client_id {
        credentials.insert(OAUTH_CLIENT_ID.to_owned(), client.clone().into());
    }
    if let Some(password) = &document.credentials.network_route_password {
        credentials.insert(
            NETWORK_ROUTE_PASSWORD.to_owned(),
            password.clone().into(),
        );
    }

    let root = serde_json::json!({
        "format": VAULT_FORMAT,
        "version": VAULT_VERSION,
        "provider_identity": document.provider_identity,
        "account": account,
        "stores": stores,
        "credentials": credentials,
    });
    let bytes = serde_json::to_vec(&root).map_err(|_| VaultError::InvalidDocument)?;
    if bytes.len() > MAX_VAULT_BYTES {
        return Err(VaultError::TooLarge);
    }
    Ok(bytes)
}

fn validate_document(document: &VaultDocument) -> Result<(), VaultError> {
    validate_account(&document.account)?;
    if !valid_canonical_identity(&document.provider_identity) {
        return Err(VaultError::InvalidDocument);
    }
    if document.stores.len() > StoreKind::ALL.len() {
        return Err(VaultError::InvalidKey);
    }
    for (kind, stored) in &document.stores {
        if stored.key_id != typed_key_id(*kind, &stored.key) {
            return Err(VaultError::InvalidKey);
        }
    }
    if !valid_optional_secret(&document.credentials.access_token)
        || !valid_optional_secret(&document.credentials.refresh_token)
        || !valid_optional_secret(&document.credentials.oauth_client_id)
        || !valid_optional_secret(&document.credentials.network_route_password)
    {
        return Err(VaultError::InvalidDocument);
    }
    Ok(())
}

fn validate_account(account: &VaultAccount) -> Result<(), VaultError> {
    if !valid_binding_identifier(&account.record_id)
        || !valid_canonical_text(&account.homeserver, MAX_HOMESERVER_BYTES)
        || !valid_user_id(&account.user_id)
        || !valid_canonical_text(&account.device_id, MAX_DEVICE_ID_BYTES)
    {
        return Err(VaultError::InvalidDocument);
    }
    Ok(())
}

fn valid_binding_identifier(value: &str) -> bool {
    !value.is_empty()
        && value.len() <= MAX_IDENTIFIER_BYTES
        && value.bytes().all(|byte| {
            byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b':' | b'@')
        })
}

fn valid_canonical_identity(value: &str) -> bool {
    valid_canonical_text(value, MAX_USER_ID_BYTES)
}

// Identities and tokens are compared byte for byte, so whitespace and control
// aliases are never accepted as a second spelling of one value.
fn valid_canonical_text(value: &str, maximum: usize) -> bool {
    !value.is_empty()
        && value.len() <= maximum
        && !value
            .chars()
            .any(|character| character.is_control() || character.is_whitespace())
}

fn valid_user_id(value: &str) -> bool {
    value.starts_with('@')
        && value.len() <= MAX_USER_ID_BYTES
        && valid_canonical_text(value, MAX_USER_ID_BYTES)
        && value
            .split_once(':')
            .is_some_and(|(local, server)| !local.is_empty() && !server.is_empty())
}

fn valid_optional_secret(value: &Option<String>) -> bool {
    match value {
        None => true,
        Some(secret) => !secret.is_empty() && !secret.chars().any(char::is_control),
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
    if value.len() != KEY_HEX_LEN {
        return None;
    }
    let mut key = [0u8; 32];
    for (index, chunk) in value.as_bytes().chunks_exact(2).enumerate() {
        key[index] = (hex_nibble(chunk[0])? << 4) | hex_nibble(chunk[1])?;
    }
    Some(key)
}

fn valid_key_id(value: &str) -> bool {
    value.len() == KEY_ID_HEX_LEN
        && value
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

/// Matches the marker's fingerprint for state, event-cache, crypto and search;
/// media keeps its pre-existing fingerprint domain.
fn typed_key_id(kind: StoreKind, key: &[u8; 32]) -> String {
    if kind == StoreKind::Media {
        crate::mediastore::key_id(key)
    } else {
        crate::mediastore::store_key_id(kind, key)
    }
}

struct RawDocument {
    format: String,
    version: u32,
    provider_identity: String,
    account: RawAccount,
    stores: RawStores,
    credentials: RawCredentials,
}

struct RawAccount {
    record_id: String,
    homeserver: String,
    user_id: String,
    device_id: String,
}

struct RawStoreKey {
    key_id: String,
    key: String,
}

struct RawStores(BTreeMap<StoreKind, RawStoreKey>);

struct RawCredentials {
    access_token: Option<String>,
    refresh_token: Option<String>,
    oauth_client_id: Option<String>,
    network_route_password: Option<String>,
}

impl<'de> Deserialize<'de> for RawDocument {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct DocumentVisitor;

        impl<'de> Visitor<'de> for DocumentVisitor {
            type Value = RawDocument;

            fn expecting(&self, formatter: &mut fmt::Formatter) -> fmt::Result {
                formatter.write_str("a vault document object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut format = None;
                let mut version = None;
                let mut provider_identity = None;
                let mut account = None;
                let mut stores = None;
                let mut credentials = None;
                while let Some(key) = map.next_key::<String>()? {
                    match key.as_str() {
                        "format" => {
                            reject_duplicate::<_, A::Error>(&format)?;
                            format = Some(map.next_value()?);
                        }
                        "version" => {
                            reject_duplicate::<_, A::Error>(&version)?;
                            version = Some(map.next_value()?);
                        }
                        "provider_identity" => {
                            reject_duplicate::<_, A::Error>(&provider_identity)?;
                            provider_identity = Some(map.next_value()?);
                        }
                        "account" => {
                            reject_duplicate::<_, A::Error>(&account)?;
                            account = Some(map.next_value()?);
                        }
                        "stores" => {
                            reject_duplicate::<_, A::Error>(&stores)?;
                            stores = Some(map.next_value()?);
                        }
                        "credentials" => {
                            reject_duplicate::<_, A::Error>(&credentials)?;
                            credentials = Some(map.next_value()?);
                        }
                        _ => return Err(de::Error::unknown_field(&key, DOCUMENT_FIELDS)),
                    }
                }
                Ok(RawDocument {
                    format: format.ok_or_else(|| de::Error::missing_field("format"))?,
                    version: version.ok_or_else(|| de::Error::missing_field("version"))?,
                    provider_identity: provider_identity
                        .ok_or_else(|| de::Error::missing_field("provider_identity"))?,
                    account: account.ok_or_else(|| de::Error::missing_field("account"))?,
                    stores: stores.ok_or_else(|| de::Error::missing_field("stores"))?,
                    credentials: credentials
                        .ok_or_else(|| de::Error::missing_field("credentials"))?,
                })
            }
        }

        deserializer.deserialize_map(DocumentVisitor)
    }
}

fn reject_duplicate<T, E: de::Error>(seen: &Option<T>) -> Result<(), E> {
    if seen.is_some() {
        Err(E::duplicate_field("field"))
    } else {
        Ok(())
    }
}

impl<'de> Deserialize<'de> for RawAccount {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct AccountVisitor;

        impl<'de> Visitor<'de> for AccountVisitor {
            type Value = RawAccount;

            fn expecting(&self, formatter: &mut fmt::Formatter) -> fmt::Result {
                formatter.write_str("a vault account object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut record_id = None;
                let mut homeserver = None;
                let mut user_id = None;
                let mut device_id = None;
                while let Some(key) = map.next_key::<String>()? {
                    match key.as_str() {
                        "record_id" => {
                            reject_duplicate::<_, A::Error>(&record_id)?;
                            record_id = Some(map.next_value()?);
                        }
                        "homeserver" => {
                            reject_duplicate::<_, A::Error>(&homeserver)?;
                            homeserver = Some(map.next_value()?);
                        }
                        "user_id" => {
                            reject_duplicate::<_, A::Error>(&user_id)?;
                            user_id = Some(map.next_value()?);
                        }
                        "device_id" => {
                            reject_duplicate::<_, A::Error>(&device_id)?;
                            device_id = Some(map.next_value()?);
                        }
                        _ => return Err(de::Error::unknown_field(&key, ACCOUNT_FIELDS)),
                    }
                }
                Ok(RawAccount {
                    record_id: record_id.ok_or_else(|| de::Error::missing_field("record_id"))?,
                    homeserver: homeserver.ok_or_else(|| de::Error::missing_field("homeserver"))?,
                    user_id: user_id.ok_or_else(|| de::Error::missing_field("user_id"))?,
                    device_id: device_id.ok_or_else(|| de::Error::missing_field("device_id"))?,
                })
            }
        }

        deserializer.deserialize_map(AccountVisitor)
    }
}

impl<'de> Deserialize<'de> for RawStoreKey {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct StoreKeyVisitor;

        impl<'de> Visitor<'de> for StoreKeyVisitor {
            type Value = RawStoreKey;

            fn expecting(&self, formatter: &mut fmt::Formatter) -> fmt::Result {
                formatter.write_str("a vault store key object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut key_id = None;
                let mut key = None;
                while let Some(name) = map.next_key::<String>()? {
                    match name.as_str() {
                        "key_id" => {
                            reject_duplicate::<_, A::Error>(&key_id)?;
                            key_id = Some(map.next_value()?);
                        }
                        "key" => {
                            reject_duplicate::<_, A::Error>(&key)?;
                            key = Some(map.next_value()?);
                        }
                        _ => return Err(de::Error::unknown_field(&name, STORE_KEY_FIELDS)),
                    }
                }
                Ok(RawStoreKey {
                    key_id: key_id.ok_or_else(|| de::Error::missing_field("key_id"))?,
                    key: key.ok_or_else(|| de::Error::missing_field("key"))?,
                })
            }
        }

        deserializer.deserialize_map(StoreKeyVisitor)
    }
}

impl<'de> Deserialize<'de> for RawStores {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct StoresVisitor;

        impl<'de> Visitor<'de> for StoresVisitor {
            type Value = RawStores;

            fn expecting(&self, formatter: &mut fmt::Formatter) -> fmt::Result {
                formatter.write_str("a vault stores object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut stores = BTreeMap::new();
                while let Some(name) = map.next_key::<String>()? {
                    let kind = match store_kind_for_name(&name) {
                        Some(kind) => kind,
                        None => return Err(de::Error::custom("unknown store entry")),
                    };
                    if stores.contains_key(&kind) {
                        return Err(de::Error::custom("duplicate store entry"));
                    }
                    stores.insert(kind, map.next_value()?);
                }
                Ok(RawStores(stores))
            }
        }

        deserializer.deserialize_map(StoresVisitor)
    }
}

impl<'de> Deserialize<'de> for RawCredentials {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct CredentialsVisitor;

        impl<'de> Visitor<'de> for CredentialsVisitor {
            type Value = RawCredentials;

            fn expecting(&self, formatter: &mut fmt::Formatter) -> fmt::Result {
                formatter.write_str("a vault credentials object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut access_token = None;
                let mut refresh_token = None;
                let mut oauth_client_id = None;
                let mut network_route_password = None;
                while let Some(name) = map.next_key::<String>()? {
                    match name.as_str() {
                        ACCESS_TOKEN => {
                            reject_duplicate::<_, A::Error>(&access_token)?;
                            access_token = Some(map.next_value()?);
                        }
                        REFRESH_TOKEN => {
                            reject_duplicate::<_, A::Error>(&refresh_token)?;
                            refresh_token = Some(map.next_value()?);
                        }
                        OAUTH_CLIENT_ID => {
                            reject_duplicate::<_, A::Error>(&oauth_client_id)?;
                            oauth_client_id = Some(map.next_value()?);
                        }
                        NETWORK_ROUTE_PASSWORD => {
                            reject_duplicate::<_, A::Error>(&network_route_password)?;
                            network_route_password = Some(map.next_value()?);
                        }
                        _ => return Err(de::Error::unknown_field(&name, CREDENTIAL_FIELDS)),
                    }
                }
                Ok(RawCredentials {
                    access_token,
                    refresh_token,
                    oauth_client_id,
                    network_route_password,
                })
            }
        }

        deserializer.deserialize_map(CredentialsVisitor)
    }
}

fn parse_document(bytes: &[u8]) -> Result<VaultDocument, VaultError> {
    if bytes.len() > MAX_VAULT_BYTES {
        return Err(VaultError::TooLarge);
    }
    let raw: RawDocument =
        serde_json::from_slice(bytes).map_err(|_| VaultError::InvalidDocument)?;
    if raw.format != VAULT_FORMAT {
        return Err(VaultError::UnsupportedFormat);
    }
    if raw.version != VAULT_VERSION {
        return Err(VaultError::UnsupportedVersion(raw.version));
    }
    let account = VaultAccount {
        record_id: raw.account.record_id,
        homeserver: raw.account.homeserver,
        user_id: raw.account.user_id,
        device_id: raw.account.device_id,
    };
    validate_account(&account)?;
    if !valid_canonical_identity(&raw.provider_identity) {
        return Err(VaultError::InvalidDocument);
    }
    let mut stores = BTreeMap::new();
    for (kind, raw_key) in raw.stores.0 {
        let key = decode_key_hex(&raw_key.key).ok_or(VaultError::InvalidKey)?;
        if !valid_key_id(&raw_key.key_id) || raw_key.key_id != typed_key_id(kind, &key) {
            return Err(VaultError::InvalidKey);
        }
        stores.insert(
            kind,
            VaultStoreKey {
                key,
                key_id: raw_key.key_id,
            },
        );
    }
    let credentials = VaultCredentials {
        access_token: raw.credentials.access_token,
        refresh_token: raw.credentials.refresh_token,
        oauth_client_id: raw.credentials.oauth_client_id,
        network_route_password: raw.credentials.network_route_password,
    };
    if !valid_optional_secret(&credentials.access_token)
        || !valid_optional_secret(&credentials.refresh_token)
        || !valid_optional_secret(&credentials.oauth_client_id)
        || !valid_optional_secret(&credentials.network_route_password)
    {
        return Err(VaultError::InvalidDocument);
    }
    Ok(VaultDocument {
        account,
        provider_identity: raw.provider_identity,
        stores,
        credentials,
    })
}

/// Encrypts the document into a bounded age file image.
pub(crate) fn seal(
    passphrase: SecretString,
    document: &VaultDocument,
) -> Result<Vec<u8>, VaultError> {
    let payload = serialize_document(document)?;
    let binding = binding_for(&document.account)?;
    encrypt_bytes(passphrase, &binding, &payload)
}

fn encrypt_bytes(
    passphrase: SecretString,
    binding: &EnvelopeBinding,
    payload: &[u8],
) -> Result<Vec<u8>, VaultError> {
    let mut ciphertext = Vec::new();
    secretenvelope::encrypt(passphrase, binding, payload, &mut ciphertext)
        .map_err(VaultError::Envelope)?;
    if ciphertext.len() > MAX_VAULT_FILE_BYTES {
        return Err(VaultError::TooLarge);
    }
    Ok(ciphertext)
}

/// Authenticates and parses a vault image, then checks every account binding.
pub(crate) fn open(
    passphrase: SecretString,
    expected_account: &VaultAccount,
    expected_provider: &str,
    ciphertext: &[u8],
) -> Result<VaultDocument, VaultError> {
    if ciphertext.len() > MAX_VAULT_FILE_BYTES {
        return Err(VaultError::TooLarge);
    }
    let binding = binding_for(expected_account)?;
    let mut payload = BoundedBuffer::new(MAX_VAULT_BYTES);
    secretenvelope::decrypt(passphrase, &binding, ciphertext, &mut payload)
        .map_err(map_envelope)?;
    let document = parse_document(&payload.bytes)?;
    if document.account != *expected_account {
        return Err(VaultError::AccountMismatch);
    }
    if document.provider_identity != expected_provider {
        return Err(VaultError::ProviderMismatch);
    }
    Ok(document)
}

/// Reads the vault file, authenticates it and checks the account binding.
pub(crate) fn read(
    path: &Path,
    passphrase: SecretString,
    expected_account: &VaultAccount,
    expected_provider: &str,
) -> Result<VaultDocument, VaultError> {
    let ciphertext = read_bounded(path)?;
    open(passphrase, expected_account, expected_provider, &ciphertext)
}

/// Replaces the vault file with the same document under a new passphrase.
pub(crate) fn write_atomic(
    path: &Path,
    passphrase: SecretString,
    document: &VaultDocument,
) -> Result<(), VaultError> {
    write_atomic_with(path, passphrase, document, false, None)
}

fn write_atomic_with(
    path: &Path,
    passphrase: SecretString,
    document: &VaultDocument,
    fail_before_rename: bool,
    fail_after_bytes: Option<usize>,
) -> Result<(), VaultError> {
    let ciphertext = seal(passphrase, document)?;
    atomic_replace(path, fail_before_rename, fail_after_bytes, &ciphertext)
}

/// Rewraps the exactly authenticated document under a new passphrase. The
/// document bytes are not re-serialized, so every secret stays byte-identical.
pub(crate) fn rewrap(
    path: &Path,
    old_passphrase: SecretString,
    new_passphrase: SecretString,
    expected_account: &VaultAccount,
    expected_provider: &str,
) -> Result<(), VaultError> {
    rewrap_with(
        path,
        old_passphrase,
        new_passphrase,
        expected_account,
        expected_provider,
        false,
        None,
    )
}

fn rewrap_with(
    path: &Path,
    old_passphrase: SecretString,
    new_passphrase: SecretString,
    expected_account: &VaultAccount,
    expected_provider: &str,
    fail_before_rename: bool,
    fail_after_bytes: Option<usize>,
) -> Result<(), VaultError> {
    let ciphertext = read_bounded(path)?;
    let binding = binding_for(expected_account)?;
    let mut payload = BoundedBuffer::new(MAX_VAULT_BYTES);
    secretenvelope::decrypt(
        old_passphrase,
        &binding,
        ciphertext.as_slice(),
        &mut payload,
    )
    .map_err(map_envelope)?;
    let document = parse_document(&payload.bytes)?;
    if document.account != *expected_account {
        return Err(VaultError::AccountMismatch);
    }
    if document.provider_identity != expected_provider {
        return Err(VaultError::ProviderMismatch);
    }
    let ciphertext = encrypt_bytes(new_passphrase, &binding, &payload.bytes)?;
    atomic_replace(path, fail_before_rename, fail_after_bytes, &ciphertext)
}

fn binding_for(account: &VaultAccount) -> Result<EnvelopeBinding, VaultError> {
    EnvelopeBinding::new(EnvelopePurpose::Vault, &account.record_id).map_err(VaultError::Envelope)
}

fn read_bounded(path: &Path) -> Result<Vec<u8>, VaultError> {
    let file = File::open(path)?;
    let mut bytes = Vec::new();
    file.take((MAX_VAULT_FILE_BYTES as u64) + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() > MAX_VAULT_FILE_BYTES {
        return Err(VaultError::TooLarge);
    }
    Ok(bytes)
}

fn atomic_replace(
    path: &Path,
    fail_before_rename: bool,
    fail_after_bytes: Option<usize>,
    ciphertext: &[u8],
) -> Result<(), VaultError> {
    let parent = path.parent().ok_or(VaultError::InvalidDocument)?;
    let name = path
        .file_name()
        .and_then(|name| name.to_str())
        .ok_or(VaultError::InvalidDocument)?;
    let temp = parent.join(format!(
        ".{name}.tmp.{}.{}",
        std::process::id(),
        TEMP_COUNTER.fetch_add(1, Ordering::Relaxed)
    ));

    let result = (|| -> Result<(), VaultError> {
        let mut options = OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let file = options.open(&temp)?;
        let mut writer = io::BufWriter::new(file);
        if let Some(limit) = fail_after_bytes {
            writer.write_all(&ciphertext[..limit.min(ciphertext.len())])?;
            writer.flush()?;
            return Err(VaultError::InjectedFailure);
        }
        writer.write_all(ciphertext)?;
        writer.flush()?;
        let file = writer
            .into_inner()
            .map_err(|error| VaultError::Io(error.into_error()))?;
        file.sync_all()?;
        drop(file);
        if fail_before_rename {
            return Err(VaultError::InjectedFailure);
        }
        fs::rename(&temp, path)?;
        sync_parent(path);
        Ok(())
    })();

    if result.is_err() {
        let _ = fs::remove_file(&temp);
    }
    result
}

fn sync_parent(path: &Path) {
    #[cfg(unix)]
    if let Some(parent) = path
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
    {
        if let Ok(directory) = File::open(parent) {
            let _ = directory.sync_all();
        }
    }
    #[cfg(not(unix))]
    let _ = path;
}

fn map_envelope(error: EnvelopeError) -> VaultError {
    match error {
        EnvelopeError::Io(error) if error.kind() == io::ErrorKind::FileTooLarge => {
            VaultError::TooLarge
        }
        other => VaultError::Envelope(other),
    }
}

struct BoundedBuffer {
    bytes: Vec<u8>,
    limit: usize,
}

impl BoundedBuffer {
    fn new(limit: usize) -> Self {
        Self {
            bytes: Vec::new(),
            limit,
        }
    }
}

impl Write for BoundedBuffer {
    fn write(&mut self, buffer: &[u8]) -> io::Result<usize> {
        if self.bytes.len().saturating_add(buffer.len()) > self.limit {
            return Err(io::Error::new(
                io::ErrorKind::FileTooLarge,
                "vault document exceeds its bound",
            ));
        }
        self.bytes.extend_from_slice(buffer);
        Ok(buffer.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    use std::{env, fs, path::PathBuf};

    const PASSPHRASE: &str = "lightning-vault-test-passphrase";
    const OTHER_PASSPHRASE: &str = "lightning-vault-other-passphrase";
    const PROVIDER: &str = "@alice:example.org";

    fn secret(passphrase: &str) -> SecretString {
        SecretString::from(passphrase.to_owned())
    }

    fn account(record_id: &str, user_id: &str) -> VaultAccount {
        VaultAccount {
            record_id: record_id.to_owned(),
            homeserver: "https://matrix.example.org".to_owned(),
            user_id: user_id.to_owned(),
            device_id: "LIGHTNINGDEVICE1".to_owned(),
        }
    }

    fn store_key(kind: StoreKind) -> [u8; 32] {
        let mut key = [0u8; 32];
        key[0] = kind as u8;
        key[31] = 0xa5;
        key
    }

    fn store_keys() -> BTreeMap<StoreKind, VaultStoreKey> {
        StoreKind::ALL
            .into_iter()
            .map(|kind| (kind, VaultStoreKey::from_key(kind, store_key(kind))))
            .collect()
    }

    fn document(account: &VaultAccount, provider: &str) -> VaultDocument {
        VaultDocument {
            account: account.clone(),
            provider_identity: provider.to_owned(),
            stores: store_keys(),
            credentials: VaultCredentials {
                access_token: Some("access-token-fixture".to_owned()),
                refresh_token: Some("refresh-token-fixture".to_owned()),
                oauth_client_id: Some("oauth-client-fixture".to_owned()),
                network_route_password: Some("route-password-fixture".to_owned()),
            },
        }
    }

    fn sealed(passphrase: &str, document: &VaultDocument) -> Vec<u8> {
        seal(secret(passphrase), document).expect("seal vault")
    }

    fn opened(
        passphrase: &str,
        expected: &VaultAccount,
        provider: &str,
        ciphertext: &[u8],
    ) -> Result<VaultDocument, VaultError> {
        open(secret(passphrase), expected, provider, ciphertext)
    }

    fn temp_root(tag: &str) -> PathBuf {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("clock after the epoch")
            .as_nanos();
        env::temp_dir().join(format!(
            "lightning-secretvault-{tag}-{}-{nanos}",
            std::process::id()
        ))
    }

    fn serialized_json(account: &VaultAccount, provider: &str) -> String {
        String::from_utf8(serialize_document(&document(account, provider)).expect("serialize"))
            .expect("utf8")
    }

    fn state_record(key_id: &str, key: &str) -> String {
        format!("\"stateStoreKey\":{{\"key\":\"{key}\",\"key_id\":\"{key_id}\"}}")
    }

    #[test]
    fn a_vault_round_trip_preserves_every_secret() {
        let account = account("acct-round-trip", PROVIDER);
        let document = document(&account, PROVIDER);
        let ciphertext = sealed(PASSPHRASE, &document);
        let reopened = opened(PASSPHRASE, &account, PROVIDER, &ciphertext).expect("open vault");
        assert!(reopened == document);
    }

    #[test]
    fn a_wrong_passphrase_returns_no_document() {
        let account = account("acct-wrong-passphrase", PROVIDER);
        let ciphertext = sealed(PASSPHRASE, &document(&account, PROVIDER));
        assert!(matches!(
            opened(OTHER_PASSPHRASE, &account, PROVIDER, &ciphertext),
            Err(VaultError::Envelope(EnvelopeError::WrongPassphrase))
        ));
    }

    #[test]
    fn a_corrupted_final_block_returns_no_document() {
        let account = account("acct-tampered", PROVIDER);
        let mut ciphertext = sealed(PASSPHRASE, &document(&account, PROVIDER));
        let last = ciphertext.len() - 1;
        ciphertext[last] ^= 0x01;
        assert!(matches!(
            opened(PASSPHRASE, &account, PROVIDER, &ciphertext),
            Err(VaultError::Envelope(EnvelopeError::Tampered))
        ));
    }

    #[test]
    fn account_substitution_returns_no_document() {
        let first = account("acct-first", "@alice:example.org");
        let second = account("acct-second", "@bob:example.org");
        let ciphertext = sealed(PASSPHRASE, &document(&first, PROVIDER));
        assert!(matches!(
            opened(PASSPHRASE, &second, PROVIDER, &ciphertext),
            Err(VaultError::Envelope(EnvelopeError::BindingMismatch))
        ));

        let mismatched = serialize_document(&document(&second, PROVIDER)).expect("serialize");
        let binding = binding_for(&first).expect("binding");
        let mut inner = Vec::new();
        secretenvelope::encrypt(
            secret(PASSPHRASE),
            &binding,
            mismatched.as_slice(),
            &mut inner,
        )
        .expect("inner seal");
        let err = opened(PASSPHRASE, &first, PROVIDER, &inner).err();
        assert!(
            matches!(&err, Some(VaultError::AccountMismatch)),
            "unexpected {err:?}"
        );
    }

    #[test]
    fn provider_identity_substitution_returns_no_document() {
        let account = account("acct-provider", PROVIDER);
        let ciphertext = sealed(PASSPHRASE, &document(&account, PROVIDER));
        assert!(matches!(
            opened(PASSPHRASE, &account, "@mallory:example.org", &ciphertext),
            Err(VaultError::ProviderMismatch)
        ));
    }

    #[test]
    fn a_long_provider_identity_seals_and_opens() {
        let long_user = format!("@{}:example.org", "a".repeat(192));
        assert!(long_user.len() > 128);
        let account = account("acct-long-provider", &long_user);
        let document = document(&account, &long_user);
        let ciphertext = sealed(PASSPHRASE, &document);
        let reopened = opened(PASSPHRASE, &account, &long_user, &ciphertext).expect("open vault");
        assert!(reopened == document);
    }

    #[test]
    fn unsupported_versions_and_formats_are_refused() {
        let account = account("acct-version", PROVIDER);
        let base = serialized_json(&account, PROVIDER);

        let version = base.replacen("\"version\":1", "\"version\":2", 1);
        let err = parse_document(version.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::UnsupportedVersion(2))),
            "unexpected {err:?}"
        );

        let format = base.replacen(
            "\"format\":\"lightning-secret-vault\"",
            "\"format\":\"Lightning-secret-vault\"",
            1,
        );
        let err = parse_document(format.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::UnsupportedFormat)),
            "unexpected {err:?}"
        );
    }

    #[test]
    fn duplicate_and_unknown_critical_fields_are_refused() {
        let account = account("acct-duplicates", PROVIDER);
        let base = serialized_json(&account, PROVIDER);
        let state = VaultStoreKey::from_key(StoreKind::State, store_key(StoreKind::State));
        let record = state_record(&state.key_id, &encode_key_hex(&state.key));

        let duplicate_root = base.replacen(
            "\"format\":\"lightning-secret-vault\"",
            "\"format\":\"lightning-secret-vault\",\"format\":\"lightning-secret-vault\"",
            1,
        );
        let err = parse_document(duplicate_root.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let duplicate_store =
            base.replacen(record.as_str(), format!("{record},{record}").as_str(), 1);
        let err = parse_document(duplicate_store.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let unknown_root = base.replacen("\"format\":", "\"unknown_critical\":true,\"format\":", 1);
        let err = parse_document(unknown_root.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let unknown_store = base.replacen(
            "\"stores\":{",
            format!(
                "\"stores\":{{\"unknownStoreKey\":{{\"key_id\":\"{}\",\"key\":\"{}\"}},",
                "00".repeat(16),
                "11".repeat(32)
            )
            .as_str(),
            1,
        );
        let err = parse_document(unknown_store.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let unknown_credential = base.replacen(
            "\"credentials\":{",
            "\"credentials\":{\"unknownSecret\":\"b\",",
            1,
        );
        let err = parse_document(unknown_credential.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let duplicate_account_field = base.replacen(
            "\"user_id\":\"@alice:example.org\"",
            "\"user_id\":\"@alice:example.org\",\"user_id\":\"@alice:example.org\"",
            1,
        );
        let err = parse_document(duplicate_account_field.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let unknown_account_field =
            base.replacen("\"account\":{", "\"account\":{\"unknown_field\":true,", 1);
        let err = parse_document(unknown_account_field.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let hex = encode_key_hex(&state.key);
        let duplicate_key_field_record = format!(
            "\"stateStoreKey\":{{\"key\":\"{hex}\",\"key\":\"{hex}\",\"key_id\":\"{}\"}}",
            state.key_id
        );
        let duplicate_key_field =
            base.replacen(record.as_str(), duplicate_key_field_record.as_str(), 1);
        let err = parse_document(duplicate_key_field.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let unknown_key_field_record = format!(
            "\"stateStoreKey\":{{\"key\":\"{hex}\",\"key_id\":\"{}\",\"unknown\":true}}",
            state.key_id
        );
        let unknown_key_field =
            base.replacen(record.as_str(), unknown_key_field_record.as_str(), 1);
        let err = parse_document(unknown_key_field.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );

        let duplicate_credential_field = base.replacen(
            "\"accessToken\":\"access-token-fixture\"",
            "\"accessToken\":\"access-token-fixture\",\"accessToken\":\"access-token-fixture\"",
            1,
        );
        let err = parse_document(duplicate_credential_field.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidDocument)),
            "unexpected {err:?}"
        );
    }

    #[test]
    fn invalid_store_key_lengths_and_fingerprints_are_refused() {
        let account = account("acct-keys", PROVIDER);
        let base = serialized_json(&account, PROVIDER);
        let state = VaultStoreKey::from_key(StoreKind::State, store_key(StoreKind::State));
        let original = state_record(&state.key_id, &encode_key_hex(&state.key));
        let key_id = "00".repeat(16);

        let short = base.replacen(original.as_str(), state_record(&key_id, "abcd").as_str(), 1);
        assert!(matches!(
            parse_document(short.as_bytes()),
            Err(VaultError::InvalidKey)
        ));

        let wrong_fingerprint = base.replacen(
            original.as_str(),
            state_record(&key_id, &encode_key_hex(&state.key)).as_str(),
            1,
        );
        let err = parse_document(wrong_fingerprint.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidKey)),
            "unexpected {err:?}"
        );

        let crypto = VaultStoreKey::from_key(StoreKind::Crypto, store_key(StoreKind::Crypto));
        let crypto_record = format!(
            "\"cryptoStoreKey\":{{\"key\":\"{}\",\"key_id\":\"{}\"}}",
            encode_key_hex(&crypto.key),
            crypto.key_id
        );
        let wrong_kind = base.replacen(
            crypto_record.as_str(),
            format!(
                "\"cryptoStoreKey\":{{\"key\":\"{}\",\"key_id\":\"{}\"}}",
                encode_key_hex(&state.key),
                state.key_id
            )
            .as_str(),
            1,
        );
        let err = parse_document(wrong_kind.as_bytes()).err();
        assert!(
            matches!(&err, Some(VaultError::InvalidKey)),
            "unexpected {err:?}"
        );
    }

    #[test]
    fn the_document_bound_is_four_mebibytes() {
        let account = account("acct-size", PROVIDER);
        let document = document(&account, PROVIDER);

        let mut padded = serialize_document(&document).expect("serialize");
        padded.resize(MAX_VAULT_BYTES, b' ');
        assert!(parse_document(&padded).is_ok());
        padded.push(b' ');
        assert!(matches!(parse_document(&padded), Err(VaultError::TooLarge)));

        let mut one = document.clone();
        one.credentials.access_token = Some("a".to_owned());
        let base = serialize_document(&one).expect("serialize").len();
        let max_length = MAX_VAULT_BYTES - base + 1;

        let mut largest = document.clone();
        largest.credentials.access_token = Some("a".repeat(max_length));
        assert_eq!(
            serialize_document(&largest).expect("serialize").len(),
            MAX_VAULT_BYTES
        );
        assert!(matches!(
            seal(secret(PASSPHRASE), &largest),
            Err(VaultError::TooLarge)
        ));

        let mut fitting = document.clone();
        fitting.credentials.access_token = Some("a".repeat(max_length - 4096));
        let sealed_fitting = seal(secret(PASSPHRASE), &fitting).expect("seal fitting document");
        assert!(sealed_fitting.len() <= MAX_VAULT_FILE_BYTES);

        let root = temp_root("bound");
        fs::create_dir_all(&root).expect("create root");
        let path = root.join("account-vault.age");
        write_atomic(&path, secret(PASSPHRASE), &fitting).expect("write fitting vault");
        let before = fs::read(&path).expect("read vault");
        assert!(matches!(
            write_atomic(&path, secret(PASSPHRASE), &largest),
            Err(VaultError::TooLarge)
        ));
        assert_eq!(fs::read(&path).expect("read vault"), before);

        let oversized = vec![0u8; MAX_VAULT_FILE_BYTES + 1];
        assert!(matches!(
            opened(PASSPHRASE, &account, PROVIDER, &oversized),
            Err(VaultError::TooLarge)
        ));
        let over_path = root.join("over.age");
        fs::write(&over_path, &oversized).expect("write oversized");
        assert!(matches!(
            read(&over_path, secret(PASSPHRASE), &account, PROVIDER),
            Err(VaultError::TooLarge)
        ));
        fs::remove_dir_all(&root).expect("cleanup");
    }

    #[test]
    fn the_file_is_private_and_contains_no_plaintext_secret() {
        let root = temp_root("private");
        fs::create_dir_all(&root).expect("create root");
        let path = root.join("account-vault.age");
        let account = account("acct-private", PROVIDER);
        let document = document(&account, PROVIDER);

        write_atomic(&path, secret(PASSPHRASE), &document).expect("write vault");
        let bytes = fs::read(&path).expect("read vault");
        for sentinel in [
            b"lightning-secret-vault".as_slice(),
            b"access-token-fixture".as_slice(),
            b"refresh-token-fixture".as_slice(),
        ] {
            assert!(
                !bytes
                    .windows(sentinel.len())
                    .any(|window| window == sentinel),
                "plaintext sentinel reached the ciphertext"
            );
        }
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(&path).expect("metadata").permissions().mode();
            assert_eq!(mode & 0o777, 0o600);
        }
        let entries: Vec<_> = fs::read_dir(&root)
            .expect("read root")
            .map(|entry| entry.expect("entry").file_name())
            .collect();
        assert_eq!(entries, vec![std::ffi::OsString::from("account-vault.age")]);

        let reopened = read(&path, secret(PASSPHRASE), &account, PROVIDER).expect("read vault");
        assert!(reopened == document);
        fs::remove_dir_all(&root).expect("cleanup");
    }

    #[test]
    fn a_rewrap_changes_the_passphrase_and_keeps_the_secrets() {
        let root = temp_root("rewrap");
        fs::create_dir_all(&root).expect("create root");
        let path = root.join("account-vault.age");
        let account = account("acct-rewrap", PROVIDER);
        let document = document(&account, PROVIDER);

        write_atomic(&path, secret(PASSPHRASE), &document).expect("write vault");
        rewrap(
            &path,
            secret(PASSPHRASE),
            secret(OTHER_PASSPHRASE),
            &account,
            PROVIDER,
        )
        .expect("rewrap");
        assert!(matches!(
            read(&path, secret(PASSPHRASE), &account, PROVIDER),
            Err(VaultError::Envelope(EnvelopeError::WrongPassphrase))
        ));
        let reopened = read(&path, secret(OTHER_PASSPHRASE), &account, PROVIDER)
            .expect("open rewrapped vault");
        assert!(reopened == document);
        fs::remove_dir_all(&root).expect("cleanup");
    }

    #[test]
    fn a_failed_rewrap_keeps_the_old_vault_and_reports_failure() {
        let root = temp_root("failed-rewrap");
        fs::create_dir_all(&root).expect("create root");
        let path = root.join("account-vault.age");
        let account = account("acct-failed-rewrap", PROVIDER);
        let document = document(&account, PROVIDER);

        write_atomic(&path, secret(PASSPHRASE), &document).expect("write vault");
        let before = fs::read(&path).expect("read vault");
        assert!(matches!(
            rewrap_with(
                &path,
                secret(PASSPHRASE),
                secret(OTHER_PASSPHRASE),
                &account,
                PROVIDER,
                true,
                None,
            ),
            Err(VaultError::InjectedFailure)
        ));
        assert_eq!(fs::read(&path).expect("read vault"), before);
        let reopened = read(&path, secret(PASSPHRASE), &account, PROVIDER)
            .expect("old passphrase still opens the intact vault");
        assert!(reopened == document);
        assert!(matches!(
            read(&path, secret(OTHER_PASSPHRASE), &account, PROVIDER),
            Err(VaultError::Envelope(EnvelopeError::WrongPassphrase))
        ));
        let entries: Vec<_> = fs::read_dir(&root)
            .expect("read root")
            .map(|entry| entry.expect("entry").file_name())
            .collect();
        assert_eq!(entries, vec![std::ffi::OsString::from("account-vault.age")]);
        fs::remove_dir_all(&root).expect("cleanup");
    }

    #[test]
    fn a_partial_write_keeps_the_old_vault() {
        let root = temp_root("partial");
        fs::create_dir_all(&root).expect("create root");
        let path = root.join("account-vault.age");
        let account = account("acct-partial", PROVIDER);
        let document = document(&account, PROVIDER);

        write_atomic(&path, secret(PASSPHRASE), &document).expect("write vault");
        let before = fs::read(&path).expect("read vault");

        assert!(matches!(
            rewrap_with(
                &path,
                secret(PASSPHRASE),
                secret(OTHER_PASSPHRASE),
                &account,
                PROVIDER,
                false,
                Some(128),
            ),
            Err(VaultError::InjectedFailure)
        ));
        assert_eq!(fs::read(&path).expect("read vault"), before);

        assert!(matches!(
            write_atomic_with(&path, secret(OTHER_PASSPHRASE), &document, false, Some(64)),
            Err(VaultError::InjectedFailure)
        ));
        assert_eq!(fs::read(&path).expect("read vault"), before);

        let reopened =
            read(&path, secret(PASSPHRASE), &account, PROVIDER).expect("old passphrase opens");
        assert!(reopened == document);
        assert!(matches!(
            read(&path, secret(OTHER_PASSPHRASE), &account, PROVIDER),
            Err(VaultError::Envelope(EnvelopeError::WrongPassphrase))
        ));
        let entries: Vec<_> = fs::read_dir(&root)
            .expect("read root")
            .map(|entry| entry.expect("entry").file_name())
            .collect();
        assert_eq!(entries, vec![std::ffi::OsString::from("account-vault.age")]);
        fs::remove_dir_all(&root).expect("cleanup");
    }
}
