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
use sha2::{Digest, Sha256};

use crate::secretenvelope::{self, EnvelopeBinding, EnvelopeError, EnvelopePurpose};
use crate::storecrypt::StoreKind;

/// Maximum decrypted vault document. The encrypted file adds the age header
/// and chunk tags, so the on-disk bound is slightly larger.
pub(crate) const MAX_VAULT_BYTES: usize = 4 * 1024 * 1024;
const MAX_VAULT_FILE_BYTES: usize = MAX_VAULT_BYTES + 64 * 1024;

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
const CREDENTIAL_FIELDS: &[&str] = &["accessToken", "refreshToken", "oauthClientId"];

const ACCESS_TOKEN: &str = "accessToken";
const REFRESH_TOKEN: &str = "refreshToken";
const OAUTH_CLIENT_ID: &str = "oauthClientId";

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
    valid_canonical_text(value, MAX_IDENTIFIER_BYTES)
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
        return crate::mediastore::key_id(key);
    }
    let mut hasher = Sha256::new();
    hasher.update(b"lightning store key id v1\0");
    hasher.update(kind.name().as_bytes());
    hasher.update(b"\0");
    hasher.update(key);
    hasher.finalize()[..16]
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect()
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
                        _ => return Err(de::Error::unknown_field(&name, CREDENTIAL_FIELDS)),
                    }
                }
                Ok(RawCredentials {
                    access_token,
                    refresh_token,
                    oauth_client_id,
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
    };
    if !valid_optional_secret(&credentials.access_token)
        || !valid_optional_secret(&credentials.refresh_token)
        || !valid_optional_secret(&credentials.oauth_client_id)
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
    let mut ciphertext = Vec::new();
    secretenvelope::encrypt(passphrase, &binding, payload.as_slice(), &mut ciphertext)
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
    write_atomic_with(path, passphrase, document, false)
}

fn write_atomic_with(
    path: &Path,
    passphrase: SecretString,
    document: &VaultDocument,
    fail_before_rename: bool,
) -> Result<(), VaultError> {
    let payload = serialize_document(document)?;
    let binding = binding_for(&document.account)?;
    atomic_replace(path, fail_before_rename, |writer| {
        secretenvelope::encrypt(passphrase, &binding, payload.as_slice(), writer)
            .map_err(VaultError::Envelope)
    })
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
    )
}

fn rewrap_with(
    path: &Path,
    old_passphrase: SecretString,
    new_passphrase: SecretString,
    expected_account: &VaultAccount,
    expected_provider: &str,
    fail_before_rename: bool,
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
    atomic_replace(path, fail_before_rename, |writer| {
        secretenvelope::encrypt(new_passphrase, &binding, payload.bytes.as_slice(), writer)
            .map_err(VaultError::Envelope)
    })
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

fn atomic_replace<F>(path: &Path, fail_before_rename: bool, write: F) -> Result<(), VaultError>
where
    F: FnOnce(&mut dyn Write) -> Result<(), VaultError>,
{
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
        write(&mut writer)?;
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

    fn store_keys() -> BTreeMap<StoreKind, VaultStoreKey> {
        let mut stores = BTreeMap::new();
        for (index, kind) in StoreKind::ALL.into_iter().enumerate() {
            let mut key = [0u8; 32];
            key[0] = index as u8;
            key[31] = 0xa5;
            stores.insert(kind, VaultStoreKey::from_key(kind, key));
        }
        stores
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

    fn stores_json() -> String {
        StoreKind::ALL
            .into_iter()
            .map(|kind| {
                let key = VaultStoreKey::from_key(kind, [kind as u8; 32]);
                format!(
                    "\"{}\":{{\"key_id\":\"{}\",\"key\":\"{}\"}}",
                    secret_name(kind),
                    key.key_id,
                    encode_key_hex(&key.key)
                )
            })
            .collect::<Vec<_>>()
            .join(",")
    }

    fn json_document(
        account: &VaultAccount,
        provider: &str,
        stores: &str,
        credentials: &str,
    ) -> Vec<u8> {
        format!(
            concat!(
                "{{\"format\":\"lightning-secret-vault\",\"version\":1,",
                "\"provider_identity\":\"{}\",",
                "\"account\":{{\"record_id\":\"{}\",\"homeserver\":\"{}\",",
                "\"user_id\":\"{}\",\"device_id\":\"{}\"}},",
                "\"stores\":{{{}}},\"credentials\":{{{}}}}}"
            ),
            provider,
            account.record_id,
            account.homeserver,
            account.user_id,
            account.device_id,
            stores,
            credentials
        )
        .into_bytes()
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

        let mismatched = json_document(&second, PROVIDER, &stores_json(), "{}");
        let binding = binding_for(&first).expect("binding");
        let mut inner = Vec::new();
        secretenvelope::encrypt(
            secret(PASSPHRASE),
            &binding,
            mismatched.as_slice(),
            &mut inner,
        )
        .expect("inner seal");
        assert!(matches!(
            opened(PASSPHRASE, &first, PROVIDER, &inner),
            Err(VaultError::AccountMismatch)
        ));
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
    fn unsupported_versions_and_formats_are_refused() {
        let account = account("acct-version", PROVIDER);
        let stores = stores_json();
        let mut version = json_document(&account, PROVIDER, &stores, "{}");
        let offset = version
            .windows(b"\"version\":1".len())
            .position(|window| window == b"\"version\":1")
            .expect("version field");
        version[offset + b"\"version\":".len()] = b'2';
        assert!(matches!(
            parse_document(&version),
            Err(VaultError::UnsupportedVersion(2))
        ));

        let mut format = json_document(&account, PROVIDER, &stores, "{}");
        let offset = format
            .windows(b"lightning-secret-vault".len())
            .position(|window| window == b"lightning-secret-vault")
            .expect("format field");
        format[offset] = b'L';
        assert!(matches!(
            parse_document(&format),
            Err(VaultError::UnsupportedFormat)
        ));
    }

    #[test]
    fn duplicate_and_unknown_critical_fields_are_refused() {
        let account = account("acct-duplicates", PROVIDER);
        let stores = stores_json();

        let duplicate_root = String::from_utf8(json_document(&account, PROVIDER, &stores, "{}"))
            .unwrap()
            .replacen(
                "\"format\":\"lightning-secret-vault\"",
                "\"format\":\"lightning-secret-vault\",\"format\":\"lightning-secret-vault\"",
                1,
            );
        assert!(matches!(
            parse_document(duplicate_root.as_bytes()),
            Err(VaultError::InvalidDocument)
        ));

        let duplicate_store = format!("{stores},{stores}");
        assert!(matches!(
            parse_document(&json_document(&account, PROVIDER, &duplicate_store, "{}")),
            Err(VaultError::InvalidDocument)
        ));

        let unknown_root = String::from_utf8(json_document(&account, PROVIDER, &stores, "{}"))
            .unwrap()
            .replacen("\"format\":", "\"unknown_critical\":true,\"format\":", 1);
        assert!(matches!(
            parse_document(unknown_root.as_bytes()),
            Err(VaultError::InvalidDocument)
        ));

        let unknown_credential = json_document(
            &account,
            PROVIDER,
            &stores,
            "\"accessToken\":\"a\",\"unknownSecret\":\"b\"",
        );
        assert!(matches!(
            parse_document(&unknown_credential),
            Err(VaultError::InvalidDocument)
        ));
    }

    #[test]
    fn invalid_store_key_lengths_and_fingerprints_are_refused() {
        let account = account("acct-keys", PROVIDER);
        let stores = stores_json();
        let key_id = "00".repeat(16);

        let short = json_document(
            &account,
            PROVIDER,
            &format!("\"stateStoreKey\":{{\"key_id\":\"{key_id}\",\"key\":\"abcd\"}}"),
            "{}",
        );
        assert!(matches!(
            parse_document(&short),
            Err(VaultError::InvalidKey)
        ));

        let wrong_fingerprint = json_document(
            &account,
            PROVIDER,
            &format!(
                "\"stateStoreKey\":{{\"key_id\":\"{key_id}\",\"key\":\"{}\"}}",
                "11".repeat(32)
            ),
            "{}",
        );
        assert!(matches!(
            parse_document(&wrong_fingerprint),
            Err(VaultError::InvalidKey)
        ));

        let wrong_kind = {
            let state = VaultStoreKey::from_key(StoreKind::State, [7u8; 32]);
            let crypto = VaultStoreKey::from_key(StoreKind::Crypto, [7u8; 32]);
            json_document(
                &account,
                PROVIDER,
                &format!(
                    "\"cryptoStoreKey\":{{\"key_id\":\"{}\",\"key\":\"{}\"}}",
                    state.key_id,
                    encode_key_hex(&crypto.key)
                ),
                "{}",
            )
        };
        assert!(matches!(
            parse_document(&wrong_kind),
            Err(VaultError::InvalidKey)
        ));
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

        let mut sized = document.clone();
        let mut one = sized.clone();
        one.credentials.access_token = Some("a".to_owned());
        let base = serialize_document(&one).expect("serialize").len();
        let length = MAX_VAULT_BYTES - base + 1;
        sized.credentials.access_token = Some("a".repeat(length));
        assert_eq!(
            serialize_document(&sized).expect("serialize").len(),
            MAX_VAULT_BYTES
        );
        assert!(seal(secret(PASSPHRASE), &sized).is_ok());
        sized.credentials.access_token = Some("a".repeat(length + 1));
        assert!(matches!(
            seal(secret(PASSPHRASE), &sized),
            Err(VaultError::TooLarge)
        ));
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
}
